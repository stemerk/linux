/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2021, Intel Corporation. */

#ifndef _ICE_PTP_H_
#define _ICE_PTP_H_

#include <linux/ptp_clock_kernel.h>
#include <linux/rculist.h>
#include <linux/kref.h>
#include <linux/kthread.h>

#include "ice_ptp_hw.h"

/* The ice hardware captures Tx hardware timestamps in the PHY. The timestamp
 * is stored in a buffer of registers. Depending on the specific hardware,
 * this buffer might be shared across multiple PHY ports.
 *
 * On transmit of a packet to be timestamped, software is responsible for
 * selecting an open index. Hardware makes no attempt to lock or prevent
 * re-use of an index for multiple packets.
 *
 * To handle this, timestamp indexes must be tracked by software to ensure
 * that an index is not re-used for multiple transmitted packets. The
 * structures and functions declared in this file track the available Tx
 * register indexes, as well as provide storage for the SKB pointers.
 *
 * To allow multiple ports to access the shared register block independently,
 * the blocks are split up so that indexes are assigned to each port based on
 * hardware logical port number.
 *
 * The timestamp blocks are handled differently for E810- and E822-based
 * devices. In E810 devices, each port has its own block of timestamps, while in
 * E822 there is a need to logically break the block of registers into smaller
 * chunks based on the port number to avoid collisions.
 *
 * Example for port 5 in E810:
 *  +--------+--------+--------+--------+--------+--------+--------+--------+
 *  |register|register|register|register|register|register|register|register|
 *  | block  | block  | block  | block  | block  | block  | block  | block  |
 *  |  for   |  for   |  for   |  for   |  for   |  for   |  for   |  for   |
 *  | port 0 | port 1 | port 2 | port 3 | port 4 | port 5 | port 6 | port 7 |
 *  +--------+--------+--------+--------+--------+--------+--------+--------+
 *                                               ^^
 *                                               ||
 *                                               |---  quad offset is always 0
 *                                               ---- quad number
 *
 * Example for port 5 in E822:
 * +-----------------------------+-----------------------------+
 * |  register block for quad 0  |  register block for quad 1  |
 * |+------+------+------+------+|+------+------+------+------+|
 * ||port 0|port 1|port 2|port 3|||port 0|port 1|port 2|port 3||
 * |+------+------+------+------+|+------+------+------+------+|
 * +-----------------------------+-------^---------------------+
 *                                ^      |
 *                                |      --- quad offset*
 *                                ---- quad number
 *
 *   * PHY port 5 is port 1 in quad 1
 *
 */

/* Time a link-down event is given to follow an E825/E830 parallel fault handled
 * with the link up, before the PHY timestamping block is restarted
 */
#define ICE_PTP_LINK_FAULT_RESTART_DELAY_NS	(1ULL * NSEC_PER_SEC)
/* Failed PHY restarts after a parallel fault before giving up */
#define ICE_PTP_LINK_FAULT_RESTART_TRIES	5
/* Requests which do not receive a timestamp within this window are dropped */
#define ICE_PTP_TX_TSTAMP_TIMEOUT_NS	(2LL * NSEC_PER_SEC)
/* E825 and E830 Tx timestamps still pending this long after their frame was
 * submitted for DMA, when the processing pass reading them starts, are taken
 * for a stall of the PHY timestamp block and rejected. This is intentionally a
 * stall detection rather than a latency bound: a frame normally gets its
 * timestamp within microseconds of its DMA submission, and 5 ms is a lot of
 * time on that scale. 5 ms is the empirical upper bound of the time a valid
 * timestamp takes. Applications typically allow 10 ms from sending a frame
 * to receiving its Tx timestamp in userspace. The time includes the time the
 * frame waits in the Tx ring behind earlier frames or pause frames, and the
 * interrupt latency.
 */
#define ICE_PTP_TX_TSTAMP_LATE_NS	(5LL * NSEC_PER_MSEC)
/* Failed Tx timestamp recovery attempts before giving up */
#define ICE_PTP_TX_TSTAMP_RECOVERY_TRIES	5
/* Minimum time between two Tx timestamp recoveries of a port */
#define ICE_PTP_TX_TSTAMP_RECOVERY_COOLDOWN_NS	(10ULL * NSEC_PER_SEC)

/**
 * struct ice_tx_tstamp - Tracking for a single Tx timestamp
 * @skb: pointer to the SKB for this timestamp request
 * @start_ns: monotonic time when the timestamp was requested
 * @submit_ns: monotonic time when the frame was submitted for DMA, or 0
 * @cached_tstamp: last read timestamp
 * @retained: the SKB was dropped by ice_ptp_drop_tx_tracker_skbs(), and the
 *            slot is kept in use until its PHY slot is drained
 * @drain_tries: number of attempts to drain a retained slot
 * @claim: claim number of the request, see &ice_ptp_tx.last_claim
 *
 * This structure tracks a single timestamp request. The SKB pointer is
 * provided when initiating a request. The start time is used to ensure that
 * we discard old requests that were not fulfilled within a 2 second time
 * window.
 * Timestamp values in the PHY are read only and do not get cleared except at
 * hardware reset or when a new timestamp value is captured.
 *
 * Some PHY types do not provide a "ready" bitmap indicating which timestamp
 * indexes are valid. In these cases, we use a cached_tstamp to keep track of
 * the last timestamp we read for a given index. If the current timestamp
 * value is the same as the cached value, we assume a new timestamp hasn't
 * been captured. This avoids reporting stale timestamps to the stack. This is
 * only done if the has_ready_bitmap flag is not set in ice_ptp_tx structure.
 */
struct ice_tx_tstamp {
	struct sk_buff *skb;
	u64 start_ns;
	u64 submit_ns;
	u64 cached_tstamp;
	bool retained;
	u8 drain_tries;
	u32 claim;
};

/**
 * enum ice_tx_tstamp_work - Status of Tx timestamp work function
 * @ICE_TX_TSTAMP_WORK_DONE: Tx timestamp processing is complete
 * @ICE_TX_TSTAMP_WORK_PENDING: More Tx timestamps are pending
 */
enum ice_tx_tstamp_work {
	ICE_TX_TSTAMP_WORK_DONE = 0,
	ICE_TX_TSTAMP_WORK_PENDING,
};

/**
 * struct ice_ptp_tx - Tracking structure for all Tx timestamp requests on a port
 * @lock: lock to prevent concurrent access to fields of this struct
 * @owner_walks: number of counted timestamp walks in progress, which
 *               ice_ptp_release_tx_tracker() waits for before detaching
 *               the buffers
 * @tstamps: array of len to store outstanding requests
 * @in_use: bitmap of len to indicate which slots are in use
 * @stale: bitmap of len to indicate slots which have stale timestamps
 * @block: which memory block (quad or port) the timestamps are captured in
 * @offset: offset into timestamp block to get the real index
 * @len: length of the tstamps and in_use fields.
 * @init: if true, the tracker is initialized;
 * @disabled: set to true when new Tx timestamp requests are disabled. This
 *            includes during E82X Vernier calibration, and for as long as the
 *            PHY is considered stopped on E825 or E830, including after a
 *            late Tx timestamp until the PHY is restarted. All accesses are
 *            protected by @lock.
 * @has_ready_bitmap: if true, the hardware has a valid Tx timestamp ready
 *                    bitmap register. If false, fall back to verifying new
 *                    timestamp values against previously cached copy.
 * @round_robin: if true, hand out indexes in round-robin order, so that an
 *               index released without its timestamp being read is reused
 *               as late as possible
 * @track_submit: if true, record when the frame of each request is submitted
 *                for DMA, see ice_ptp_tx_submitted()
 * @last_ll_ts_idx_read: index of the last LL TS read by the FW
 * @ll_ts_inhibit: number of flushes in progress, by the clock owner, during
 *                 which no low latency Tx timestamp request may be issued
 * @ll_ts_req_start: jiffies when the last low latency request was issued
 * @ll_ts_misses: low latency requests in a row which found no new timestamp
 * @ll_ts_rearm: a Tx timestamp interrupt or a restart asked for a request
 * @next_idx: index to start searching from when @round_robin is set
 * @last_claim: claim number of the last request, incremented for each request
 *              to tell a slot released and claimed again apart
 */
struct ice_ptp_tx {
	spinlock_t lock; /* lock protecting timestamp tracker state */
	atomic_t owner_walks; /* clock owner walks of the timestamps */
	struct ice_tx_tstamp *tstamps;
	unsigned long *in_use;
	unsigned long *stale;
	u8 block;
	u8 offset;
	u8 len;
	u8 init : 1;
	u8 disabled : 1;
	u8 has_ready_bitmap : 1;
	u8 round_robin : 1;
	u8 track_submit : 1;
	s8 last_ll_ts_idx_read;
	u8 ll_ts_inhibit;
	unsigned long ll_ts_req_start;
	u8 ll_ts_misses;
	bool ll_ts_rearm;
	u8 next_idx;
	u32 last_claim;
};

/* Quad and port information for initializing timestamp blocks */
#define INDEX_PER_QUAD			64
#define INDEX_PER_PORT_E82X		16
#define INDEX_PER_PORT			64
/* Largest number of timestamp indexes of a port of any model */
#define INDEX_PER_PORT_MAX		INDEX_PER_PORT

/**
 * struct ice_ptp_port - data used to initialize an external port for PTP
 *
 * This structure contains data indicating whether a single external port is
 * ready for PTP functionality. It is used to track the port initialization
 * and determine when the port's PHY offset is valid.
 *
 * @list_node: list member structure
 * @ref: reference counter for use with adapter ports list
 * @tx: Tx timestamp tracking for this port
 * @ov_work: delayed work task for tracking when PHY offset is valid
 * @ps_lock: mutex used to protect the overall PTP PHY start procedure,
 *           initialized at probe
 * @link_up: indicates whether the link is up
 * @phy_ts_lock: serializes the accesses to the PHY timestamp memory of the
 *               port by the clock owner, when it processes or flushes the
 *               Tx timestamps of the port, with the E825 PHY timer start,
 *               which sweeps it. Taken with the port ps_lock held on the
 *               PHY timer start, and by the clock owner around the
 *               PHC initialization. Initialized at probe.
 * @link_fault_ns: monotonic time of a parallel fault handled with the
 *                 link up, after which the PHY is restarted unless a link
 *                 status event comes first, or 0. Accessed without holding
 *                 a lock, with READ_ONCE(), WRITE_ONCE() and cmpxchg64().
 * @link_fault_tries: failed PHY restarts after a parallel fault
 * @tx_tstamp_recovery_pending: port needs recovery after a late Tx
 *                              timestamp, cleared by a successful PHY restart,
 *                              when the PHY is stopped or when the recovery
 *                              gives up, under @tx.lock
 * @tx_tstamp_recovery_tries: failed recovery attempts for the pending recovery
 * @tx_tstamp_restarts: number of successful PHY timestamp block restarts,
 *                      protected by @tx.lock
 * @tx_tstamp_recovered_ns: monotonic time of the last successful recovery
 *                          after a late Tx timestamp, protected by @tx.lock
 * @tx_fifo_busy_cnt: number of times the Tx FIFO was busy
 * @port_num: the port number this structure represents
 * @tx_clk: currently active Tx reference clock source
 * @tx_clk_req: requested Tx reference clock source (new target)
 */
struct ice_ptp_port {
	struct list_head list_node;
	struct kref ref;
	struct ice_ptp_tx tx;
	struct kthread_delayed_work ov_work;
	struct mutex ps_lock; /* protects overall PTP PHY start procedure */
	bool link_up;
	struct mutex phy_ts_lock; /* see ice_ptp_tx_tstamp_owner() */
	u64 link_fault_ns;
	u8 link_fault_tries;
	bool tx_tstamp_recovery_pending;
	u8 tx_tstamp_recovery_tries;
	u32 tx_tstamp_restarts;
	u64 tx_tstamp_recovered_ns;
	u8 tx_fifo_busy_cnt;
	u8 port_num;
	enum ice_e825c_ref_clk tx_clk;
	enum ice_e825c_ref_clk tx_clk_req;
};

enum ice_ptp_tx_interrupt {
	ICE_PTP_TX_INTERRUPT_NONE = 0,
	ICE_PTP_TX_INTERRUPT_SELF,
	ICE_PTP_TX_INTERRUPT_ALL,
};

#define GLTSYN_TGT_H_IDX_MAX		4

enum ice_ptp_state {
	ICE_PTP_UNINIT = 0,
	ICE_PTP_INITIALIZING,
	ICE_PTP_READY,
	ICE_PTP_RESETTING,
	ICE_PTP_ERROR,
};

enum ice_ptp_pin {
	SDP0 = 0,
	SDP1,
	SDP2,
	SDP3,
	TIME_SYNC,
	ONE_PPS
};

enum ice_ptp_pin_nvm {
	GNSS = 0,
	SMA1,
	UFL1,
	SMA2,
	UFL2,
	NUM_PTP_PINS_NVM,
	GPIO_NA = 9
};

/* Per-channel register definitions */
#define GLTSYN_AUX_OUT(_chan, _idx)	(GLTSYN_AUX_OUT_0(_idx) + ((_chan) * 8))
#define GLTSYN_AUX_IN(_chan, _idx)	(GLTSYN_AUX_IN_0(_idx) + ((_chan) * 8))
#define GLTSYN_CLKO(_chan, _idx)	(GLTSYN_CLKO_0(_idx) + ((_chan) * 8))
#define GLTSYN_TGT_L(_chan, _idx)	(GLTSYN_TGT_L_0(_idx) + ((_chan) * 16))
#define GLTSYN_TGT_H(_chan, _idx)	(GLTSYN_TGT_H_0(_idx) + ((_chan) * 16))
#define GLTSYN_EVNT_L(_chan, _idx)	(GLTSYN_EVNT_L_0(_idx) + ((_chan) * 16))
#define GLTSYN_EVNT_H(_chan, _idx)	(GLTSYN_EVNT_H_0(_idx) + ((_chan) * 16))
#define GLTSYN_EVNT_H_IDX_MAX		3

/* Pin definitions for PTP */
#define ICE_N_PINS_MAX			6

/**
 * struct ice_ptp_pin_desc - hardware pin description data
 * @name_idx: index of the name of pin in ice_pin_names
 * @gpio: the associated GPIO input and output pins
 * @delay: input and output signal delays in nanoseconds
 *
 * Structure describing a PTP-capable GPIO pin that extends ptp_pin_desc array
 * for the device. Device families have separate sets of available pins with
 * varying restrictions.
 */
struct ice_ptp_pin_desc {
	int name_idx;
	int gpio[2];
	unsigned int delay[2];
};

/**
 * struct ice_ptp - data used for integrating with CONFIG_PTP_1588_CLOCK
 * @state: current state of PTP state machine
 * @global_prep_pending: PTP is RESETTING, but was only prepared for a PF
 *                       reset, see ice_ptp_prepare_for_reset(). Protected
 *                       by @state_lock
 * @src_tmr_stopped: the global reset preparation stopped the source timer
 *                   of the clock owner; a rebuild must reprogram it whatever
 *                   the reset type. Protected by @state_lock
 * @state_lock: serializes the state changes of ice_ptp_init(),
 *              ice_ptp_rebuild(), reset preparation and failure handling,
 *              the link status handling, and the timestamp mode updates
 *              and periodic work queueing, against ice_ptp_release()
 * @tx_interrupt_mode: the TX interrupt mode for the PTP clock
 * @tx_tstamp_resume_stale: set on rebuild by the E825 clock owner, or an E830
 *                          PF, to mark the outstanding Tx timestamps it
 *                          processes which have waited too long stale once it
 *                          processes them again
 * @port: data for the PHY port initialization procedure
 * @work: delayed work function for periodic tasks
 * @tx_tstamp_recovery_work: work recovering the port after a late Tx
 *                           timestamp
 * @cached_phc_time: a cached copy of the PHC time for timestamp extension
 * @cached_phc_jiffies: jiffies when cached_phc_time was last updated
 * @kworker: kwork thread for handling periodic work
 * @ext_ts_irq: the external timestamp IRQ in use
 * @pin_desc: structure defining pins
 * @ice_pin_desc: internal structure describing pin relations
 * @perout_rqs: cached periodic output requests
 * @ll_proxy_stuck_runs: periodic work runs in a row which found a command
 *                       nobody waits for executing in the low latency
 *                       interface
 * @ll_proxy_reset_requested: a PF reset was requested for a stuck low latency
 *                            interface, and EXEC has not been seen clear since
 * @perout_disable_failed: a periodic output could not be disabled during a
 *	reset, which the rebuild is expected to recover from
 * @extts_rqs: cached external timestamp requests
 * @info: structure defining PTP hardware capabilities
 * @clock: pointer to registered PTP clock device
 * @tstamp_config: hardware timestamping configuration
 * @tx_refclks: bitmaps table to store the information about TX reference clocks
 * @phc_sample_lock: protects @phc_sample_time and @phc_sample_mono_ns
 * @phc_sample_time: latest PHC time sampled while the clock was running,
 *                   used to restore the PHC after a reset
 * @phc_sample_mono_ns: CLOCK_MONOTONIC time at which @phc_sample_time was
 *                      sampled
 * @tx_hwtstamp_good: number of completed Tx timestamp requests
 * @tx_hwtstamp_skipped: number of Tx time stamp requests skipped
 * @tx_hwtstamp_timeouts: number of Tx skbs discarded with no time stamp
 * @tx_hwtstamp_flushed: number of Tx skbs flushed due to interface closed, or
 *                       because PTP could not be recovered after a reset
 * @tx_hwtstamp_discarded: number of Tx skbs discarded due to cached PHC time
 *                         being too old to correctly extend timestamp, or, on
 *                         E825 and E830, due to the timestamp still pending too
 *                         long after its frame was submitted for DMA
 * @late_cached_phc_updates: number of times cached PHC update is late
 * @tspll_locked: last observed TSPLL lock state on E825 owner PFs.
 *	Written by the PTP periodic worker after polling the TSPLL and
 *	intended to be read (without pf->dplls.lock) by the DPLL periodic
 *	worker in a follow-up change. Access via READ_ONCE()/WRITE_ONCE();
 *	precise synchronization is not required because both workers
 *	converge on the same value within one poll period.
 * @tspll_lock_retries: counts consecutive poll cycles in which the TSPLL
 *	was found unlocked. Reset to zero when lock is re-acquired. Used to
 *	rate-limit the lock-lost log message (~every 120 retries / ~60 s).
 */
struct ice_ptp {
	enum ice_ptp_state state;
	bool global_prep_pending;
	bool src_tmr_stopped;
	struct mutex state_lock; /* see @state_lock above */
	enum ice_ptp_tx_interrupt tx_interrupt_mode;
	bool tx_tstamp_resume_stale;
	struct ice_ptp_port port;
	struct kthread_delayed_work work;
	struct kthread_work tx_tstamp_recovery_work;
	u64 cached_phc_time;
	unsigned long cached_phc_jiffies;
	struct kthread_worker *kworker;
	u8 ext_ts_irq;
	struct ptp_pin_desc pin_desc[ICE_N_PINS_MAX];
	const struct ice_ptp_pin_desc *ice_pin_desc;
	struct ptp_perout_request perout_rqs[GLTSYN_TGT_H_IDX_MAX];
	u8 ll_proxy_stuck_runs;
	bool ll_proxy_reset_requested;
	bool perout_disable_failed;
	struct ptp_extts_request extts_rqs[GLTSYN_EVNT_H_IDX_MAX];
	struct ptp_clock_info info;
	struct ptp_clock *clock;
	struct kernel_hwtstamp_config tstamp_config;
	unsigned long tx_refclks[ICE_E825_MAX_PHYS][ICE_REF_CLK_MAX];
	spinlock_t phc_sample_lock; /* protects the phc_sample_* fields */
	u64 phc_sample_time;
	u64 phc_sample_mono_ns;
	u64 tx_hwtstamp_good;
	u32 tx_hwtstamp_skipped;
	u32 tx_hwtstamp_timeouts;
	u32 tx_hwtstamp_flushed;
	u32 tx_hwtstamp_discarded;
	u32 late_cached_phc_updates;
	bool tspll_locked;
	u32 tspll_lock_retries;
};

#define __ptp_port_to_ptp(p) \
	container_of((p), struct ice_ptp, port)
#define ptp_port_to_pf(p) \
	container_of(__ptp_port_to_ptp((p)), struct ice_pf, ptp)

#define __ptp_info_to_ptp(i) \
	container_of((i), struct ice_ptp, info)
#define ptp_info_to_pf(i) \
	container_of(__ptp_info_to_ptp((i)), struct ice_pf, ptp)

#define PTP_SHARED_CLK_IDX_VALID	BIT(31)
#define TS_CMD_MASK			0xF
#define SYNC_EXEC_CMD			0x3
#define ICE_PTP_TS_VALID		BIT(0)

#define FIFO_EMPTY			BIT(2)
#define FIFO_OK				0xFF
#define ICE_PTP_FIFO_NUM_CHECKS		5

#if IS_ENABLED(CONFIG_PTP_1588_CLOCK)
int ice_ptp_clock_index(struct ice_pf *pf);
struct ice_pf;
int ice_ptp_hwtstamp_get(struct net_device *netdev,
			 struct kernel_hwtstamp_config *config);
int ice_ptp_hwtstamp_set(struct net_device *netdev,
			 struct kernel_hwtstamp_config *config,
			 struct netlink_ext_ack *extack);
void ice_ptp_restore_timestamp_mode(struct ice_pf *pf);

void ice_ptp_extts_event(struct ice_pf *pf);
s8 ice_ptp_request_ts(struct ice_ptp_tx *tx, struct sk_buff *skb);
void ice_ptp_tx_submitted(struct ice_ptp_tx *tx, s8 idx, struct sk_buff *skb);
void ice_ptp_req_next_tx_single_tstamp(struct ice_ptp_tx *tx);
bool ice_ptp_complete_tx_single_tstamp(struct ice_ptp_tx *tx);
void ice_ptp_process_ts(struct ice_pf *pf);
irqreturn_t ice_ptp_ts_irq(struct ice_pf *pf);
bool ice_ptp_tx_tstamps_pending(struct ice_pf *pf);
int ice_ptp_read_src_clk_reg(struct ice_pf *pf,
			     struct ptp_system_timestamp *sts, u64 *time);

u64 ice_ptp_get_rx_hwts(const union ice_32b_rx_flex_desc *rx_desc,
			const struct ice_pkt_ctx *pkt_ctx);
void ice_ptp_rebuild(struct ice_pf *pf, enum ice_reset_req reset_type);
void ice_ptp_prepare_for_reset(struct ice_pf *pf,
			       enum ice_reset_req reset_type);
void ice_ptp_reset_failed(struct ice_pf *pf);
void ice_ptp_init(struct ice_pf *pf);
void ice_ptp_release(struct ice_pf *pf);
void ice_ptp_link_change(struct ice_pf *pf, bool linkup);
void ice_ptp_link_fault(struct ice_pf *pf, u32 lport);
void ice_ptp_queue_work(struct ice_pf *pf);
#else /* IS_ENABLED(CONFIG_PTP_1588_CLOCK) */

static inline int ice_ptp_hwtstamp_get(struct net_device *netdev,
				       struct kernel_hwtstamp_config *config)
{
	return -EOPNOTSUPP;
}

static inline int ice_ptp_hwtstamp_set(struct net_device *netdev,
				       struct kernel_hwtstamp_config *config,
				       struct netlink_ext_ack *extack)
{
	return -EOPNOTSUPP;
}

static inline void ice_ptp_restore_timestamp_mode(struct ice_pf *pf) { }
static inline void ice_ptp_extts_event(struct ice_pf *pf) { }
static inline s8
ice_ptp_request_ts(struct ice_ptp_tx *tx, struct sk_buff *skb)
{
	return -1;
}

static inline void ice_ptp_tx_submitted(struct ice_ptp_tx *tx, s8 idx,
					struct sk_buff *skb)
{ }

static inline void ice_ptp_req_next_tx_single_tstamp(struct ice_ptp_tx *tx)
{ }

static inline bool ice_ptp_complete_tx_single_tstamp(struct ice_ptp_tx *tx)
{
	return false;
}

static inline void ice_ptp_process_ts(struct ice_pf *pf) { }

static inline irqreturn_t ice_ptp_ts_irq(struct ice_pf *pf)
{
	return IRQ_HANDLED;
}

static inline bool ice_ptp_tx_tstamps_pending(struct ice_pf *pf)
{
	return false;
}

static inline int ice_ptp_read_src_clk_reg(struct ice_pf *pf,
					   struct ptp_system_timestamp *sts,
					   u64 *time)
{
	return -EOPNOTSUPP;
}

static inline u64
ice_ptp_get_rx_hwts(const union ice_32b_rx_flex_desc *rx_desc,
		    const struct ice_pkt_ctx *pkt_ctx)
{
	return 0;
}

static inline void ice_ptp_rebuild(struct ice_pf *pf,
				   enum ice_reset_req reset_type)
{
}

static inline void ice_ptp_prepare_for_reset(struct ice_pf *pf,
					     enum ice_reset_req reset_type)
{
}
static inline void ice_ptp_reset_failed(struct ice_pf *pf) { }
static inline void ice_ptp_init(struct ice_pf *pf) { }
static inline void ice_ptp_release(struct ice_pf *pf) { }
static inline void ice_ptp_link_change(struct ice_pf *pf, bool linkup)
{
}

static inline void ice_ptp_link_fault(struct ice_pf *pf, u32 lport)
{
}

static inline void ice_ptp_queue_work(struct ice_pf *pf)
{
}

static inline int ice_ptp_clock_index(struct ice_pf *pf)
{
	return -1;
}
#endif /* IS_ENABLED(CONFIG_PTP_1588_CLOCK) */
#endif /* _ICE_PTP_H_ */
