// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2021, Intel Corporation. */

#include <linux/rculist.h>
#include <linux/bitmap.h>
#include <linux/srcu.h>
#include <linux/rcupdate.h>
#include <linux/wait_bit.h>
#include "ice.h"
#include "ice_lib.h"
#include "ice_trace.h"
#include "ice_tspll.h"
#include "ice_txclk.h"

#define ICE_TSPLL_LOG_INTERVAL		120

static const char ice_pin_names[][64] = {
	"SDP0",
	"SDP1",
	"SDP2",
	"SDP3",
	"TIME_SYNC",
	"1PPS"
};

static const struct ice_ptp_pin_desc ice_pin_desc_e82x[] = {
	/* name,        gpio,       delay */
	{  TIME_SYNC, {  4, -1 }, { 0,  0 }},
	{  ONE_PPS,   { -1,  5 }, { 0, 11 }},
};

static const struct ice_ptp_pin_desc ice_pin_desc_e825c[] = {
	/* name,        gpio,       delay */
	{  SDP0,      {  0,  0 }, { 15, 14 }},
	{  SDP1,      {  1,  1 }, { 15, 14 }},
	{  SDP2,      {  2,  2 }, { 15, 14 }},
	{  SDP3,      {  3,  3 }, { 15, 14 }},
	{  TIME_SYNC, {  4, -1 }, { 11,  0 }},
	{  ONE_PPS,   { -1,  5 }, {  0,  9 }},
};

static const struct ice_ptp_pin_desc ice_pin_desc_e810[] = {
	/* name,        gpio,       delay */
	{  SDP0,      {  0,  0 }, { 0, 1 }},
	{  SDP1,      {  1,  1 }, { 0, 1 }},
	{  SDP2,      {  2,  2 }, { 0, 1 }},
	{  SDP3,      {  3,  3 }, { 0, 1 }},
	{  ONE_PPS,   { -1,  5 }, { 0, 1 }},
};

static const char ice_pin_names_dpll[][64] = {
	"SDP20",
	"SDP21",
	"SDP22",
	"SDP23",
};

static const struct ice_ptp_pin_desc ice_pin_desc_dpll[] = {
	/* name,   gpio,       delay */
	{  SDP0, { -1,  0 }, { 0, 1 }},
	{  SDP1, {  1, -1 }, { 0, 0 }},
	{  SDP2, { -1,  2 }, { 0, 1 }},
	{  SDP3, {  3, -1 }, { 0, 0 }},
};

/**
 * ice_get_ctrl_ptp - Get the PTP structure for the control PF
 * @pf: The PF pointer to look up at
 *
 * The control PF is the PF which owns the PTP clock for the adapter.
 * Only the control PF is allowed to perform certain operations on the
 * PTP clock such as adjusting the time or configuring the pins.
 *
 * This function must be called from an RCU read-side critical section or
 * while holding adapter->ctrl_pf_lock.
 *
 * Return: Pointer to the PTP structure of the control PF, or NULL if not found
 */
static struct ice_ptp *ice_get_ctrl_ptp(struct ice_pf *pf)
{
	struct ice_pf *ctrl_pf = ice_get_ctrl_pf(pf);

	return !ctrl_pf ? NULL : &ctrl_pf->ptp;
}

/**
 * ice_ptp_find_pin_idx - Find pin index in ptp_pin_desc
 * @pf: Board private structure
 * @func: Pin function
 * @chan: GPIO channel
 *
 * Return: positive pin number when pin is present, -1 otherwise
 */
static int ice_ptp_find_pin_idx(struct ice_pf *pf, enum ptp_pin_function func,
				unsigned int chan)
{
	const struct ptp_clock_info *info = &pf->ptp.info;
	int i;

	for (i = 0; i < info->n_pins; i++) {
		if (info->pin_config[i].func == func &&
		    info->pin_config[i].chan == chan)
			return i;
	}

	return -1;
}

static struct net_device *ice_ptp_tx_netdev(struct ice_ptp_tx *tx)
{
	struct ice_pf *pf = ptp_port_to_pf(container_of(tx,
							struct ice_ptp_port,
							tx));
	struct ice_vsi *vsi = ice_get_main_vsi(pf);

	return vsi ? vsi->netdev : NULL;
}

/**
 * ice_ptp_cfg_tx_interrupt - Configure Tx timestamp interrupt for the device
 * @pf: Board private structure
 *
 * Program the device to respond appropriately to the Tx timestamp interrupt
 * cause.
 */
static void ice_ptp_cfg_tx_interrupt(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;
	bool enable;
	u32 val;

	switch (pf->ptp.tx_interrupt_mode) {
	case ICE_PTP_TX_INTERRUPT_ALL:
		/* React to interrupts across all quads. */
		wr32(hw, PFINT_TSYN_MSK + (0x4 * hw->pf_id), (u32)0x1f);
		enable = true;
		break;
	case ICE_PTP_TX_INTERRUPT_NONE:
		/* Do not react to interrupts on any quad. */
		wr32(hw, PFINT_TSYN_MSK + (0x4 * hw->pf_id), (u32)0x0);
		enable = false;
		break;
	case ICE_PTP_TX_INTERRUPT_SELF:
	default:
		enable = pf->ptp.tstamp_config.tx_type == HWTSTAMP_TX_ON;
		break;
	}

	/* Configure the Tx timestamp interrupt */
	val = rd32(hw, PFINT_OICR_ENA);
	if (enable)
		val |= PFINT_OICR_TSYN_TX_M;
	else
		val &= ~PFINT_OICR_TSYN_TX_M;
	wr32(hw, PFINT_OICR_ENA, val);
}

/**
 * ice_set_rx_tstamp - Enable or disable Rx timestamping
 * @pf: The PF pointer to search in
 * @on: bool value for whether timestamps are enabled or disabled
 */
static void ice_set_rx_tstamp(struct ice_pf *pf, bool on)
{
	struct ice_vsi *vsi;
	u16 i;

	vsi = ice_get_main_vsi(pf);
	if (!vsi || !vsi->rx_rings)
		return;

	/* Set the timestamp flag for all the Rx rings */
	ice_for_each_rxq(vsi, i) {
		if (!vsi->rx_rings[i])
			continue;
		vsi->rx_rings[i]->ptp_rx = on;
	}
}

/**
 * ice_ptp_disable_timestamp_mode - Disable current timestamp mode
 * @pf: Board private structure
 *
 * Called during preparation for reset to temporarily disable timestamping on
 * the device. Called during remove to disable timestamping while cleaning up
 * driver resources.
 */
static void ice_ptp_disable_timestamp_mode(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;
	u32 val;

	val = rd32(hw, PFINT_OICR_ENA);
	val &= ~PFINT_OICR_TSYN_TX_M;
	wr32(hw, PFINT_OICR_ENA, val);

	ice_set_rx_tstamp(pf, false);
}

/**
 * __ice_ptp_restore_timestamp_mode - Program the timestamp configuration
 * @pf: Board private structure
 *
 * Program the Tx and Rx timestamping configuration in pf->ptp.tstamp_config
 * into the device, unless PTP is not READY. Do not enable timestamping
 * after ice_ptp_release() disabled it, or while nothing processes the
 * timestamps or updates the cached PHC time. The state lock, which the
 * release holds while it changes the state and disables timestamping,
 * keeps the state from changing meanwhile.
 *
 * Context: must hold pf->ptp.state_lock.
 * Return: 0 on success, -EAGAIN if PTP is not READY.
 */
static int __ice_ptp_restore_timestamp_mode(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;
	bool enable_rx;

	lockdep_assert_held(&pf->ptp.state_lock);

	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return -EAGAIN;

	ice_ptp_cfg_tx_interrupt(pf);

	enable_rx = pf->ptp.tstamp_config.rx_filter == HWTSTAMP_FILTER_ALL;
	ice_set_rx_tstamp(pf, enable_rx);

	/* Trigger an immediate software interrupt to ensure that timestamps
	 * which occurred during reset are handled now.
	 */
	wr32(hw, PFINT_OICR, PFINT_OICR_TSYN_TX_M);
	ice_flush(hw);

	return 0;
}

/**
 * ice_ptp_restore_timestamp_mode - Restore timestamp configuration
 * @pf: Board private structure
 *
 * Called at the end of rebuild to restore the timestamp configuration after
 * a device reset, whatever the PTP state, and by ice_vsi_recfg_qs() to set up
 * the reallocated Rx rings. Does nothing unless PTP is READY, see
 * __ice_ptp_restore_timestamp_mode(). A later successful rebuild restores
 * the configuration then.
 *
 * Context: Acquires pf->ptp.state_lock.
 */
void ice_ptp_restore_timestamp_mode(struct ice_pf *pf)
{
	guard(mutex)(&pf->ptp.state_lock);
	__ice_ptp_restore_timestamp_mode(pf);
}

/**
 * ice_ptp_read_src_clk_reg - Read the source clock register
 * @pf: Board private structure
 * @sts: Optional parameter for holding a pair of system timestamps from
 *       the system clock. Will be ignored if NULL is given.
 * @time: Storage for the source clock time
 *
 * Return: 0 on success, negative error code otherwise.
 */
int ice_ptp_read_src_clk_reg(struct ice_pf *pf,
			     struct ptp_system_timestamp *sts, u64 *time)
{
	struct ice_hw *hw = &pf->hw;
	u32 hi, lo, lo2;
	u8 tmr_idx;

	scoped_guard(rcu) {
		if (!ice_is_primary(hw)) {
			hw = ice_get_primary_hw(pf);
			if (!hw)
				return -ENODEV;
		}

		tmr_idx = ice_get_ptp_src_clock_index(hw);
		guard(spinlock)(&pf->adapter->ptp_gltsyn_time_lock);
		/* Read the system timestamp pre PHC read */
		ptp_read_system_prets(sts);

		if (hw->mac_type == ICE_MAC_E830) {
			*time = rd64(hw, E830_GLTSYN_TIME_L(tmr_idx));

			/* Read the system timestamp post PHC read */
			ptp_read_system_postts(sts);

			return 0;
		}

		lo = rd32(hw, GLTSYN_TIME_L(tmr_idx));

		/* Read the system timestamp post PHC read */
		ptp_read_system_postts(sts);

		hi = rd32(hw, GLTSYN_TIME_H(tmr_idx));
		lo2 = rd32(hw, GLTSYN_TIME_L(tmr_idx));

		if (lo2 < lo) {
			/* if TIME_L rolled over read TIME_L again and update
			 * system timestamps
			 */
			ptp_read_system_prets(sts);
			lo = rd32(hw, GLTSYN_TIME_L(tmr_idx));
			ptp_read_system_postts(sts);
			hi = rd32(hw, GLTSYN_TIME_H(tmr_idx));
		}

	}

	*time = ((u64)hi << 32) | lo;

	return 0;
}

/**
 * ice_ptp_extend_32b_ts - Convert a 32b nanoseconds timestamp to 64b
 * @cached_phc_time: recently cached copy of PHC time
 * @in_tstamp: Ingress/egress 32b nanoseconds timestamp value
 *
 * Hardware captures timestamps which contain only 32 bits of nominal
 * nanoseconds, as opposed to the 64bit timestamps that the stack expects.
 * Note that the captured timestamp values may be 40 bits, but the lower
 * 8 bits are sub-nanoseconds and generally discarded.
 *
 * Extend the 32bit nanosecond timestamp using the following algorithm and
 * assumptions:
 *
 * 1) have a recently cached copy of the PHC time
 * 2) assume that the in_tstamp was captured 2^31 nanoseconds (~2.1
 *    seconds) before or after the PHC time was captured.
 * 3) calculate the delta between the cached time and the timestamp
 * 4) if the delta is smaller than 2^31 nanoseconds, then the timestamp was
 *    captured after the PHC time. In this case, the full timestamp is just
 *    the cached PHC time plus the delta.
 * 5) otherwise, if the delta is larger than 2^31 nanoseconds, then the
 *    timestamp was captured *before* the PHC time, i.e. because the PHC
 *    cache was updated after the timestamp was captured by hardware. In this
 *    case, the full timestamp is the cached time minus the inverse delta.
 *
 * This algorithm works even if the PHC time was updated after a Tx timestamp
 * was requested, but before the Tx timestamp event was reported from
 * hardware.
 *
 * This calculation primarily relies on keeping the cached PHC time up to
 * date. If the timestamp was captured more than 2^31 nanoseconds after the
 * PHC time, it is possible that the lower 32bits of PHC time have
 * overflowed more than once, and we might generate an incorrect timestamp.
 *
 * This is prevented by (a) periodically updating the cached PHC time once
 * a second, and (b) discarding any Tx timestamp packet if it has waited for
 * a timestamp for more than one second.
 */
static u64 ice_ptp_extend_32b_ts(u64 cached_phc_time, u32 in_tstamp)
{
	u32 delta, phc_time_lo;
	u64 ns;

	/* Extract the lower 32 bits of the PHC time */
	phc_time_lo = (u32)cached_phc_time;

	/* Calculate the delta between the lower 32bits of the cached PHC
	 * time and the in_tstamp value
	 */
	delta = (in_tstamp - phc_time_lo);

	/* Do not assume that the in_tstamp is always more recent than the
	 * cached PHC time. If the delta is large, it indicates that the
	 * in_tstamp was taken in the past, and should be converted
	 * forward.
	 */
	if (delta > (U32_MAX / 2)) {
		/* reverse the delta calculation here */
		delta = (phc_time_lo - in_tstamp);
		ns = cached_phc_time - delta;
	} else {
		ns = cached_phc_time + delta;
	}

	return ns;
}

/**
 * ice_ptp_extend_40b_ts - Convert a 40b timestamp to 64b nanoseconds
 * @pf: Board private structure
 * @in_tstamp: Ingress/egress 40b timestamp value
 *
 * The Tx and Rx timestamps are 40 bits wide, including 32 bits of nominal
 * nanoseconds, 7 bits of sub-nanoseconds, and a valid bit.
 *
 *  *--------------------------------------------------------------*
 *  | 32 bits of nanoseconds | 7 high bits of sub ns underflow | v |
 *  *--------------------------------------------------------------*
 *
 * The low bit is an indicator of whether the timestamp is valid. The next
 * 7 bits are a capture of the upper 7 bits of the sub-nanosecond underflow,
 * and the remaining 32 bits are the lower 32 bits of the PHC timer.
 *
 * It is assumed that the caller verifies the timestamp is valid prior to
 * calling this function.
 *
 * Extract the 32bit nominal nanoseconds and extend them. Use the cached PHC
 * time stored in the device private PTP structure as the basis for timestamp
 * extension.
 *
 * See ice_ptp_extend_32b_ts for a detailed explanation of the extension
 * algorithm.
 */
static u64 ice_ptp_extend_40b_ts(struct ice_pf *pf, u64 in_tstamp)
{
	const u64 mask = GENMASK_ULL(31, 0);
	unsigned long discard_time;
	u64 cached_time;

	/* Discard the hardware timestamp if the cached PHC time is too old */
	discard_time = pf->ptp.cached_phc_jiffies + msecs_to_jiffies(2000);
	if (time_is_before_jiffies(discard_time)) {
		pf->ptp.tx_hwtstamp_discarded++;
		return 0;
	}

	/* Discard it as well if there is no cached PHC time at all, which is
	 * how ice_ptp_update_cached_phctime() reports that the source clock
	 * has become unreachable.
	 */
	cached_time = READ_ONCE(pf->ptp.cached_phc_time);
	if (!cached_time) {
		pf->ptp.tx_hwtstamp_discarded++;
		return 0;
	}

	return ice_ptp_extend_32b_ts(cached_time, (in_tstamp >> 8) & mask);
}

/**
 * ice_ptp_tx_tstamp_expired - Check if a Tx timestamp request timed out
 * @start_ns: monotonic time when the timestamp was requested
 *
 * The caller must read @start_ns under the tracker lock, as the slot may be
 * reused concurrently. Compare as signed, so that a start time sampled after
 * the current time is not treated as expired.
 *
 * Return: true if the request has waited longer than
 * ICE_PTP_TX_TSTAMP_TIMEOUT_NS for the hardware to capture a timestamp.
 */
static bool ice_ptp_tx_tstamp_expired(u64 start_ns)
{
	return (s64)(ktime_get_ns() - start_ns) > ICE_PTP_TX_TSTAMP_TIMEOUT_NS;
}

/**
 * ice_ptp_is_tx_tracker_up - Check if Tx tracker is ready for new timestamps
 * @tx: the PTP Tx timestamp tracker to check
 *
 * Check that a given PTP Tx timestamp tracker is up, i.e. that it is ready
 * to accept new timestamp requests.
 *
 * Assumes the tx->lock spinlock is already held.
 */
static bool
ice_ptp_is_tx_tracker_up(struct ice_ptp_tx *tx)
{
	lockdep_assert_held(&tx->lock);

	return tx->init && !tx->disabled;
}

/**
 * ice_ptp_disable_tx_tracker - Close timestamp admission before PHY changes
 * @tx: the PTP Tx timestamp tracker
 *
 * Mark the tracker disabled under tx->lock, so ice_ptp_request_ts() rejects
 * new requests. Requests check readiness and claim a slot under the same
 * lock, so any request admitted earlier is visible in the tracker before
 * the caller marks it stale or resets timestamp state.
 */
static void ice_ptp_disable_tx_tracker(struct ice_ptp_tx *tx)
{
	scoped_guard(spinlock_irqsave, &tx->lock)
		tx->disabled = true;
}

#define ICE_PTP_TX_DRAIN_TRIES	3

/**
 * ice_ptp_tx_slot_retained - Check if a Tx timestamp slot must be drained
 * @tx: the PTP Tx timestamp tracker
 * @idx: index of the slot
 *
 * Return: true if ice_ptp_drop_tx_tracker_skbs() kept the slot in use and
 * draining it may still be attempted. Its PHY slot may hold an unread
 * timestamp, which must be read and discarded before the index is reused.
 *
 * Context: must hold tx->lock, or PTP must be READY.
 */
static bool ice_ptp_tx_slot_retained(struct ice_ptp_tx *tx, u8 idx)
{
	return tx->tstamps[idx].retained &&
	       tx->tstamps[idx].drain_tries < ICE_PTP_TX_DRAIN_TRIES;
}

/**
 * ice_ptp_tx_slot_quarantined - Check if a Tx timestamp slot is quarantined
 * @tx: the PTP Tx timestamp tracker
 * @idx: index of the slot
 *
 * On E810 with the low latency Tx timestamp interrupt, each drain attempt
 * keeps the low latency interface busy until the request completes or is
 * abandoned. Elsewhere, a failed read is retried on every pass, and the Tx
 * timestamp interrupt is fired again as long as the slot is pending.
 *
 * Return: true if draining a retained slot was attempted
 * ICE_PTP_TX_DRAIN_TRIES times without success. Its PHY slot may still hold the timestamp of a
 * dropped packet, so the index stays in use, but it is no longer requested.
 * The attempts start over after the next successful rebuild, see
 * ice_ptp_rebuild(), and a flush of the tracker which clears the PHY slot
 * releases the index.
 *
 * Context: must hold tx->lock.
 */
static bool ice_ptp_tx_slot_quarantined(struct ice_ptp_tx *tx, u8 idx)
{
	return tx->tstamps[idx].retained &&
	       tx->tstamps[idx].drain_tries >= ICE_PTP_TX_DRAIN_TRIES;
}

/**
 * ice_ptp_restart_tx_drain - Retry draining the quarantined Tx timestamp slots
 * @tx: the PTP Tx timestamp tracker
 *
 * Called after a successful rebuild, which may have made the low latency
 * interface usable again.
 */
static void ice_ptp_restart_tx_drain(struct ice_ptp_tx *tx)
{
	u8 idx;

	guard(spinlock_irqsave)(&tx->lock);
	if (!tx->in_use)
		return;

	for_each_set_bit(idx, tx->in_use, tx->len)
		tx->tstamps[idx].drain_tries = 0;
}

/**
 * ice_ptp_ll_ts_pending - Count the slots which may be requested
 * @tx: the PTP Tx timestamp tracker
 *
 * Context: must hold tx->lock.
 * Return: the number of slots in use which are not quarantined.
 */
static unsigned int ice_ptp_ll_ts_pending(struct ice_ptp_tx *tx)
{
	unsigned int pending = 0;
	u8 idx;

	for_each_set_bit(idx, tx->in_use, tx->len)
		if (!ice_ptp_tx_slot_quarantined(tx, idx))
			pending++;

	return pending;
}

/**
 * ice_ptp_req_next_tx_single_tstamp - Request the next Tx timestamp from FW
 * @tx: the PTP Tx timestamp tracker
 *
 * Request the timestamp of the next outstanding slot after the last one
 * requested through the low latency interface, with a completion interrupt.
 * Only one such request is outstanding at a time, as its completion is
 * matched to the slot through tx->last_ll_ts_idx_read, so do nothing while
 * one is in progress. Drop the requests which have waited for more than 2
 * seconds, and move on to the next slot, so that the chain of requests does
 * not stop at an expired one, unless its slot must be drained, see
 * ice_ptp_tx_slot_retained(). Do nothing unless PTP is READY, as the
 * trackers may be flushed otherwise, and the flush must not find a request
 * in flight which the hardware may never complete.
 *
 * Context: must hold tx->lock.
 */
void ice_ptp_req_next_tx_single_tstamp(struct ice_ptp_tx *tx)
{
	struct ice_e810_params *params;
	struct ice_ptp_port *ptp_port;
	unsigned long flags;
	struct sk_buff *skb;
	struct ice_pf *pf;
	unsigned int bit;
	int req;
	u8 idx;

	lockdep_assert_held(&tx->lock);

	if (!tx->init || tx->ll_ts_inhibit)
		return;

	ptp_port = container_of(tx, struct ice_ptp_port, tx);
	pf = ptp_port_to_pf(ptp_port);
	params = &pf->hw.ptp.phy.e810;

	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return;

	spin_lock_irqsave(&params->atqbal_wq.lock, flags);

	if (params->atqbal_flags & ATQBAL_FLAGS_INTR_IN_PROGRESS)
		goto out_unlock;

	/* Request the first slot after the last one requested which is still
	 * waiting, or must be drained. Go on past it to drop every expired
	 * request, so that a slot which cannot be requested for now, for
	 * instance while an abandoned request keeps the interface busy, does
	 * not keep them from being dropped.
	 */
	req = -1;
	for_each_set_bit_wrap(bit, tx->in_use, tx->len,
			      tx->last_ll_ts_idx_read + 1) {
		if (ice_ptp_tx_slot_quarantined(tx, bit)) {
			/* Warn once, when the slot is first skipped */
			if (tx->tstamps[bit].drain_tries ==
			    ICE_PTP_TX_DRAIN_TRIES) {
				tx->tstamps[bit].drain_tries++;
				dev_warn(ice_pf_to_dev(pf),
					 "Could not drain Tx timestamp index %u, keeping it reserved\n",
					 bit);
			}
			continue;
		}

		/* A slot kept reserved by ice_ptp_drop_tx_tracker_skbs() may
		 * still hold an unread timestamp. Read it before the index is
		 * reused, however long it has waited.
		 */
		if (!ice_ptp_tx_tstamp_expired(tx->tstamps[bit].start_ns) ||
		    ice_ptp_tx_slot_retained(tx, bit)) {
			if (req < 0)
				req = bit;
			continue;
		}

		/* Count the number of Tx timestamps that timed out */
		pf->ptp.tx_hwtstamp_timeouts++;

		skb = tx->tstamps[bit].skb;
		tx->tstamps[bit].skb = NULL;
		clear_bit(bit, tx->in_use);

		dev_kfree_skb_any(skb);
	}

	/* Only quarantined slots left, or none */
	if (req < 0)
		goto out_unlock;
	idx = req;

	/* An abandoned request may still be executing, see
	 * ice_ptp_abort_ll_ts_req(). Do not overwrite it, the next Tx timestamp
	 * interrupt or the periodic work retries. Do not issue a request during
	 * a device reset either, which would lose it.
	 */
	if (READ_ONCE(pf->hw.reset_ongoing) ||
	    (rd32(&pf->hw, REG_LL_PROXY_H) & REG_LL_PROXY_H_EXEC))
		goto out_unlock;

	ice_trace(tx_tstamp_fw_req, ice_ptp_tx_netdev(tx),
		    tx->tstamps[idx].skb, idx, tx->tstamps[idx].claim);

	params->atqbal_flags |= ATQBAL_FLAGS_INTR_IN_PROGRESS;

	/* Write TS index to read to the PF register so the FW can read it */
	wr32(&pf->hw, REG_LL_PROXY_H,
	     REG_LL_PROXY_H_TS_INTR_ENA | FIELD_PREP(REG_LL_PROXY_H_TS_IDX, idx) |
	     REG_LL_PROXY_H_EXEC);
	tx->last_ll_ts_idx_read = idx;
	tx->ll_ts_req_start = jiffies;
	if (tx->tstamps[idx].retained)
		tx->tstamps[idx].drain_tries++;

	/* A restart is served by this request */
	if (tx->ll_ts_rearm) {
		tx->ll_ts_rearm = false;
		tx->ll_ts_misses = 0;
	}

out_unlock:
	spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);
}

/**
 * ice_ptp_end_ll_ts_req_locked - Mark the low latency request as finished
 * @hw: pointer to the HW struct
 * @unfinished: the firmware did not finish the request, which is abandoned
 *
 * Clear ATQBAL_FLAGS_INTR_IN_PROGRESS and wake up the threads waiting to use
 * the low latency interface. An abandoned request cannot be cancelled, and
 * the firmware may still finish it. Every user of the interface therefore
 * checks that REG_LL_PROXY_H_EXEC is clear before it writes a new command,
 * and fails instead of overwriting the request if it is not. If the firmware
 * never finishes the request, the interface stays unusable until a device
 * reset reinitializes the register, which the periodic work requests, see
 * ice_ptp_check_ll_proxy_stuck(), but the driver no longer waits for it
 * without a bound.
 *
 * Context: must hold the atqbal_wq lock.
 */
static void ice_ptp_end_ll_ts_req_locked(struct ice_hw *hw, bool unfinished)
{
	struct ice_e810_params *params = &hw->ptp.phy.e810;

	lockdep_assert_held(&params->atqbal_wq.lock);

	if (unfinished)
		dev_warn_ratelimited(ice_hw_to_dev(hw),
				     "Abandoning unfinished low latency Tx timestamp request\n");

	params->atqbal_flags &= ~ATQBAL_FLAGS_INTR_IN_PROGRESS;
	wake_up_locked(&params->atqbal_wq);
}

/**
 * ice_ptp_abort_ll_ts_req - Abandon an in-flight low latency Tx TS request
 * @pf: Board private structure
 *
 * Give the firmware up to REG_LL_PROXY_H_TIMEOUT_US to finish an in-flight
 * low latency Tx timestamp request, then clear ATQBAL_FLAGS_INTR_IN_PROGRESS
 * and wake up the waiters. A device reset drops the request, and the
 * completion interrupt does not reach ice_ptp_complete_tx_single_tstamp()
 * once the tracker is released, so the flag would otherwise never be
 * cleared and the next low latency interface access would block forever.
 * If the firmware did not finish the request, it stays in REG_LL_PROXY_H, see
 * ice_ptp_end_ll_ts_req_locked().
 *
 * ice_ll_ts_intr() issues no new request unless PTP is READY and the tracker
 * initialized. Wait for a handler which may still have seen them, so that it
 * issues no request after this returns, until PTP is READY again. The Tx
 * timestamp interrupt and the periodic work also issue requests. They are
 * covered by tx->init and tx->ll_ts_inhibit, checked under tx->lock, or,
 * when PTP is not READY, by the callers: reset preparation synchronizes the
 * miscellaneous interrupt and cancels the periodic work, and
 * ice_ptp_ts_irq() does nothing while a reset is pending.
 *
 * Context: PTP must not be READY, tx->init must be cleared, or
 * tx->ll_ts_inhibit must be set, as ice_ptp_flush_port_tx_tracker() does for
 * the sibling PFs of the clock owner, which may still be READY.
 */
static void ice_ptp_abort_ll_ts_req(struct ice_pf *pf)
{
	struct ice_e810_params *params = &pf->hw.ptp.phy.e810;
	struct ice_hw *hw = &pf->hw;
	unsigned long flags;
	u32 val;

	if (!hw->dev_caps.ts_dev_info.ts_ll_int_read)
		return;

	/* The LL_TS vector is set up whenever the firmware reports
	 * ts_ll_int_read, whatever the MAC type.
	 */
	synchronize_irq(pf->ll_ts_irq.virq);

	if (hw->mac_type != ICE_MAC_E810)
		return;

	spin_lock_irqsave(&params->atqbal_wq.lock, flags);
	if (params->atqbal_flags & ATQBAL_FLAGS_INTR_IN_PROGRESS) {
		bool unfinished;

		unfinished = read_poll_timeout_atomic(rd32, val,
						      !FIELD_GET(REG_LL_PROXY_H_EXEC, val),
						      10, REG_LL_PROXY_H_TIMEOUT_US,
						      false, hw, REG_LL_PROXY_H);
		ice_ptp_end_ll_ts_req_locked(hw, unfinished);
	}
	spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);
}

/* The firmware completes a low latency request within
 * REG_LL_PROXY_H_TIMEOUT_US. One still executing after much longer is not
 * expected to finish.
 */
#define ICE_PTP_LL_TS_REQ_TIMEOUT	msecs_to_jiffies(100)

/* Periodic work runs which find the low latency interface stuck before a PF
 * reset is requested, see ice_ptp_check_ll_proxy_stuck().
 */
#define ICE_PTP_LL_PROXY_STUCK_RUNS	2

/**
 * ice_ptp_check_ll_proxy_stuck - Request a PF reset if the LL interface hangs
 * @pf: Board private structure
 * @exec: REG_LL_PROXY_H_EXEC was seen set
 * @in_progress: ATQBAL_FLAGS_INTR_IN_PROGRESS was seen set
 *
 * Every user of the low latency interface holds the atqbal_wq lock across
 * its command, or sets ATQBAL_FLAGS_INTR_IN_PROGRESS. A command seen
 * executing under the lock without the flag has been abandoned, or has
 * timed out, and nothing waits for it any more. If the firmware never
 * finishes it, every later user fails with -EBUSY, see
 * ice_ptp_ll_proxy_check_idle(). Request a PF reset once such a command is
 * seen on ICE_PTP_LL_PROXY_STUCK_RUNS runs in a row of the periodic work. Do
 * not request another one until EXEC is seen clear again, so that a reset
 * which does not clear the register does not lead to a loop of resets.
 *
 * Context: called from the periodic work only.
 */
static void ice_ptp_check_ll_proxy_stuck(struct ice_pf *pf, bool exec,
					 bool in_progress)
{
	struct ice_ptp *ptp = &pf->ptp;

	if (!exec) {
		ptp->ll_proxy_stuck_runs = 0;
		ptp->ll_proxy_reset_requested = false;
		return;
	}

	if (in_progress || ptp->ll_proxy_reset_requested ||
	    ++ptp->ll_proxy_stuck_runs < ICE_PTP_LL_PROXY_STUCK_RUNS)
		return;

	if (ice_schedule_reset(pf, ICE_RESET_PFR))
		return;

	ptp->ll_proxy_reset_requested = true;
	dev_warn(ice_pf_to_dev(pf),
		 "Low latency timestamp interface not responding, requesting a PF reset\n");
}

/* How long the completion interrupt waits for EXEC to clear, in hard IRQ */
#define ICE_PTP_LL_TS_IRQ_POLL_US	20

/**
 * ice_ptp_kick_ll_tx_tstamp - Restart low latency Tx timestamp requests
 * @pf: Board private structure
 *
 * Each low latency Tx timestamp request is issued from the completion of the
 * previous one, or from a Tx timestamp interrupt, so the chain of requests
 * stops when a completion interrupt is lost, and is not restarted after a
 * reset until another Tx timestamp interrupt arrives. Called from the
 * periodic work to complete a request whose completion interrupt was lost or
 * came before EXEC cleared, or to abandon it if the firmware never finished
 * it, which also clears
 * ATQBAL_FLAGS_INTR_IN_PROGRESS for the other users of the low latency
 * interface, and to request the next outstanding timestamp. No new request
 * is issued right after abandoning one, so that the woken waiters can use the
 * interface before the flag is set again. The firmware may still finish the
 * abandoned request, though, and the completion interrupt then issues the
 * next one, which may come before the waiters.
 */
static void ice_ptp_kick_ll_tx_tstamp(struct ice_pf *pf)
{
	struct ice_e810_params *params = &pf->hw.ptp.phy.e810;
	struct ice_ptp_tx *tx = &pf->ptp.port.tx;
	unsigned long flags;
	bool in_progress, executing, exec;

	if (pf->hw.mac_type != ICE_MAC_E810 ||
	    !pf->hw.dev_caps.ts_dev_info.ts_ll_int_read ||
	    READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return;

	/* PTP stays READY after the reset interrupt until the service task
	 * prepares for the reset. The proxy registers do not hold a timestamp
	 * after a reset, and a new request would be lost. Check
	 * hw->reset_ongoing, which the reset interrupt sets, rather than the
	 * reset state bits, which are still set when the rebuild queues this
	 * work to restart the requests. This check is only best effort, as
	 * the reset interrupt may come right after it, so the completion and
	 * the request check it again under the atqbal_wq lock.
	 */
	if (READ_ONCE(pf->hw.reset_ongoing))
		return;

	/* ice_ll_ts_intr() also holds tx->lock, so the completion of the
	 * request cannot be handled concurrently.
	 */
	guard(spinlock_irqsave)(&tx->lock);
	if (!tx->init)
		return;

	spin_lock_irqsave(&params->atqbal_wq.lock, flags);
	in_progress = params->atqbal_flags & ATQBAL_FLAGS_INTR_IN_PROGRESS;
	exec = rd32(&pf->hw, REG_LL_PROXY_H) & REG_LL_PROXY_H_EXEC;
	executing = in_progress && exec;
	if (executing && time_is_before_jiffies(tx->ll_ts_req_start +
						ICE_PTP_LL_TS_REQ_TIMEOUT)) {
		/* The firmware never finished the request. Abandon it, and
		 * leave the interface to the woken waiters until the next
		 * tick or Tx timestamp interrupt restarts the requests.
		 */
		ice_ptp_end_ll_ts_req_locked(&pf->hw, true);
		spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);
		return;
	}
	spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);

	ice_ptp_check_ll_proxy_stuck(pf, exec, in_progress);

	if (in_progress && !executing) {
		/* The firmware finished, but the completion interrupt was
		 * lost, or found EXEC still set. If it is only late, it finds
		 * no request in progress, or the next one, matched through
		 * tx->last_ll_ts_idx_read.
		 */
		ice_debug(&pf->hw, ICE_DBG_PTP, "Low latency Tx timestamp completion not handled by its interrupt\n");
		ice_ptp_complete_tx_single_tstamp(tx);
	}

	tx->ll_ts_rearm = true;
	ice_ptp_req_next_tx_single_tstamp(tx);
}

/**
 * ice_ptp_complete_tx_single_tstamp - Complete Tx timestamp for a port
 * @tx: the PTP Tx timestamp tracker
 *
 * Return: true if the next low latency request may be issued right away,
 * false if the request is still in flight, or if the slot it read holds no
 * new timestamp yet and every pending slot was found so since the last
 * timestamp or restart of the requests. Requesting such slots again right
 * away could keep the low latency interface busy until they expire, so leave
 * them to the next Tx timestamp interrupt or the periodic work. Other pending
 * slots are requested right away, as their Tx timestamp interrupt may have
 * been ignored while this request was in flight. A Tx timestamp interrupt or
 * restart which came while the request was in flight is served by one more
 * request, as it may be for the slot that was just read. Also false if PTP is
 * not READY or a device reset is signalled: the request is then ended, but
 * its timestamp is not consumed, and no miss is counted.
 *
 * Context: must hold tx->lock.
 */
bool ice_ptp_complete_tx_single_tstamp(struct ice_ptp_tx *tx)
{
	struct skb_shared_hwtstamps shhwtstamps = {};
	u8 idx = tx->last_ll_ts_idx_read;
	struct ice_e810_params *params;
	struct ice_ptp_port *ptp_port;
	u64 raw_tstamp, tstamp;
	bool drop_ts = false;
	struct sk_buff *skb;
	unsigned long flags;
	struct device *dev;
	struct ice_pf *pf;
	u32 reg_ll_high;

	if (!tx->init || tx->last_ll_ts_idx_read < 0)
		return true;

	ptp_port = container_of(tx, struct ice_ptp_port, tx);
	pf = ptp_port_to_pf(ptp_port);
	dev = ice_pf_to_dev(pf);
	params = &pf->hw.ptp.phy.e810;

	spin_lock_irqsave(&params->atqbal_wq.lock, flags);

	/* The request may have been abandoned, after a reset or a lost
	 * completion, or completed by ice_ptp_kick_ll_tx_tstamp() already. The
	 * proxy registers then do not hold a timestamp for
	 * tx->last_ll_ts_idx_read.
	 */
	if (!(params->atqbal_flags & ATQBAL_FLAGS_INTR_IN_PROGRESS)) {
		spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);
		dev_dbg(dev, "%s: low latency interrupt request not in progress\n",
			__func__);
		return true;
	}

	/* When the EXEC bit is cleared, the TS is ready in the register. The
	 * completion interrupt may become visible slightly before the EXEC
	 * clear, so give the firmware a moment. If EXEC stays set, the request
	 * is still in flight, for instance when the interrupt for a request
	 * which ice_ptp_kick_ll_tx_tstamp() already completed arrives late.
	 * Leave it in progress then. Its own completion interrupt may follow,
	 * but if this was that interrupt, and EXEC only cleared after the
	 * wait, no other one comes. Queue the periodic work right away, which
	 * completes the request once EXEC is clear, so that the requests and
	 * the other users of the interface do not wait for its next run.
	 * Completing a request whose EXEC bit clears during the wait is
	 * correct either way, as the completion is matched through
	 * tx->last_ll_ts_idx_read.
	 */
	if (read_poll_timeout_atomic(rd32, reg_ll_high,
				     !(reg_ll_high & REG_LL_PROXY_H_EXEC), 1,
				     ICE_PTP_LL_TS_IRQ_POLL_US, false, &pf->hw,
				     REG_LL_PROXY_H)) {
		spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);
		dev_dbg(dev, "%s: low latency Tx timestamp request still in progress\n",
			__func__);
		/* The kworker outlives the tracker, which is initialized */
		kthread_mod_delayed_work(pf->ptp.kworker, &pf->ptp.work, 0);
		return false;
	}

	ice_trace(tx_tstamp_fw_done, ice_ptp_tx_netdev(tx),
		      tx->tstamps[idx].skb, idx, tx->tstamps[idx].claim);

	/* Read the low 32 bit value only once EXEC is seen clear, so that both
	 * halves belong to the same request.
	 */
	raw_tstamp = rd32(&pf->hw, REG_LL_PROXY_L);

	/* Wake up threads waiting on low latency interface */
	ice_ptp_end_ll_ts_req_locked(&pf->hw, false);

	spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);

	/* A reset drops the request in flight, and the proxy registers then do
	 * not hold a timestamp, but ice_ll_ts_intr() may run again before
	 * ice_ptp_rebuild() abandons the request. Only consume a timestamp
	 * while PTP is READY, and no device reset is signalled: PTP stays
	 * READY after the reset interrupt until the service task prepares for
	 * the reset.
	 */
	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY ||
	    READ_ONCE(pf->hw.reset_ongoing))
		return false;

	/* High 8 bit value of the TS is on the bits 16:23 */
	raw_tstamp |= ((u64)FIELD_GET(REG_LL_PROXY_H_TS_HIGH, reg_ll_high)) << 32;

	/* Devices using this interface always verify the timestamp differs
	 * relative to the last cached timestamp value. A retained slot is
	 * drained with whatever it holds, which is cached so that a later
	 * request on this index does not take it for a new timestamp.
	 */
	if (raw_tstamp == tx->tstamps[idx].cached_tstamp &&
	    !tx->tstamps[idx].retained) {
		/* A Tx timestamp interrupt seen while this request was in
		 * flight may be for this very slot, captured after the
		 * firmware read it. Request it again then.
		 */
		if (tx->ll_ts_rearm) {
			tx->ll_ts_rearm = false;
			tx->ll_ts_misses = 0;
			return true;
		}

		return ++tx->ll_ts_misses < ice_ptp_ll_ts_pending(tx);
	}

	tx->ll_ts_misses = 0;

	tx->tstamps[idx].cached_tstamp = raw_tstamp;
	clear_bit(idx, tx->in_use);
	skb = tx->tstamps[idx].skb;
	tx->tstamps[idx].skb = NULL;
	if (test_and_clear_bit(idx, tx->stale))
		drop_ts = true;

	if (!skb)
		return true;

	if (drop_ts) {
		dev_kfree_skb_any(skb);
		return true;
	}

	/* Extend the timestamp using cached PHC time */
	tstamp = ice_ptp_extend_40b_ts(pf, raw_tstamp);
	if (tstamp) {
		shhwtstamps.hwtstamp = ns_to_ktime(tstamp);
		ice_trace(tx_tstamp_complete, ice_ptp_tx_netdev(tx), skb, idx,
			    tx->tstamps[idx].claim);

		/* Count the number of Tx timestamps that succeeded */
		pf->ptp.tx_hwtstamp_good++;
	}

	ice_trace(tx_tstamp_pkt_cleaned, ice_ptp_tx_netdev(tx), skb, idx,
		  tx->tstamps[idx].claim);
	skb_tstamp_tx(skb, &shhwtstamps);
	dev_kfree_skb_any(skb);

	return true;
}

/**
 * ice_ptp_tx_slot_unchanged - Check that a slot still holds the same request
 * @tx: the PTP Tx timestamp tracker
 * @idx: the slot index
 * @claim: the claim number of the request
 *
 * The slot may be released, for instance by the clock owner flushing the
 * tracker on rebuild, and claimed by a new request while its timestamp is
 * processed without the tracker lock held. Must be called with the tracker
 * lock held.
 *
 * Return: true if the slot is still in use by the request with @claim.
 */
static bool ice_ptp_tx_slot_unchanged(struct ice_ptp_tx *tx, u8 idx,
				      u32 claim)
{
	lockdep_assert_held(&tx->lock);

	/* The tracker buffers are detached under the same lock when the
	 * tracker is released while this slot is being processed.
	 */
	return tx->tstamps && test_bit(idx, tx->in_use) &&
	       tx->tstamps[idx].claim == claim;
}

/**
 * ice_ptp_clear_untracked_tstamps - Clear timestamps left in free slots
 * @tx: the PTP Tx timestamp tracker
 * @tstamp_ready: the Tx timestamp ready bitmap of the block
 *
 * A timestamp can be latched into a slot which is no longer in use, after
 * its request was flushed or timed out, or by a previous driver instance, as
 * the E830 timestamp memory is never reset. Nothing reads it until the slot
 * is reused, and its ready bit keeps the periodic work triggering the Tx
 * timestamp interrupt. Clear such timestamps under the tracker lock, so that
 * no slot is claimed meanwhile. The caller has seen their ready bits set, so
 * clear them without reading the valid bits again.
 */
static void ice_ptp_clear_untracked_tstamps(struct ice_ptp_tx *tx,
					    u64 tstamp_ready)
{
	struct ice_ptp_port *ptp_port = container_of(tx, struct ice_ptp_port,
						     tx);
	struct ice_hw *hw = &ptp_port_to_pf(ptp_port)->hw;
	unsigned long flags;
	u8 idx;

	spin_lock_irqsave(&tx->lock, flags);
	if (!tx->init) {
		spin_unlock_irqrestore(&tx->lock, flags);
		return;
	}
	for (idx = 0; idx < tx->len; idx++) {
		u8 phy_idx = idx + tx->offset;

		if (tstamp_ready & BIT_ULL(phy_idx) &&
		    !test_bit(idx, tx->in_use)) {
			int err = ice_clear_phy_tstamp(hw, tx->block, phy_idx);

			ice_trace(tx_tstamp_unexpected, ice_ptp_tx_netdev(tx),
				  phy_idx, err);
		}
	}
	spin_unlock_irqrestore(&tx->lock, flags);
}

/**
 * ice_ptp_tx_tstamp_late - Check whether an E825 or E830 Tx timestamp completed late
 * @pf: Board private structure
 * @tstamp: the extended timestamp in nanoseconds
 * @submit_ns: monotonic time when the frame was submitted for DMA, or 0
 * @pass_ns: monotonic time when the processing pass reading it started
 *
 * Measure from the submission of the frame for DMA, see
 * ice_ptp_tx_submitted(), rather than from the timestamp request, so that the
 * time spent in the transmit path before the frame reaches the hardware does
 * not count. Measure up to the start of the processing pass rather than to
 * the completion, so that the time spent reading the timestamps of the slots
 * and ports processed before it in the same pass over the sideband queue does
 * not count. The interval still includes the time the frame waits in the Tx
 * ring, behind other frames or pause frames, and the interrupt latency. For a
 * timestamp latched after its port was processed in a pass, it also includes
 * the rest of that pass, and up to the period of the periodic work for a
 * timestamp only picked up by its fallback. It is therefore an upper bound
 * of the time the PHY took to capture the timestamp, and delays outside of
 * the PHY alone can get a valid timestamp rejected. Compare as signed, so
 * that a frame submitted after the pass started is not taken for a late one.
 * A frame whose submission time was not recorded is not checked.
 *
 * Return: true if an E825 or E830 Tx timestamp was still pending more than
 * ICE_PTP_TX_TSTAMP_LATE_NS after its frame was submitted for DMA, which
 * indicates that the PHY timestamp block stalled.
 */
static bool ice_ptp_tx_tstamp_late(struct ice_pf *pf, u64 tstamp,
				   u64 submit_ns, u64 pass_ns)
{
	if (!tstamp || !submit_ns ||
	    (pf->hw.mac_type != ICE_MAC_GENERIC_3K_E825 &&
	     pf->hw.mac_type != ICE_MAC_E830))
		return false;

	return (s64)(pass_ns - submit_ns) > ICE_PTP_TX_TSTAMP_LATE_NS;
}

/**
 * ice_ptp_tx_tstamp_recover - Start recovery after a late E825/E830 Tx timestamp
 * @ptp_port: the PTP port the timestamp belongs to
 * @restarts: tx_tstamp_restarts of the port when the timestamp was read
 *
 * The PHY timestamp block may be out of sync, so neither the requests in
 * flight nor new ones can be trusted. Disable new requests, mark the requests
 * in flight stale and mark the port for recovery, all under tx->lock, as the
 * PHY restart clears the flags under it. Then queue the recovery work of the
 * PF right away, rather than leaving it to the periodic work.
 *
 * Do nothing if the PHY timestamp block was restarted since the timestamp
 * was read, as the restart already reset the timestamp state, or within
 * ICE_PTP_TX_TSTAMP_RECOVERY_COOLDOWN_NS of the last successful recovery,
 * so that late timestamps caused by Tx load cannot restart the PHY over and
 * over. Do nothing either while new requests are disabled, as a recovery is
 * then already pending, or the PHY is stopped, for instance on link-down or
 * after a parallel fault, and is restarted by the path which stopped it.
 */
static void ice_ptp_tx_tstamp_recover(struct ice_ptp_port *ptp_port,
				      u32 restarts)
{
	struct ice_pf *pf = ptp_port_to_pf(ptp_port);
	struct ice_ptp_tx *tx = &ptp_port->tx;
	unsigned long flags;
	bool start, queued;

	spin_lock_irqsave(&tx->lock, flags);
	start = !tx->disabled && restarts == ptp_port->tx_tstamp_restarts &&
		(!ptp_port->tx_tstamp_recovered_ns ||
		 ktime_get_ns() - ptp_port->tx_tstamp_recovered_ns >
		 ICE_PTP_TX_TSTAMP_RECOVERY_COOLDOWN_NS);
	if (start) {
		tx->disabled = true;
		WRITE_ONCE(ptp_port->tx_tstamp_recovery_pending, true);
		bitmap_or(tx->stale, tx->stale, tx->in_use, tx->len);
	}
	spin_unlock_irqrestore(&tx->lock, flags);

	/* The kworker outlives the callers: the clock owner holds a port
	 * reference, which ice_ptp_release() waits for, and an E830 PF calls
	 * this from its Tx timestamp interrupt, which the release synchronizes
	 * before ice_ptp_deinit_work() cancels the work again.
	 */
	if (start && READ_ONCE(pf->ptp.state) == ICE_PTP_READY)
		queued = kthread_queue_work(pf->ptp.kworker,
					    &pf->ptp.tx_tstamp_recovery_work);
	else
		queued = false;

	ice_trace(ptp_tx_tstamp_recover, pf, ptp_port->port_num, restarts,
		  READ_ONCE(ptp_port->tx_tstamp_restarts), start, queued);
}

/**
 * __ice_ptp_process_tx_tstamp - Process Tx timestamps for a port
 * @tx: the PTP Tx timestamp tracker
 * @pass_ns: monotonic time when the processing pass started, before the
 *           timestamps of any port were read
 *
 * Process timestamps captured by the PHY associated with this port. To do
 * this, take a snapshot of the indexes in use, and loop over each index of
 * the snapshot whose request is still the same, performing the following
 * steps:
 *
 * If a given index has a valid timestamp, perform the following steps:
 *
 * 1) check that the timestamp request is not stale
 * 2) check that a timestamp is ready and available in the PHY memory bank
 * 3) read and copy the timestamp out of the PHY register
 * 4) unlock the index by clearing the associated in_use bit
 * 5) check if the timestamp is stale, and discard if so
 * 6) extend the 40 bit timestamp value to get a 64 bit timestamp value
 * 7) send this 64 bit timestamp to the stack
 *
 * Note that we do not hold the tracking lock while reading the Tx timestamp.
 * This is because reading the timestamp requires taking a mutex that might
 * sleep. E830 is the exception: its timestamp block is accessed with plain
 * register reads, so it clears the timestamps left in free slots under the
 * lock, and reads the timestamp of each slot in use under the lock as well.
 * Reading an E830 timestamp clears it, so the read must not consume the
 * timestamp of a request which claimed the slot again meanwhile.
 *
 * The only place where we set in_use is when a new timestamp is initiated
 * with a slot index. This is only called in the hard xmit routine where an
 * SKB has a request flag set. Besides this function, the bit is cleared when
 * the tracker is flushed, for instance by the clock owner on rebuild, and
 * when a low latency request completes or times out. The index may then be
 * claimed again while this function processes it without the lock. Each
 * request gets a new claim number, and the snapshot records the last one
 * handed out. A request with a later claim number was made after the snapshot
 * and the ready bitmap read, and is left to the next run. The claim number of
 * each request is checked again before its slot is released. The low latency
 * completion does not use claim numbers. It runs under the lock, and a flush
 * abandons the low latency request in flight first, so that its completion
 * cannot complete a request which claimed the slot again.
 *
 * If a Tx thread starts a new timestamp, we might not begin processing it
 * right away but we will notice it at the end when we re-queue the task.
 *
 * If a Tx thread starts a new timestamp just after this function exits, the
 * interrupt for that timestamp should re-trigger this function once
 * a timestamp is ready.
 *
 * In cases where the PTP hardware clock was directly adjusted, some
 * timestamps may not be able to safely use the timestamp extension math. In
 * this case, software will set the stale bit for any outstanding Tx
 * timestamps when the clock is adjusted. Then this function will discard
 * those captured timestamps instead of sending them to the stack.
 *
 * If a Tx packet has been waiting for more than 2 seconds, it is not possible
 * to correctly extend the timestamp using the cached PHC time. It is
 * extremely unlikely that a packet will ever take this long to timestamp. If
 * we detect a Tx timestamp request that has waited for this long we assume
 * the packet will never be sent by hardware and discard it without reading
 * the timestamp register.
 */
static void __ice_ptp_process_tx_tstamp(struct ice_ptp_tx *tx, u64 pass_ns)
{
	DECLARE_BITMAP(in_use, INDEX_PER_PORT_MAX);
	struct ice_ptp_port *ptp_port;
	unsigned long flags;
	u32 tstamp_good = 0;
	u64 tstamp_ready;
	u32 last_claim;
	struct ice_pf *pf;
	struct ice_hw *hw;
	bool link_up;
	int err;
	u8 idx;

	ptp_port = container_of(tx, struct ice_ptp_port, tx);
	pf = ptp_port_to_pf(ptp_port);
	hw = &pf->hw;

	if (!tx->init)
		return;

	/* Snapshot the slots in use and the last claim number before reading
	 * the ready bitmap. A slot claimed afterwards may have had a stale
	 * timestamp cleared by ice_ptp_request_ts() after the ready bitmap was
	 * read, and must not be judged by it.
	 */
	spin_lock_irqsave(&tx->lock, flags);
	bitmap_copy(in_use, tx->in_use, tx->len);
	last_claim = tx->last_claim;
	spin_unlock_irqrestore(&tx->lock, flags);

	/* E830 also clears the timestamps left in free slots below */
	if (bitmap_empty(in_use, tx->len) && hw->mac_type != ICE_MAC_E830)
		return;

	/* Read the Tx ready status first */
	if (tx->has_ready_bitmap) {
		err = ice_get_phy_tx_tstamp_ready(hw, tx->block, &tstamp_ready);
		if (err) {
			ice_trace(tx_tstamp_ready_fault, ice_ptp_tx_netdev(tx),
				  tx, -1, err, false);
			return;
		}
	}

	/* Drop packets if the link went down */
	link_up = ptp_port->link_up;

	/* The E830 timestamp block is accessed with plain register reads,
	 * which may be done under the tracker lock.
	 */
	if (hw->mac_type == ICE_MAC_E830)
		ice_ptp_clear_untracked_tstamps(tx, tstamp_ready);

	for_each_set_bit(idx, in_use, tx->len) {
		struct skb_shared_hwtstamps shhwtstamps = {};
		u8 phy_idx = idx + tx->offset;
		u64 raw_tstamp = 0, start_ns, submit_ns, tstamp;
		bool retained, quarantined;
		bool drop_ts = !link_up;
		struct sk_buff *skb;
		u32 claim, restarts;

		/* Skip a slot released since the snapshot, or released and
		 * claimed again, by a request made after the snapshot.
		 */
		spin_lock_irqsave(&tx->lock, flags);
		if (!tx->tstamps) {
			/* Released since the snapshot, see
			 * ice_ptp_release_tx_tracker().
			 */
			spin_unlock_irqrestore(&tx->lock, flags);
			break;
		}
		claim = tx->tstamps[idx].claim;
		skb = tx->tstamps[idx].skb;
		start_ns = tx->tstamps[idx].start_ns;
		retained = tx->tstamps[idx].retained;
		/* Only a flush which clears its PHY slot releases it */
		quarantined = ice_ptp_tx_slot_quarantined(tx, idx);
		if (!test_bit(idx, tx->in_use) ||
		    (s32)(claim - last_claim) > 0 || quarantined) {
			spin_unlock_irqrestore(&tx->lock, flags);
			continue;
		}
		spin_unlock_irqrestore(&tx->lock, flags);

		/* Drop packets which have waited for more than 2 seconds */
		if (ice_ptp_tx_tstamp_expired(start_ns)) {
			drop_ts = true;

			/* Count the number of Tx timestamps that timed out.
			 * A retained slot was counted when its SKB was
			 * dropped.
			 */
			if (!retained)
				pf->ptp.tx_hwtstamp_timeouts++;
		}

		/* Only read a timestamp from the PHY if its marked as ready
		 * by the tstamp_ready register. This avoids unnecessary
		 * reading of timestamps which are not yet valid. This is
		 * important as we must read all timestamps which are valid
		 * and only timestamps which are valid during each interrupt.
		 * If we do not, the hardware logic for generating a new
		 * interrupt can get stuck on some devices.
		 */
		if (tx->has_ready_bitmap &&
		    !(tstamp_ready & BIT_ULL(phy_idx))) {
			if (drop_ts)
				goto skip_ts_read;

			continue;
		}

		ice_trace(tx_tstamp_fw_req, ice_ptp_tx_netdev(tx),
		    skb, idx, claim);

		/* Reading an E830 timestamp clears it, and E830 processes its
		 * timestamps while the clock owner may flush its tracker on
		 * rebuild. Read it under the lock, with the claim number
		 * checked again, so that the timestamp of a request claiming
		 * the slot meanwhile is not consumed. The E830 timestamp block
		 * is accessed with plain register reads.
		 */
		if (hw->mac_type == ICE_MAC_E830) {
			spin_lock_irqsave(&tx->lock, flags);
			if (!ice_ptp_tx_slot_unchanged(tx, idx, claim)) {
				spin_unlock_irqrestore(&tx->lock, flags);
				continue;
			}
			err = ice_read_phy_tstamp(hw, tx->block, phy_idx,
						  &raw_tstamp);
			spin_unlock_irqrestore(&tx->lock, flags);
		} else {
			err = ice_read_phy_tstamp(hw, tx->block, phy_idx,
						  &raw_tstamp);
		}
		if (err && !drop_ts)
			continue;

		/* A retained slot may still hold the timestamp of a dropped
		 * packet, which a later request on this index would take for
		 * its own. Keep it until it is read, and retry on the next
		 * pass, as a failed read is retried for any other slot, up to
		 * ICE_PTP_TX_DRAIN_TRIES times.
		 */
		if (err && retained) {
			spin_lock_irqsave(&tx->lock, flags);
			quarantined = ice_ptp_tx_slot_unchanged(tx, idx, claim) &&
				      ++tx->tstamps[idx].drain_tries ==
				      ICE_PTP_TX_DRAIN_TRIES;
			spin_unlock_irqrestore(&tx->lock, flags);
			if (!quarantined)
				continue;

			/* Its ready bit would otherwise keep re-arming the Tx
			 * timestamp interrupt. Once the PHY slot is cleared,
			 * nothing is left to drain.
			 */
			if (!tx->has_ready_bitmap ||
			    ice_clear_phy_tstamp(hw, tx->block, phy_idx)) {
				dev_warn(ice_pf_to_dev(pf),
					 "Could not drain Tx timestamp index %u, keeping it reserved\n",
					 idx);
				ice_trace(tx_tstamp_ready_fault,
					  ice_ptp_tx_netdev(tx), tx, idx,
					  err, true);
				continue;
			}

			spin_lock_irqsave(&tx->lock, flags);
			if (ice_ptp_tx_slot_unchanged(tx, idx, claim)) {
				clear_bit(idx, tx->in_use);
				clear_bit(idx, tx->stale);
			}
			spin_unlock_irqrestore(&tx->lock, flags);
			continue;
		}

		/* For PHYs which don't implement a proper timestamp ready
		 * bitmap, verify that the timestamp value is different
		 * from the last cached timestamp. If it is not, skip this for
		 * now assuming it hasn't yet been captured by hardware. The
		 * tracker may be released meanwhile, so check the cache under
		 * the lock, with the claim number checked again.
		 */
		if (!drop_ts && !tx->has_ready_bitmap) {
			bool unchanged;

			spin_lock_irqsave(&tx->lock, flags);
			unchanged = ice_ptp_tx_slot_unchanged(tx, idx, claim) &&
				    raw_tstamp == tx->tstamps[idx].cached_tstamp;
			spin_unlock_irqrestore(&tx->lock, flags);
			if (unchanged)
				continue;
		}

		/* Discard any timestamp value without the valid bit set */
		if (!(raw_tstamp & ICE_PTP_TS_VALID))
			drop_ts = true;

skip_ts_read:
		spin_lock_irqsave(&tx->lock, flags);
		if (!ice_ptp_tx_slot_unchanged(tx, idx, claim)) {
			spin_unlock_irqrestore(&tx->lock, flags);
			continue;
		}
		if (!tx->has_ready_bitmap && raw_tstamp)
			tx->tstamps[idx].cached_tstamp = raw_tstamp;
		submit_ns = tx->tstamps[idx].submit_ns;
		restarts = ptp_port->tx_tstamp_restarts;
		clear_bit(idx, tx->in_use);
		skb = tx->tstamps[idx].skb;
		tx->tstamps[idx].skb = NULL;
		if (test_and_clear_bit(idx, tx->stale))
			drop_ts = true;
		spin_unlock_irqrestore(&tx->lock, flags);

		/* It is unlikely but possible that the SKB will have been
		 * flushed at this point due to link change or teardown.
		 */
		if (!skb)
			continue;

		ice_trace(tx_tstamp_fw_done, ice_ptp_tx_netdev(tx),
		      skb, idx, claim);

		if (drop_ts) {
			dev_kfree_skb_any(skb);
			continue;
		}

		/* Extend the timestamp using cached PHC time */
		tstamp = ice_ptp_extend_40b_ts(pf, raw_tstamp);
		if (ice_ptp_tx_tstamp_late(pf, tstamp, submit_ns, pass_ns)) {
			if (trace_ice_ptp_tx_tstamp_late_enabled()) {
				bool has_ctrl;

				rcu_read_lock();
				has_ctrl = ice_get_ctrl_pf(pf) != NULL;
				rcu_read_unlock();
				ice_trace(ptp_tx_tstamp_late, pf,
					  ptp_port->port_num, raw_tstamp,
					  tstamp, pass_ns - submit_ns,
					  has_ctrl);
			}
			ice_ptp_tx_tstamp_recover(ptp_port, restarts);
			dev_err_ratelimited(ice_pf_to_dev(pf),
					    "PTP rejected late Tx timestamp on port %u: raw=0x%010llx extended=%llu\n",
					    ptp_port->port_num, raw_tstamp,
					    tstamp);
			pf->ptp.tx_hwtstamp_discarded++;
			tstamp = 0;
		}
		if (tstamp) {
			shhwtstamps.hwtstamp = ns_to_ktime(tstamp);
			ice_trace(tx_tstamp_complete, ice_ptp_tx_netdev(tx), skb, idx,
			    claim);

			/* Count the number of Tx timestamps that succeeded */
			tstamp_good++;
		}

		ice_trace(tx_tstamp_pkt_cleaned, ice_ptp_tx_netdev(tx), skb,
			  idx, claim);
		skb_tstamp_tx(skb, &shhwtstamps);
		dev_kfree_skb_any(skb);
	}

	pf->ptp.tx_hwtstamp_good += tstamp_good;
}

/**
 * ice_ptp_process_tx_tstamp - Process Tx timestamps, as a counted walk
 * @tx: the PTP Tx timestamp tracker
 * @pass_ns: the shared timestamp of this processing pass
 *
 * Reject a tracker released under the tracker lock, and count the walk,
 * so that ice_ptp_release_tx_tracker() on the PF owning the tracker does
 * not detach the buffers from under the clock owner, see
 * ice_ptp_tx_tstamp_owner().
 */
static void ice_ptp_process_tx_tstamp(struct ice_ptp_tx *tx, u64 pass_ns)
{
	unsigned long flags;

	spin_lock_irqsave(&tx->lock, flags);
	if (!tx->init) {
		spin_unlock_irqrestore(&tx->lock, flags);
		return;
	}
	atomic_inc(&tx->owner_walks);
	spin_unlock_irqrestore(&tx->lock, flags);

	__ice_ptp_process_tx_tstamp(tx, pass_ns);

	if (atomic_dec_and_test(&tx->owner_walks))
		wake_up_var(&tx->owner_walks);
}

static void ice_ptp_release_port_srcu(struct kref *ref)
{
	/* wake_up_var() requires full ordering but kref_put only provides
	 * release ordering.
	 */
	smp_mb__after_atomic();
	wake_up_var(ref);
}

static void ice_ptp_tx_tstamp_owner(struct ice_pf *pf, u64 pass_ns)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp_port *port;
	int srcu_idx;

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		struct ice_ptp_tx *tx = &port->tx;

		if (!tx->init)
			continue;

		if (!kref_get_unless_zero(&port->ref))
			continue;

		/* Do not read the timestamp memory of the port while its PHY
		 * timestamping block is restarted. The restart sweeps the
		 * timestamp memory with the PHY soft reset, and a read
		 * meanwhile could desync the counter of outstanding Tx
		 * timestamps of the PHY and stop the Tx timestamp interrupts.
		 * Skip the port rather than wait for the restart, which would
		 * delay the other ports. Its requests in flight are stale and
		 * new ones are disabled until the restart completes, which then
		 * triggers the Tx timestamp interrupt again, see
		 * ice_ptp_kick_tx_tstamp_owner().
		 */
		if (mutex_trylock(&port->phy_ts_lock)) {
			ice_ptp_process_tx_tstamp(tx, pass_ns);
			mutex_unlock(&port->phy_ts_lock);
		}

		kref_put(&port->ref, ice_ptp_release_port_srcu);
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);
}

/**
 * ice_ptp_alloc_tx_tracker - Initialize tracking for Tx timestamps
 * @tx: Tx tracking structure to initialize
 *
 * Assumes that the length has already been initialized. Do not call directly,
 * use the ice_ptp_init_tx_* instead.
 *
 * The tracker lock is initialized in ice_probe(). Hold it
 * while publishing the tracker, since ice_ptp_request_ts() may already be
 * checking tx->init under the same lock.
 */
static int
ice_ptp_alloc_tx_tracker(struct ice_ptp_tx *tx)
{
	unsigned long *in_use, *stale;
	struct ice_tx_tstamp *tstamps;
	unsigned long flags;

	tstamps = kzalloc_objs(*tstamps, tx->len);
	in_use = bitmap_zalloc(tx->len, GFP_KERNEL);
	stale = bitmap_zalloc(tx->len, GFP_KERNEL);

	if (!tstamps || !in_use || !stale) {
		kfree(tstamps);
		bitmap_free(in_use);
		bitmap_free(stale);

		return -ENOMEM;
	}

	spin_lock_irqsave(&tx->lock, flags);
	tx->in_use = in_use;
	tx->stale = stale;
	tx->init = 1;
	tx->last_ll_ts_idx_read = -1;
	tx->ll_ts_misses = 0;
	tx->ll_ts_rearm = false;
	tx->tstamps = tstamps;
	spin_unlock_irqrestore(&tx->lock, flags);

	return 0;
}

/**
 * ice_ptp_flush_tx_tracker - Flush any remaining timestamps from the tracker
 * @pf: Board private structure
 * @tx: the tracker to flush
 *
 * Drop all outstanding Tx timestamp requests and free their SKBs. Called when
 * a Tx tracker is being removed, by the clock owner for all the trackers on
 * the clock after a CORER, GLOBR or EMPR rebuild, see
 * ice_ptp_flush_port_tx_tracker(), and through
 * ice_ptp_flush_serviced_tx_trackers() when the outstanding timestamps cannot
 * be completed, with tx->init still set. The tracker remains usable
 * afterwards unless the caller has cleared tx->init.
 *
 * A slot whose PHY timestamp memory may hold a timestamp, and could not be
 * cleared, is kept in use, retained, as by ice_ptp_drop_tx_tracker_skbs():
 * a later request on its index could otherwise take that timestamp for its
 * own. So is every pending slot if the ready bitmap cannot be read. On
 * trackers without a Tx timestamp ready bitmap, cache the value a cleared
 * slot reads back as, as the cached value tells whether a new timestamp was
 * captured.
 */
static void
ice_ptp_flush_tx_tracker(struct ice_pf *pf, struct ice_ptp_tx *tx)
{
	DECLARE_BITMAP(pending, INDEX_PER_PORT_MAX);
	struct ice_hw *hw = &pf->hw;
	unsigned long flags;
	u64 tstamp_ready;
	u32 claim;
	int err;
	u8 idx;

	err = ice_get_phy_tx_tstamp_ready(hw, tx->block, &tstamp_ready);
	if (err) {
		dev_dbg(ice_pf_to_dev(pf), "Failed to get the Tx tstamp ready bitmap for block %u, err %d\n",
			tx->block, err);
		ice_trace(tx_tstamp_ready_fault, ice_ptp_tx_netdev(tx), tx,
			  -1, err, false);

		/* Without the bitmap, any pending slot may hold a timestamp,
		 * and clearing one which is not ready is not safe on every
		 * device. Keep them all, as uncleared.
		 */
	}

	/* Under tx->lock, so requests that saw the old state are included.
	 * The buffers are not there before the tracker is allocated, and are
	 * detached under the same lock when it is released.
	 */
	spin_lock_irqsave(&tx->lock, flags);
	if (!tx->in_use) {
		spin_unlock_irqrestore(&tx->lock, flags);
		return;
	}
	bitmap_copy(pending, tx->in_use, tx->len);
	spin_unlock_irqrestore(&tx->lock, flags);

	for_each_set_bit(idx, pending, tx->len) {
		u8 phy_idx = idx + tx->offset;
		bool uncleared = false;
		struct sk_buff *skb;

		/* In case this timestamp is ready, we need to clear it. The
		 * clear is skipped during a device reset, and fails on E810
		 * when an abandoned low latency command keeps the interface
		 * busy.
		 */
		if (err)
			uncleared = true;
		else if (tstamp_ready & BIT_ULL(phy_idx))
			uncleared = hw->reset_ongoing ||
				    ice_clear_phy_tstamp(hw, tx->block, phy_idx);

		spin_lock_irqsave(&tx->lock, flags);
		if (!tx->in_use || !test_bit(idx, tx->in_use)) {
			/* Completed or released since the snapshot */
			spin_unlock_irqrestore(&tx->lock, flags);
			continue;
		}
		skb = tx->tstamps[idx].skb;
		claim = tx->tstamps[idx].claim;
		tx->tstamps[idx].skb = NULL;

		/* Count the number of Tx timestamps flushed. Under tx->lock, as
		 * the same tracker can be flushed concurrently. A retained slot
		 * was already counted by ice_ptp_drop_tx_tracker_skbs().
		 */
		if (!tx->tstamps[idx].retained)
			pf->ptp.tx_hwtstamp_flushed++;

		if (uncleared) {
			tx->tstamps[idx].retained = true;
			tx->tstamps[idx].drain_tries = 0;
			set_bit(idx, tx->stale);
		} else {
			/* Cache the value the active read path returns for a
			 * cleared slot: the E810 low latency read which does
			 * not wait for a completion interrupt forces the
			 * valid bit, so it reads back as ICE_PTP_TS_VALID,
			 * not as zero. The interrupt driven completion reads
			 * the register raw, so the cleared slot reads back
			 * as zero when both capabilities are reported.
			 */
			if (!tx->has_ready_bitmap)
				tx->tstamps[idx].cached_tstamp =
					hw->dev_caps.ts_dev_info.ts_ll_read &&
					!hw->dev_caps.ts_dev_info.ts_ll_int_read ?
					ICE_PTP_TS_VALID : 0;
			clear_bit(idx, tx->in_use);
			clear_bit(idx, tx->stale);
		}
		spin_unlock_irqrestore(&tx->lock, flags);

		/* Free the SKB after we've cleared the bit */
		ice_trace(tx_tstamp_flushed, ice_ptp_tx_netdev(tx), skb, idx,
			  claim);
		dev_kfree_skb_any(skb);
	}
}

/**
 * ice_ptp_mark_tx_tracker_stale - Mark unfinished timestamps as stale
 * @tx: the tracker to mark
 *
 * Mark currently outstanding Tx timestamps as stale. This prevents sending
 * their timestamp value to the stack. This is required to prevent extending
 * the 40bit hardware timestamp incorrectly.
 */
static void
ice_ptp_mark_tx_tracker_stale(struct ice_ptp_tx *tx)
{
	unsigned long flags;

	spin_lock_irqsave(&tx->lock, flags);
	if (tx->init) {
		u8 idx;

		for_each_set_bit(idx, tx->in_use, tx->len) {
			ice_trace(tx_tstamp_stale, ice_ptp_tx_netdev(tx),
				  tx->tstamps[idx].skb, idx,
				  tx->tstamps[idx].claim);
			set_bit(idx, tx->stale);
		}
	}
	spin_unlock_irqrestore(&tx->lock, flags);
}

/**
 * ice_ptp_mark_all_tx_tracker_stale - Mark the Tx timestamps of all ports stale
 * @pf: Board private structure of the clock owner
 *
 * Called by the clock owner when the time of the clock is adjusted. The Tx
 * timestamps of each port are extended against the PHC time cached by the PF
 * owning the port, whichever PF processes them, and a timestamp captured
 * before the adjustment cannot be extended correctly after it. Mark the
 * outstanding Tx timestamps of every port on the clock stale, and have the
 * other PFs refresh their cached PHC time right away rather than on the next
 * run of their periodic work. The reference held on a port keeps the kworker
 * of its PF alive, as ice_ptp_release() waits for it before destroying the
 * kworker.
 */
static void ice_ptp_mark_all_tx_tracker_stale(struct ice_pf *pf)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp_port *port;
	int srcu_idx;

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		struct ice_pf *peer;

		if (!kref_get_unless_zero(&port->ref))
			continue;

		ice_ptp_mark_tx_tracker_stale(&port->tx);

		peer = ptp_port_to_pf(port);
		if (peer != pf && READ_ONCE(peer->ptp.state) == ICE_PTP_READY)
			kthread_mod_delayed_work(peer->ptp.kworker,
						 &peer->ptp.work, 0);

		kref_put(&port->ref, ice_ptp_release_port_srcu);
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);
}

/**
 * ice_ptp_flush_port_tx_tracker - Flush the Tx tracker of a port on the clock
 * @port: the port, which may belong to another PF
 *
 * On E810, the flush reads the timestamps through the low latency interface
 * of the PF owning the port. Its request in flight, if any, was lost in the
 * reset, and its own ice_ptp_rebuild(), which runs independently of the
 * clock owner's, may not have abandoned it yet. That PF may also be READY
 * still, so keep it from issuing a new request, which the flush would have
 * to wait for, from before the abort until the flush is done.
 */
static void ice_ptp_flush_port_tx_tracker(struct ice_ptp_port *port)
{
	struct ice_pf *pf = ptp_port_to_pf(port);
	struct ice_ptp_tx *tx = &port->tx;

	/* A count rather than a flag, so that overlapping flushes of the same
	 * tracker do not end each other's inhibition.
	 */
	scoped_guard(spinlock_irqsave, &tx->lock)
		tx->ll_ts_inhibit++;

	ice_ptp_abort_ll_ts_req(pf);

	/* The flush reads the timestamp memory of the port, which its PF may
	 * be sweeping with a PHY timer start, see ice_ptp_tx_tstamp_owner().
	 */
	scoped_guard(mutex, &port->phy_ts_lock)
		ice_ptp_flush_tx_tracker(pf, tx);

	scoped_guard(spinlock_irqsave, &tx->lock)
		tx->ll_ts_inhibit--;
}

/**
 * ice_ptp_drop_tx_tracker_skbs - Drop the SKBs of outstanding Tx timestamps
 * @pf: Board private structure
 * @tx: the tracker
 *
 * Free the SKBs of all outstanding Tx timestamp requests, but keep their
 * slots in use and mark them stale, without accessing the hardware. Used
 * when the hardware may not be usable, so the PHY timestamp slots can be
 * neither read nor cleared. Releasing an index whose slot may still hold an
 * unread timestamp would let a later request on that index complete with
 * it. If PTP becomes READY again, the stale slots are read and discarded
 * before their index is reused. Only on devices with a Tx timestamp ready
 * bitmap may they be dropped unread once they expire, when the bitmap shows
 * that nothing was captured. A slot whose read fails is kept and read again
 * later, and quarantined after a few attempts, see
 * ice_ptp_tx_slot_quarantined().
 */
static void ice_ptp_drop_tx_tracker_skbs(struct ice_pf *pf,
					 struct ice_ptp_tx *tx)
{
	unsigned long flags;
	u8 idx;

	spin_lock_irqsave(&tx->lock, flags);
	if (!tx->in_use) {
		spin_unlock_irqrestore(&tx->lock, flags);
		return;
	}

	for_each_set_bit(idx, tx->in_use, tx->len) {
		struct sk_buff *skb = tx->tstamps[idx].skb;

		if (!skb)
			continue;

		tx->tstamps[idx].skb = NULL;
		tx->tstamps[idx].retained = true;
		tx->tstamps[idx].drain_tries = 0;
		set_bit(idx, tx->stale);
		pf->ptp.tx_hwtstamp_flushed++;
		ice_trace(tx_tstamp_flushed, ice_ptp_tx_netdev(tx), skb, idx,
			  tx->tstamps[idx].claim);
		dev_kfree_skb_any(skb);
	}
	spin_unlock_irqrestore(&tx->lock, flags);
}

/**
 * ice_ptp_flush_all_tx_tracker - Flush all timestamp trackers on this clock
 * @pf: Board private structure
 * @keep_slots: only drop the SKBs, see ice_ptp_drop_tx_tracker_skbs()
 *
 * Called by the clock owner to flush all the Tx timestamp trackers associated
 * with the clock.
 */
static void
ice_ptp_flush_all_tx_tracker(struct ice_pf *pf, bool keep_slots)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp_port *port;
	int srcu_idx;

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		if (!kref_get_unless_zero(&port->ref))
			continue;
		if (keep_slots)
			ice_ptp_drop_tx_tracker_skbs(ptp_port_to_pf(port),
						     &port->tx);
		else
			ice_ptp_flush_port_tx_tracker(port);
		kref_put(&port->ref, ice_ptp_release_port_srcu);
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);
}

/**
 * ice_ptp_flush_serviced_tx_trackers - Flush the Tx trackers this PF services
 * @pf: Board private structure
 * @keep_slots: only drop the SKBs, see ice_ptp_drop_tx_tracker_skbs()
 *
 * Flush every tracker on the clock in ICE_PTP_TX_INTERRUPT_ALL mode, the PF's
 * own tracker in ICE_PTP_TX_INTERRUPT_SELF mode, and nothing in
 * ICE_PTP_TX_INTERRUPT_NONE mode, where the clock owner services the tracker.
 *
 * Context: PTP must not be READY, see ice_ptp_abort_ll_ts_req().
 */
static void ice_ptp_flush_serviced_tx_trackers(struct ice_pf *pf,
					       bool keep_slots)
{
	struct ice_ptp *ptp = &pf->ptp;

	/* The flush reads timestamps through the low latency interface, and
	 * the other users of the interface must not wait for a request which
	 * the hardware may never complete.
	 */
	ice_ptp_abort_ll_ts_req(pf);

	if (ptp->tx_interrupt_mode == ICE_PTP_TX_INTERRUPT_ALL)
		ice_ptp_flush_all_tx_tracker(pf, keep_slots);
	else if (ptp->tx_interrupt_mode != ICE_PTP_TX_INTERRUPT_SELF)
		return;
	else if (keep_slots)
		ice_ptp_drop_tx_tracker_skbs(pf, &ptp->port.tx);
	else
		ice_ptp_flush_tx_tracker(pf, &ptp->port.tx);
}

/**
 * ice_ptp_mark_late_tx_tracker_stale - Mark late timestamp requests stale
 * @tx: the tracker to mark
 * @now: the current monotonic time
 *
 * Mark the outstanding Tx timestamps whose frames were submitted for DMA more
 * than ICE_PTP_TX_TSTAMP_LATE_NS before @now stale.
 */
static void ice_ptp_mark_late_tx_tracker_stale(struct ice_ptp_tx *tx, u64 now)
{
	unsigned long flags;
	u8 idx;

	spin_lock_irqsave(&tx->lock, flags);
	if (tx->init) {
		for_each_set_bit(idx, tx->in_use, tx->len) {
			u64 submit_ns = tx->tstamps[idx].submit_ns;

			if (submit_ns && (s64)(now - submit_ns) >
			    ICE_PTP_TX_TSTAMP_LATE_NS) {
				ice_trace(tx_tstamp_stale,
					  ice_ptp_tx_netdev(tx),
					  tx->tstamps[idx].skb, idx,
					  tx->tstamps[idx].claim);
				set_bit(idx, tx->stale);
			}
		}
	}
	spin_unlock_irqrestore(&tx->lock, flags);
}

/**
 * ice_ptp_mark_all_late_tx_tracker_stale - Mark late requests of all ports
 * @pf: Board private structure
 * @now: the start time of the processing pass which follows, see
 *       ice_ptp_tx_tstamp_late()
 *
 * Called by the clock owner when it resumes processing the Tx timestamps of
 * all the trackers associated with the clock after a rebuild. Mark the
 * requests which have waited too long for it stale, so that they are not
 * taken for an out of sync PHY timestamp block. Requests made after the
 * processing resumed are not affected. Use the start time of the pass, so
 * that a request not marked stale here is not taken for a late one by it.
 */
static void
ice_ptp_mark_all_late_tx_tracker_stale(struct ice_pf *pf, u64 now)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp_port *port;
	int srcu_idx;

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		if (!kref_get_unless_zero(&port->ref))
			continue;
		ice_ptp_mark_late_tx_tracker_stale(&port->tx, now);
		kref_put(&port->ref, ice_ptp_release_port_srcu);
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);
}

/**
 * ice_ptp_release_tx_tracker - Release allocated memory for Tx tracker
 * @pf: Board private structure
 * @tx: Tx tracking structure to release
 *
 * Claim teardown under the tracker lock so only one caller flushes and frees
 * the buffers. The PF lifecycle must serialize allocation against release.
 */
static void
ice_ptp_release_tx_tracker(struct ice_pf *pf, struct ice_ptp_tx *tx)
{
	unsigned long *in_use, *stale;
	struct ice_tx_tstamp *tstamps;
	unsigned long flags;

	spin_lock_irqsave(&tx->lock, flags);
	if (!tx->init) {
		spin_unlock_irqrestore(&tx->lock, flags);
		return;
	}
	tx->init = 0;
	spin_unlock_irqrestore(&tx->lock, flags);

	/* The clock owner may be processing this tracker from its own Tx
	 * timestamp work or interrupt, see ice_ptp_tx_tstamp_owner(). Wait
	 * for a walk in flight before detaching the buffers from under it.
	 */
	wait_var_event(&tx->owner_walks,
		       atomic_read(&tx->owner_walks) == 0);

	/* wait for potentially outstanding interrupt to complete */
	synchronize_irq(pf->oicr_irq.virq);

	/* The flush reads timestamps through the low latency interface, and
	 * the completion of a request in flight no longer clears the flag.
	 * This also synchronizes the LL_TS interrupt.
	 */
	ice_ptp_abort_ll_ts_req(pf);

	ice_ptp_flush_tx_tracker(pf, tx);

	/* Detach under the lock, as a failed rebuild may be flushing the
	 * tracker concurrently.
	 */
	spin_lock_irqsave(&tx->lock, flags);
	tstamps = tx->tstamps;
	in_use = tx->in_use;
	stale = tx->stale;
	tx->tstamps = NULL;
	tx->in_use = NULL;
	tx->stale = NULL;
	tx->len = 0;
	spin_unlock_irqrestore(&tx->lock, flags);

	kfree(tstamps);
	bitmap_free(in_use);
	bitmap_free(stale);
}

/**
 * ice_ptp_clear_tx_tracker_tstamps - Clear the timestamps of a new tracker
 * @pf: Board private structure
 * @tx: the Tx tracker, just allocated
 *
 * Without a Tx timestamp ready bitmap, a timestamp is told new by differing
 * from the value cached for its slot, which a new tracker sets to 0. A
 * timestamp left in the PHY by a dropped request, for instance over a reset,
 * would then be taken for a new one. Clear every slot, and cache the value a
 * cleared slot reads back as: the E810 low latency read which does not wait
 * for a completion interrupt forces the valid bit.
 *
 * A slot which could not be cleared is kept in use and retained, to be
 * drained before a new request could mistake its leftover for its own.
 *
 * Context: PTP is not READY, so no request is made on the tracker.
 */
static void ice_ptp_clear_tx_tracker_tstamps(struct ice_pf *pf,
					     struct ice_ptp_tx *tx)
{
	struct ice_ts_dev_info *ts_info = &pf->hw.dev_caps.ts_dev_info;
	u64 cleared;
	u8 idx;

	cleared = ts_info->ts_ll_read && !ts_info->ts_ll_int_read ?
		  ICE_PTP_TS_VALID : 0;

	for (idx = 0; idx < tx->len; idx++) {
		if (!ice_clear_phy_tstamp(&pf->hw, tx->block,
					  tx->offset + idx)) {
			guard(spinlock_irqsave)(&tx->lock);
			tx->tstamps[idx].cached_tstamp = cleared;
			continue;
		}

		/* The PHY slot may still hold a timestamp which would
		 * look new for a request on the fresh tracker. Keep the
		 * slot in use and retained, so that the first pass once
		 * PTP is READY reads and drops it, and quarantine takes
		 * over if it cannot be drained. Claim the slot with the
		 * newest claim number: the zero claim of a fresh tracker
		 * compares newer than the last claim once the counter
		 * passes 2^31, and the slot would never be drained then.
		 */
		guard(spinlock_irqsave)(&tx->lock);
		tx->tstamps[idx].claim = ++tx->last_claim;
		set_bit(idx, tx->in_use);
		tx->tstamps[idx].retained = true;
		tx->tstamps[idx].drain_tries = 0;
	}
}

/**
 * ice_ptp_init_tx_e82x - Initialize tracking for Tx timestamps
 * @pf: Board private structure
 * @tx: the Tx tracking structure to initialize
 * @port: the port this structure tracks
 *
 * Initialize the Tx timestamp tracker for this port. For generic MAC devices,
 * the timestamp block is shared for all ports in the same quad. To avoid
 * ports using the same timestamp index, logically break the block of
 * registers into chunks based on the port number.
 *
 * Return: 0 on success, -ENOMEM when out of memory
 */
static int ice_ptp_init_tx_e82x(struct ice_pf *pf, struct ice_ptp_tx *tx,
				u8 port)
{
	/* The clock owner may update tx->disabled, which shares a byte with
	 * the flags, of a tracker reallocated on rebuild.
	 */
	scoped_guard(spinlock_irqsave, &tx->lock) {
		tx->block = ICE_GET_QUAD_NUM(port);
		tx->offset = (port % ICE_PORTS_PER_QUAD) * INDEX_PER_PORT_E82X;
		tx->len = INDEX_PER_PORT_E82X;
		tx->has_ready_bitmap = 1;
	}

	return ice_ptp_alloc_tx_tracker(tx);
}

/**
 * ice_ptp_init_tx - Initialize tracking for Tx timestamps
 * @pf: Board private structure
 * @tx: the Tx tracking structure to initialize
 * @port: the port this structure tracks
 *
 * Initialize the Tx timestamp tracker for this PF. For all PHYs except E82X,
 * each port has its own block of timestamps, independent of the other ports.
 *
 * Return: 0 on success, -ENOMEM when out of memory
 */
static int ice_ptp_init_tx(struct ice_pf *pf, struct ice_ptp_tx *tx, u8 port)
{
	int err;

	/* See ice_ptp_init_tx_e82x() */
	scoped_guard(spinlock_irqsave, &tx->lock) {
		tx->block = port;
		tx->offset = 0;
		tx->len = INDEX_PER_PORT;

		/* The E810 PHY does not provide a timestamp ready bitmap.
		 * Instead, verify new timestamps against cached copy of the
		 * last read timestamp.
		 */
		tx->has_ready_bitmap = pf->hw.mac_type != ICE_MAC_E810;

		/* The E830 timestamp memory is never reset, so a timestamp
		 * latched into a released slot is only cleared when the slot
		 * is reused.
		 */
		tx->round_robin = pf->hw.mac_type == ICE_MAC_E830;

		/* E825 and E830 check how long a Tx timestamp takes after
		 * the submission of its frame for DMA, see
		 * ice_ptp_tx_tstamp_late().
		 */
		tx->track_submit = pf->hw.mac_type == ICE_MAC_GENERIC_3K_E825 ||
				   pf->hw.mac_type == ICE_MAC_E830;
	}

	err = ice_ptp_alloc_tx_tracker(tx);
	if (err || tx->has_ready_bitmap)
		return err;

	ice_ptp_clear_tx_tracker_tstamps(pf, tx);

	return 0;
}

/**
 * ice_ptp_src_tmr_running - Check that the source timer is running
 * @pf: Board private structure
 *
 * Read the state through the control PF: the timesync space of a
 * secondary NAC does not hold GLTSYN_ENA of the source timer.
 *
 * Return: false once a device reset has started, or the source timer has
 * been stopped to prepare for one, see __ice_ptp_prepare_for_reset().
 */
static bool ice_ptp_src_tmr_running(struct ice_pf *pf)
{
	struct ice_pf *ctrl_pf;
	struct ice_hw *hw;
	u8 src_tmr;

	guard(rcu)();
	ctrl_pf = ice_get_ctrl_pf(pf);
	hw = ctrl_pf ? &ctrl_pf->hw : &pf->hw;
	src_tmr = ice_get_ptp_src_clock_index(hw);

	return !READ_ONCE(hw->reset_ongoing) &&
	       (rd32(hw, GLTSYN_ENA(src_tmr)) & GLTSYN_ENA_TSYN_ENA_M);
}

/**
 * ice_ptp_update_cached_phctime - Update the cached PHC time values
 * @pf: Board specific private structure
 *
 * This function updates the system time values which are cached in the PF
 * structure and the Rx rings.
 *
 * This function must be called periodically to ensure that the cached value
 * is never more than 2 seconds old.
 *
 * Note that the cached copy in the PF PTP structure is always updated, even
 * if we can't update the copy in the Rx rings.
 *
 * Return:
 * * 0 - OK, successfully updated
 * * -EAGAIN - PF was busy, need to reschedule the update
 * * -ENODEV - no control PF owns the source clock register space
 */
static int ice_ptp_update_cached_phctime(struct ice_pf *pf)
{
	struct ptp_system_timestamp sts = { .clockid = CLOCK_MONOTONIC };
	struct device *dev = ice_pf_to_dev(pf);
	unsigned long update_before;
	u64 systime, mono_ns;
	int err, i;

	update_before = pf->ptp.cached_phc_jiffies + msecs_to_jiffies(2000);
	if (pf->ptp.cached_phc_time &&
	    time_is_before_jiffies(update_before)) {
		unsigned long time_taken = jiffies - pf->ptp.cached_phc_jiffies;

		dev_warn(dev, "%u msecs passed between update to cached PHC time\n",
			 jiffies_to_msecs(time_taken));
		pf->ptp.late_cached_phc_updates++;
	}

	/* Read the current PHC time */
	err = ice_ptp_read_src_clk_reg(pf, &sts, &systime);
	if (err) {
		/* The source clock is gone, so the cache can no longer be
		 * refreshed. Publish zero instead of leaving the last good
		 * value behind: neither ice_ptp_get_rx_hwts() nor
		 * ice_ptp_extend_40b_ts() may extend against a value that no
		 * longer tracks the PHC, and both treat a zero cache as
		 * "no timestamp".
		 */
		systime = 0;
	} else {
		/* Record the sample the rebuild restores the PHC from. The
		 * periodic work and a PHC time change can both get here, so
		 * keep the sample taken last, which reflects the change. Skip
		 * it once a reset has started, or another PF has stopped the
		 * shared source timer to prepare for one, as the clock does
		 * not run any more.
		 */
		mono_ns = ktime_to_ns(sts.post_sts.systime);
		scoped_guard(spinlock, &pf->ptp.phc_sample_lock) {
			if (ice_ptp_src_tmr_running(pf) &&
			    mono_ns > pf->ptp.phc_sample_mono_ns) {
				pf->ptp.phc_sample_time = systime;
				pf->ptp.phc_sample_mono_ns = mono_ns;
			}
		}
	}

	/* Update the cached PHC time stored in the PF structure */
	WRITE_ONCE(pf->ptp.cached_phc_time, systime);
	WRITE_ONCE(pf->ptp.cached_phc_jiffies, jiffies);

	if (test_and_set_bit(ICE_CFG_BUSY, pf->state))
		return -EAGAIN;

	ice_for_each_vsi(pf, i) {
		struct ice_vsi *vsi = pf->vsi[i];
		int j;

		if (!vsi)
			continue;

		if (vsi->type != ICE_VSI_PF)
			continue;

		ice_for_each_rxq(vsi, j) {
			if (!vsi->rx_rings[j])
				continue;
			WRITE_ONCE(vsi->rx_rings[j]->cached_phctime, systime);
		}
	}
	clear_bit(ICE_CFG_BUSY, pf->state);

	return err;
}

/**
 * ice_ptp_reset_cached_phctime - Reset cached PHC time after an update
 * @pf: Board specific private structure
 *
 * This function must be called when the cached PHC time is no longer valid,
 * such as after a time adjustment. It marks any currently outstanding Tx
 * timestamps of all ports on the clock as stale, updates the cached PHC
 * time, and has the other PFs on the clock update theirs.
 */
static void ice_ptp_reset_cached_phctime(struct ice_pf *pf)
{
	struct device *dev = ice_pf_to_dev(pf);
	int err;

	/* Update the cached PHC time immediately if possible, otherwise
	 * schedule the work item to execute soon.
	 */
	err = ice_ptp_update_cached_phctime(pf);
	if (err) {
		/* The update could not be completed immediately: a
		 * reconfiguration holds the PF busy. The delayed work
		 * item retries it soon. Until then Rx timestamps are
		 * extended against the cached PHC time, which
		 * ice_ptp_update_cached_phctime() publishes as zero
		 * when it cannot read the source clock; they are
		 * dropped then.
		 */
		dev_warn(dev, "%s: unable to immediately update cached PHC time, err %d\n",
			 __func__, err);

		/* Queue the work item to update the Rx rings when possible */
		kthread_queue_delayed_work(pf->ptp.kworker, &pf->ptp.work,
					   msecs_to_jiffies(10));
	}

	/* Mark any outstanding timestamps as stale, since they might have
	 * been captured in hardware before the time update. This could lead
	 * to us extending them with the wrong cached value resulting in
	 * incorrect timestamp values.
	 */
	ice_ptp_mark_all_tx_tracker_stale(pf);
}

/**
 * ice_ptp_write_init - Set PHC time to provided value
 * @pf: Board private structure
 * @ts: timespec structure that holds the new time value
 *
 * Set the PHC time to the specified time provided in the timespec.
 */
static int ice_ptp_write_init(struct ice_pf *pf, struct timespec64 *ts)
{
	u64 ns = timespec64_to_ns(ts);
	struct ice_hw *hw = &pf->hw;

	return ice_ptp_init_time(hw, ns);
}

/**
 * ice_ptp_write_adj - Adjust PHC clock time atomically
 * @pf: Board private structure
 * @adj: Adjustment in nanoseconds
 *
 * Perform an atomic adjustment of the PHC time by the specified number of
 * nanoseconds.
 */
static int ice_ptp_write_adj(struct ice_pf *pf, s32 adj)
{
	struct ice_hw *hw = &pf->hw;

	return ice_ptp_adj_clock(hw, adj);
}

/**
 * ice_base_incval - Get base timer increment value
 * @pf: Board private structure
 *
 * Look up the base timer increment value for this device. The base increment
 * value is used to define the nominal clock tick rate. This increment value
 * is programmed during device initialization. It is also used as the basis
 * for calculating adjustments using scaled_ppm.
 */
static u64 ice_base_incval(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;
	u64 incval;

	incval = ice_get_base_incval(hw);

	dev_dbg(ice_pf_to_dev(pf), "PTP: using base increment value of 0x%016llx\n",
		incval);

	return incval;
}

/**
 * ice_ptp_check_tx_fifo - Check whether Tx FIFO is in an OK state
 * @port: PTP port for which Tx FIFO is checked
 */
static int ice_ptp_check_tx_fifo(struct ice_ptp_port *port)
{
	int offs = port->port_num % ICE_PORTS_PER_QUAD;
	int quad = ICE_GET_QUAD_NUM(port->port_num);
	struct ice_pf *pf;
	struct ice_hw *hw;
	u32 val, phy_sts;
	int err;

	pf = ptp_port_to_pf(port);
	hw = &pf->hw;

	if (port->tx_fifo_busy_cnt == FIFO_OK)
		return 0;

	/* need to read FIFO state */
	if (offs == 0 || offs == 1)
		err = ice_read_quad_reg_e82x(hw, quad, Q_REG_FIFO01_STATUS,
					     &val);
	else
		err = ice_read_quad_reg_e82x(hw, quad, Q_REG_FIFO23_STATUS,
					     &val);

	if (err) {
		dev_err(ice_pf_to_dev(pf), "PTP failed to check port %d Tx FIFO, err %d\n",
			port->port_num, err);
		return err;
	}

	if (offs & 0x1)
		phy_sts = FIELD_GET(Q_REG_FIFO13_M, val);
	else
		phy_sts = FIELD_GET(Q_REG_FIFO02_M, val);

	if (phy_sts & FIFO_EMPTY) {
		port->tx_fifo_busy_cnt = FIFO_OK;
		return 0;
	}

	port->tx_fifo_busy_cnt++;

	dev_dbg(ice_pf_to_dev(pf), "Try %d, port %d FIFO not empty\n",
		port->tx_fifo_busy_cnt, port->port_num);

	if (port->tx_fifo_busy_cnt == ICE_PTP_FIFO_NUM_CHECKS) {
		dev_dbg(ice_pf_to_dev(pf),
			"Port %d Tx FIFO still not empty; resetting quad %d\n",
			port->port_num, quad);
		ice_ptp_reset_ts_memory_quad_e82x(hw, quad);
		port->tx_fifo_busy_cnt = FIFO_OK;
		return 0;
	}

	return -EAGAIN;
}

/**
 * ice_ptp_wait_for_offsets - Check for valid Tx and Rx offsets
 * @work: Pointer to the kthread_work structure for this task
 *
 * Check whether hardware has completed measuring the Tx and Rx offset values
 * used to configure and enable vernier timestamp calibration.
 *
 * Once the offset in either direction is measured, configure the associated
 * registers with the calibrated offset values and enable timestamping. The Tx
 * and Rx directions are configured independently as soon as their associated
 * offsets are known.
 *
 * This function reschedules itself until both Tx and Rx calibration have
 * completed.
 */
static void ice_ptp_wait_for_offsets(struct kthread_work *work)
{
	struct ice_ptp_port *port;
	unsigned long flags;
	struct ice_pf *pf;
	struct ice_hw *hw;
	int tx_err;
	int rx_err;

	port = container_of(work, struct ice_ptp_port, ov_work.work);
	pf = ptp_port_to_pf(port);
	hw = &pf->hw;

	if (ice_is_reset_in_progress(pf->state)) {
		/* wait for device driver to complete reset */
		kthread_queue_delayed_work(pf->ptp.kworker,
					   &port->ov_work,
					   msecs_to_jiffies(100));
		return;
	}

	tx_err = ice_ptp_check_tx_fifo(port);
	if (!tx_err)
		tx_err = ice_phy_cfg_tx_offset_e82x(hw, port->port_num);
	if (!tx_err) {
		/* Tx offset has been configured, re-enable Tx timestamps */
		spin_lock_irqsave(&port->tx.lock, flags);
		if (port->tx.disabled) {
			port->tx.disabled = false;
			dev_dbg(ice_pf_to_dev(pf), "PTP Tx offset valid for port %u, Tx timestamps enabled\n",
				port->port_num);
		}
		spin_unlock_irqrestore(&port->tx.lock, flags);
	}

	rx_err = ice_phy_cfg_rx_offset_e82x(hw, port->port_num);
	if (tx_err || rx_err) {
		/* Tx and/or Rx offset not yet configured, try again later.
		 * This is expected during normal link-up: the vernier offset
		 * calibration cannot complete until at least one packet has
		 * been transmitted, so the first retries routinely land here.
		 */
		dev_dbg(ice_pf_to_dev(pf), "PTP offset not yet valid for port %u (tx_err=%d rx_err=%d)\n",
			port->port_num, tx_err, rx_err);
		kthread_queue_delayed_work(pf->ptp.kworker,
					   &port->ov_work,
					   msecs_to_jiffies(100));
		return;
	}
}

/**
 * ice_ptp_tx_in_use - Count the Tx timestamp requests in flight
 * @tx: the PTP Tx timestamp tracker
 *
 * Read the tracker under its lock, so that the value cannot belong to a
 * tracker which is being released while it is read, and report zero for
 * a tracker which is not initialized.
 */
static u32 ice_ptp_tx_in_use(struct ice_ptp_tx *tx)
{
	unsigned long flags;
	u32 count;

	spin_lock_irqsave(&tx->lock, flags);
	count = tx->init ? bitmap_weight(tx->in_use, tx->len) : 0;
	spin_unlock_irqrestore(&tx->lock, flags);

	return count;
}

/* Count the requests in flight only for an enabled tracepoint */
#define ICE_PTP_TRACE_TX_IN_USE(event, tx) \
	(trace_ice_##event##_enabled() ? ice_ptp_tx_in_use(tx) : 0)

/**
 * ice_ptp_port_phy_stop_locked - Stop timestamping for a PHY port
 * @ptp_port: PTP port to stop
 *
 * Context: must hold @ptp_port->ps_lock.
 */
static int
ice_ptp_port_phy_stop_locked(struct ice_ptp_port *ptp_port)
{
	struct ice_pf *pf = ptp_port_to_pf(ptp_port);
	u8 port = ptp_port->port_num;
	struct ice_hw *hw = &pf->hw;
	int err;

	ice_trace(ptp_phy_stop, hw, port, true,
		  ICE_PTP_TRACE_TX_IN_USE(ptp_phy_stop, &ptp_port->tx), 0);

	switch (hw->mac_type) {
	case ICE_MAC_E810:
		err = 0;
		break;
	case ICE_MAC_E830:
		/* E830 has no PHY timer to stop. Disable new Tx timestamp
		 * requests and mark the requests in flight stale, as on
		 * E825; the timestamps latched meanwhile are cleared when
		 * the port is restarted.
		 */
		scoped_guard(spinlock_irqsave, &ptp_port->tx.lock) {
			ptp_port->tx.disabled = true;
			WRITE_ONCE(ptp_port->tx_tstamp_recovery_pending,
				   false);
		}
		ptp_port->tx_tstamp_recovery_tries = 0;

		ice_ptp_mark_tx_tracker_stale(&ptp_port->tx);

		err = 0;
		break;
	case ICE_MAC_GENERIC:
		kthread_cancel_delayed_work_sync(&ptp_port->ov_work);

		err = ice_stop_phy_timer_e82x(hw, port, true);
		break;
	case ICE_MAC_GENERIC_3K_E825:
		/* Disable new Tx timestamp requests. The path which stopped the
		 * PHY restarts it, so cancel a pending recovery from late Tx
		 * timestamps, which would restart it on its own.
		 */
		scoped_guard(spinlock_irqsave, &ptp_port->tx.lock) {
			ptp_port->tx.disabled = true;
			WRITE_ONCE(ptp_port->tx_tstamp_recovery_pending, false);
		}
		ptp_port->tx_tstamp_recovery_tries = 0;

		/* Discard requests which may be bound to invalid timestamps.
		 * Keep them in use rather than flushing them, as their packets
		 * may still be latched into the same slots.
		 */
		ice_ptp_mark_tx_tracker_stale(&ptp_port->tx);

		err = ice_stop_phy_timer_eth56g(hw, port);
		break;
	default:
		err = -ENODEV;
	}
	if (err && err != -EBUSY)
		dev_err(ice_pf_to_dev(pf), "PTP failed to set PHY port %d down, err %d\n",
			port, err);

	ice_trace(ptp_phy_stop, hw, port, false,
		  ICE_PTP_TRACE_TX_IN_USE(ptp_phy_stop, &ptp_port->tx), err);

	return err;
}

/**
 * ice_ptp_port_phy_stop - Stop timestamping for a PHY port
 * @ptp_port: PTP port to stop
 */
static int
ice_ptp_port_phy_stop(struct ice_ptp_port *ptp_port)
{
	int err;

	mutex_lock(&ptp_port->ps_lock);
	err = ice_ptp_port_phy_stop_locked(ptp_port);
	mutex_unlock(&ptp_port->ps_lock);

	return err;
}

/**
 * ice_ptp_port_phy_stop_checked - Stop PHY timestamping unless PTP is gone
 * @ptp_port: PTP port to stop
 *
 * Callers which do not hold the PTP state lock check the PTP state without
 * it. Re-check it under ps_lock, as PTP may have been released meanwhile,
 * before touching the PHY.
 */
static int
ice_ptp_port_phy_stop_checked(struct ice_ptp_port *ptp_port)
{
	struct ice_pf *pf = ptp_port_to_pf(ptp_port);
	int err;

	mutex_lock(&ptp_port->ps_lock);
	if (READ_ONCE(pf->ptp.state) == ICE_PTP_UNINIT) {
		mutex_unlock(&ptp_port->ps_lock);
		return 0;
	}
	err = ice_ptp_port_phy_stop_locked(ptp_port);
	mutex_unlock(&ptp_port->ps_lock);

	return err;
}

/**
 * ice_ptp_kick_tx_tstamp_owner - Have the clock owner read Tx timestamps
 * @pf: Board private structure of the PF owning the port
 *
 * The clock owner skips a port while its E825 PHY timer is started, see
 * ice_ptp_tx_tstamp_owner(). A timestamp latched meanwhile, for instance the
 * one of a stale request whose frame goes out once the TSU is reprogrammed,
 * is then left unread, and the PHY does not raise the Tx timestamp interrupt
 * again until the timestamp memory is read. Trigger the Tx timestamp
 * interrupt of the clock owner, so that it does not wait for the periodic
 * work. The control PF pointer is protected by RCU, see
 * ice_ptp_cleanup_adapter().
 */
static void ice_ptp_kick_tx_tstamp_owner(struct ice_pf *pf)
{
	struct ice_pf *ctrl_pf;

	guard(rcu)();
	ctrl_pf = ice_get_ctrl_pf(pf);
	if (!ctrl_pf || READ_ONCE(ctrl_pf->ptp.state) != ICE_PTP_READY ||
	    ctrl_pf->ptp.tx_interrupt_mode != ICE_PTP_TX_INTERRUPT_ALL)
		return;

	wr32(&ctrl_pf->hw, PFINT_OICR, PFINT_OICR_TSYN_TX_M);
	ice_flush(&ctrl_pf->hw);
}

/**
 * ice_ptp_port_phy_restart - (Re)start and calibrate PHY timestamping
 * @ptp_port: PTP port for which the PHY start is set
 *
 * Start the PHY timestamping block, and initiate Vernier timestamping
 * calibration. If timestamping cannot be calibrated (such as if link is down)
 * then disable the timestamping block instead.
 */
static int
ice_ptp_port_phy_restart(struct ice_ptp_port *ptp_port)
{
	struct ice_pf *pf = ptp_port_to_pf(ptp_port);
	u8 port = ptp_port->port_num;
	struct ice_hw *hw = &pf->hw;
	int err;

	if (!ptp_port->link_up)
		return ice_ptp_port_phy_stop_checked(ptp_port);

	mutex_lock(&ptp_port->ps_lock);

	/* The callers that check the PTP state do it without ps_lock. PTP
	 * may have been released meanwhile, so bail out before touching
	 * anything then.
	 */
	if (READ_ONCE(pf->ptp.state) == ICE_PTP_UNINIT) {
		mutex_unlock(&ptp_port->ps_lock);
		return 0;
	}

	ice_trace(ptp_phy_restart, hw, port, true, ptp_port->link_up,
		  ICE_PTP_TRACE_TX_IN_USE(ptp_phy_restart, &ptp_port->tx), 0);

	switch (hw->mac_type) {
	case ICE_MAC_E810:
		err = 0;
		break;
	case ICE_MAC_E830: {
		u64 tstamp_ready;

		/* E830 has no PHY timer to restart, and its PHY timestamp
		 * memory is not swept by any PHY operation. Re-arm the Tx
		 * side instead: mark the requests in flight stale, clear
		 * the timestamps latched in the free slots and re-enable new
		 * requests. The timestamps of the stale requests are read,
		 * and dropped, as they are processed.
		 */
		ice_ptp_disable_tx_tracker(&ptp_port->tx);

		ice_ptp_mark_tx_tracker_stale(&ptp_port->tx);

		err = ice_get_phy_tx_tstamp_ready(hw, ptp_port->tx.block,
						  &tstamp_ready);
		if (err)
			break;

		ice_ptp_clear_untracked_tstamps(&ptp_port->tx, tstamp_ready);

		WRITE_ONCE(ptp_port->link_fault_ns, 0);

		ptp_port->tx_tstamp_recovery_tries = 0;
		scoped_guard(spinlock_irqsave, &ptp_port->tx.lock) {
			if (ptp_port->tx_tstamp_recovery_pending)
				ptp_port->tx_tstamp_recovered_ns =
					ktime_get_ns();
			WRITE_ONCE(ptp_port->tx_tstamp_recovery_pending,
				   false);
			ptp_port->tx_tstamp_restarts++;
			ptp_port->tx.disabled = false;
		}

		err = 0;
		break;
	}
	case ICE_MAC_GENERIC:
		/* Start the PHY timer in Vernier mode */
		kthread_cancel_delayed_work_sync(&ptp_port->ov_work);

		/* Disable Tx timestamps until PHY calibration completes */
		ice_ptp_disable_tx_tracker(&ptp_port->tx);
		ptp_port->tx_fifo_busy_cnt = 0;

		/* Start the PHY timer in Vernier mode */
		err = ice_start_phy_timer_e82x(hw, port);
		if (err)
			break;

		/* Do not clear disabled flag here. Tx timestamp requests
		 * remain disabled until ice_ptp_wait_for_offsets() has
		 * verified that the Tx offset calibration has completed.
		 */
		kthread_queue_delayed_work(pf->ptp.kworker, &ptp_port->ov_work,
					   0);
		break;
	case ICE_MAC_GENERIC_3K_E825:
		/* ice_ptp_port_phy_stop() may have already disabled
		 * timestamps, but some restarts occur without first stopping
		 * the timer, so we ensure that new requests are disabled
		 * here.
		 */
		ice_ptp_disable_tx_tracker(&ptp_port->tx);

		ice_ptp_mark_tx_tracker_stale(&ptp_port->tx);

		/* The soft reset sweeps the timestamp memory, which must not
		 * be read meanwhile, see ice_ptp_tx_tstamp_owner()
		 */
		scoped_guard(mutex, &ptp_port->phy_ts_lock)
			err = ice_start_phy_timer_eth56g(hw, port);

		/* The owner may have skipped the port meanwhile, whether or
		 * not the start succeeded.
		 */
		ice_ptp_kick_tx_tstamp_owner(pf);
		if (err)
			break;

		/* The restart completes a pending restart after a fault */
		WRITE_ONCE(ptp_port->link_fault_ns, 0);
		/* The restart reset the PHY timestamp memory, which completes
		 * any pending recovery from late Tx timestamps. Clear the flag
		 * together with re-enabling requests, so that a late timestamp
		 * detected meanwhile is not lost.
		 */
		ptp_port->tx_tstamp_recovery_tries = 0;
		scoped_guard(spinlock_irqsave, &ptp_port->tx.lock) {
			if (ptp_port->tx_tstamp_recovery_pending)
				ptp_port->tx_tstamp_recovered_ns =
					ktime_get_ns();
			WRITE_ONCE(ptp_port->tx_tstamp_recovery_pending, false);
			ptp_port->tx_tstamp_restarts++;
			ptp_port->tx.disabled = false;
		}

		break;
	default:
		dev_dbg(ice_pf_to_dev(pf), "PTP failed to restart PHY port %u with unknown MAC type %d\n",
			port, hw->mac_type);
		mutex_unlock(&ptp_port->ps_lock);
		return -ENODEV;
	}

	if (err)
		dev_err(ice_pf_to_dev(pf), "PTP failed to restart PHY port %u with err %pe; Timestamping not enabled; A link-toggle may recover.\n",
			port, ERR_PTR(err));

	ice_trace(ptp_phy_restart, hw, port, false, ptp_port->link_up,
		  ICE_PTP_TRACE_TX_IN_USE(ptp_phy_restart, &ptp_port->tx), err);
	mutex_unlock(&ptp_port->ps_lock);

	return err;
}

/**
 * ice_ptp_link_change - Reconfigure PTP after link status change
 * @pf: Board private structure
 * @linkup: Link is up or down
 */
void ice_ptp_link_change(struct ice_pf *pf, bool linkup)
{
	struct ice_ptp_port *ptp_port;
	struct ice_hw *hw = &pf->hw;

	ptp_port = &pf->ptp.port;

	/* Update cached link status for this port immediately */
	WRITE_ONCE(ptp_port->link_up, linkup);
	/* The link status event takes over from a restart after a fault */
	WRITE_ONCE(ptp_port->link_fault_ns, 0);

	/* Serialize the state check and the reconfiguration against
	 * ice_ptp_release(), which disables timestamping, cancels the
	 * work and unlinks the port meanwhile.
	 */
	guard(mutex)(&pf->ptp.state_lock);

	/* Skip HW writes unless PTP is READY and no reset is in progress */
	if (pf->ptp.state != ICE_PTP_READY ||
	    READ_ONCE(pf->hw.reset_ongoing))
		return;

	if (hw->mac_type == ICE_MAC_GENERIC_3K_E825 &&
	    test_bit(ICE_FLAG_DPLL, pf->flags)) {
		int pin, err;

		mutex_lock(&pf->dplls.lock);
		mutex_lock(&pf->adapter->cgu_synce_lock);
		for (pin = 0; pin < ICE_SYNCE_CLK_NUM; pin++) {
			enum ice_synce_clk clk_pin;
			bool active;
			u8 port_num;

			port_num = ptp_port->port_num;
			clk_pin = (enum ice_synce_clk)pin;
			err = ice_tspll_bypass_mux_active_e825c(hw,
								port_num,
								&active,
								clk_pin);
			if (err) {
				dev_err_once(ice_pf_to_dev(pf),
					     "Failed to read SyncE bypass mux for pin %d, err %d\n",
					     pin, err);
				break;
			}

			/* The divider is shared, set it only for our port */
			if (!active)
				continue;

			err = ice_tspll_cfg_synce_ethdiv_e825c(hw, clk_pin);
			if (err) {
				dev_err_once(ice_pf_to_dev(pf),
					     "Failed to configure SyncE ETH divider for pin %d, err %d\n",
					     pin, err);
				break;
			}
		}
		mutex_unlock(&pf->adapter->cgu_synce_lock);
		mutex_unlock(&pf->dplls.lock);

		if (linkup)
			ice_txclk_update_and_notify(pf);
	}

	switch (hw->mac_type) {
	case ICE_MAC_E810:
		/* Do not reconfigure E810 PHY */
		return;
	case ICE_MAC_E830:
		/* Re-arm the Tx side, which ice_ptp_init() or a parallel fault
		 * may have left disabled while the link was down. The E830
		 * PHY itself is not reconfigured.
		 */
		if (linkup)
			ice_ptp_port_phy_restart(ptp_port);
		return;
	case ICE_MAC_GENERIC:
		ice_ptp_port_phy_restart(ptp_port);
		return;
	case ICE_MAC_GENERIC_3K_E825:
		if (linkup)
			ice_ptp_port_phy_restart(ptp_port);
		return;
	default:
		dev_warn(ice_pf_to_dev(pf), "%s: Unknown PHY type\n", __func__);
	}
}

/**
 * ice_ptp_link_fault - Stop E825/E830 PTP after a link engine failure
 * @pf: Board private structure
 * @lport: logical port reported by the firmware health event
 *
 * Stop the PHY timestamping block of the port, which marks outstanding Tx
 * timestamps stale, since they cannot be trusted anymore, and disables Tx
 * timestamping, and on E825 Rx timestamping, until the port is restarted.
 *
 * The fault reports that no link could be established, but may be reported
 * before the link-down event of the same link cycle, when the link state last
 * processed by ice_ptp_link_change() is still up. Do not restart the PHY
 * right away then, and leave the link state to ice_ptp_link_change(), so that
 * it still sees every link edge. The fault may also be reported after the
 * link-up event of the cycle, with no further link status event to come. If
 * the link is up, have the periodic work restart the PHY once no link status
 * event has followed for ICE_PTP_LINK_FAULT_RESTART_DELAY_NS.
 */
void ice_ptp_link_fault(struct ice_pf *pf, u32 lport)
{
	struct ice_ptp_port *ptp_port = &pf->ptp.port;
	struct ice_port_info *pi = pf->hw.port_info;

	if ((pf->hw.mac_type != ICE_MAC_GENERIC_3K_E825 &&
	     pf->hw.mac_type != ICE_MAC_E830) || !pi ||
	    lport != pi->lport)
		return;

	if (pf->ptp.state != ICE_PTP_READY || pf->hw.reset_ongoing)
		return;

	ice_trace(ptp_link_fault, pf, lport);
	ice_ptp_port_phy_stop_checked(ptp_port);
	if (READ_ONCE(ptp_port->link_up)) {
		WRITE_ONCE(ptp_port->link_fault_tries, 0);
		WRITE_ONCE(ptp_port->link_fault_ns, ktime_get_ns());
	}
}

/**
 * ice_ptp_cfg_phy_interrupt - Configure PHY interrupt settings
 * @pf: PF private structure
 * @ena: bool value to enable or disable interrupt
 * @threshold: Minimum number of packets at which intr is triggered
 *
 * Utility function to configure all the PHY interrupt settings, including
 * whether the PHY interrupt is enabled, and what threshold to use. Also
 * configures The E82X timestamp owner to react to interrupts from all PHYs.
 *
 * Return: 0 on success, -EOPNOTSUPP when PHY model incorrect, other error codes
 * when failed to configure PHY interrupt for E82X
 */
static int ice_ptp_cfg_phy_interrupt(struct ice_pf *pf, bool ena, u32 threshold)
{
	struct device *dev = ice_pf_to_dev(pf);
	struct ice_hw *hw = &pf->hw;

	ice_ptp_reset_ts_memory(hw);

	switch (hw->mac_type) {
	case ICE_MAC_E810:
	case ICE_MAC_E830:
		return 0;
	case ICE_MAC_GENERIC: {
		int quad;

		for (quad = 0; quad < ICE_GET_QUAD_NUM(hw->ptp.num_lports);
		     quad++) {
			int err;

			err = ice_phy_cfg_intr_e82x(hw, quad, ena, threshold);
			if (err) {
				dev_err(dev, "Failed to configure PHY interrupt for quad %d, err %d\n",
					quad, err);
				return err;
			}
		}

		return 0;
	}
	case ICE_MAC_GENERIC_3K_E825: {
		int port;

		for (port = 0; port < hw->ptp.num_lports; port++) {
			int err;

			err = ice_phy_cfg_intr_eth56g(hw, port, ena, threshold);
			if (err) {
				dev_err(dev, "Failed to configure PHY interrupt for port %d, err %d\n",
					port, err);
				return err;
			}
		}

		return 0;
	}
	case ICE_MAC_UNKNOWN:
	default:
		return -EOPNOTSUPP;
	}
}

/**
 * ice_ptp_restart_all_phy - Restart all PHYs to recalibrate timestamping
 * @pf: Board private structure
 */
static void ice_ptp_restart_all_phy(struct ice_pf *pf)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp_port *port;
	int srcu_idx;

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		if (!kref_get_unless_zero(&port->ref))
			continue;

		if (port->link_up)
			ice_ptp_port_phy_restart(port);

		kref_put(&port->ref, ice_ptp_release_port_srcu);
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);
}

/**
 * ice_ptp_adjfine - Adjust clock increment rate
 * @info: the driver's PTP info structure
 * @scaled_ppm: Parts per million with 16-bit fractional field
 *
 * Adjust the frequency of the clock by the indicated scaled ppm from the
 * base frequency.
 */
static int ice_ptp_adjfine(struct ptp_clock_info *info, long scaled_ppm)
{
	struct ice_pf *pf = ptp_info_to_pf(info);
	struct ice_hw *hw = &pf->hw;
	u64 incval;
	int err;

	incval = adjust_by_scaled_ppm(ice_base_incval(pf), scaled_ppm);
	err = ice_ptp_write_incval_locked(hw, incval);
	ice_trace(ptp_clk_adjfine, pf, scaled_ppm, incval, err);
	if (err) {
		dev_err(ice_pf_to_dev(pf), "PTP failed to set incval, err %d\n",
			err);
		return -EIO;
	}

	return 0;
}

/**
 * ice_ptp_extts_event - Process PTP external clock event
 * @pf: Board private structure
 */
void ice_ptp_extts_event(struct ice_pf *pf)
{
	struct ptp_clock_event event;
	struct ice_hw *hw = &pf->hw;
	u8 chan, tmr_idx;
	u32 hi, lo;

	/* Don't process timestamp events if PTP is not ready */
	if (pf->ptp.state != ICE_PTP_READY)
		return;

	tmr_idx = hw->func_caps.ts_func_info.tmr_index_owned;
	/* Event time is captured by one of the two matched registers
	 *      GLTSYN_EVNT_L: 32 LSB of sampled time event
	 *      GLTSYN_EVNT_H: 32 MSB of sampled time event
	 * Event is defined in GLTSYN_EVNT_0 register
	 */
	for (chan = 0; chan < GLTSYN_EVNT_H_IDX_MAX; chan++) {
		int pin_desc_idx;

		/* Check if channel is enabled */
		if (!(pf->ptp.ext_ts_irq & (1 << chan)))
			continue;

		lo = rd32(hw, GLTSYN_EVNT_L(chan, tmr_idx));
		hi = rd32(hw, GLTSYN_EVNT_H(chan, tmr_idx));
		event.timestamp = (u64)hi << 32 | lo;

		/* Add delay compensation */
		pin_desc_idx = ice_ptp_find_pin_idx(pf, PTP_PF_EXTTS, chan);
		if (pin_desc_idx >= 0) {
			const struct ice_ptp_pin_desc *desc;

			desc = &pf->ptp.ice_pin_desc[pin_desc_idx];
			event.timestamp -= desc->delay[0];
		}

		event.type = PTP_CLOCK_EXTTS;
		event.index = chan;
		pf->ptp.ext_ts_irq &= ~(1 << chan);
		ptp_clock_event(pf->ptp.clock, &event);
	}
}

/**
 * ice_ptp_cfg_extts - Configure EXTTS pin and channel
 * @pf: Board private structure
 * @rq: External timestamp request
 * @on: Enable/disable flag
 *
 * Configure an external timestamp event on the requested channel.
 *
 * Return: 0 on success, negative error code otherwise
 */
static int ice_ptp_cfg_extts(struct ice_pf *pf, struct ptp_extts_request *rq,
			     int on)
{
	u32 aux_reg, gpio_reg, irq_reg;
	struct ice_hw *hw = &pf->hw;
	unsigned int chan, gpio_pin;
	int pin_desc_idx;
	u8 tmr_idx;

	tmr_idx = hw->func_caps.ts_func_info.tmr_index_owned;
	chan = rq->index;

	pin_desc_idx = ice_ptp_find_pin_idx(pf, PTP_PF_EXTTS, chan);
	if (pin_desc_idx < 0)
		return -EIO;

	gpio_pin = pf->ptp.ice_pin_desc[pin_desc_idx].gpio[0];
	irq_reg = rd32(hw, PFINT_OICR_ENA);

	if (on) {
		/* Enable the interrupt */
		irq_reg |= PFINT_OICR_TSYN_EVNT_M;
		aux_reg = GLTSYN_AUX_IN_0_INT_ENA_M;

#define GLTSYN_AUX_IN_0_EVNTLVL_RISING_EDGE	BIT(0)
#define GLTSYN_AUX_IN_0_EVNTLVL_FALLING_EDGE	BIT(1)

		/* set event level to requested edge */
		if (rq->flags & PTP_FALLING_EDGE)
			aux_reg |= GLTSYN_AUX_IN_0_EVNTLVL_FALLING_EDGE;
		if (rq->flags & PTP_RISING_EDGE)
			aux_reg |= GLTSYN_AUX_IN_0_EVNTLVL_RISING_EDGE;

		/* Write GPIO CTL reg.
		 * 0x1 is input sampled by EVENT register(channel)
		 * + num_in_channels * tmr_idx
		 */
		gpio_reg = FIELD_PREP(GLGEN_GPIO_CTL_PIN_FUNC_M,
				      1 + chan + (tmr_idx * 3));
	} else {
		bool last_enabled = true;

		/* clear the values we set to reset defaults */
		aux_reg = 0;
		gpio_reg = 0;

		for (unsigned int i = 0; i < pf->ptp.info.n_ext_ts; i++)
			if ((pf->ptp.extts_rqs[i].flags &
			     PTP_ENABLE_FEATURE) &&
			    i != chan) {
				last_enabled = false;
			}

		if (last_enabled)
			irq_reg &= ~PFINT_OICR_TSYN_EVNT_M;
	}

	wr32(hw, PFINT_OICR_ENA, irq_reg);
	wr32(hw, GLTSYN_AUX_IN(chan, tmr_idx), aux_reg);
	wr32(hw, GLGEN_GPIO_CTL(gpio_pin), gpio_reg);

	return 0;
}

/**
 * ice_ptp_disable_all_extts - Disable all EXTTS channels
 * @pf: Board private structure
 */
static void ice_ptp_disable_all_extts(struct ice_pf *pf)
{
	for (unsigned int i = 0; i < pf->ptp.info.n_ext_ts ; i++)
		if (pf->ptp.extts_rqs[i].flags & PTP_ENABLE_FEATURE)
			ice_ptp_cfg_extts(pf, &pf->ptp.extts_rqs[i],
					  false);

	synchronize_irq(pf->oicr_irq.virq);
}

/**
 * ice_ptp_enable_all_extts - Enable all EXTTS channels
 * @pf: Board private structure
 *
 * Called during reset to restore user configuration.
 */
static void ice_ptp_enable_all_extts(struct ice_pf *pf)
{
	for (unsigned int i = 0; i < pf->ptp.info.n_ext_ts ; i++)
		if (pf->ptp.extts_rqs[i].flags & PTP_ENABLE_FEATURE)
			ice_ptp_cfg_extts(pf, &pf->ptp.extts_rqs[i],
					  true);
}

/**
 * ice_ptp_write_perout - Write periodic wave parameters to HW
 * @hw: pointer to the HW struct
 * @chan: target channel
 * @gpio_pin: target GPIO pin
 * @start: target time to start periodic output
 * @period: target period
 *
 * Context: Acquires adapter->cgu_r9_lock on E825.
 * Return: 0 on success, negative error code otherwise
 */
static int ice_ptp_write_perout(struct ice_hw *hw, unsigned int chan,
				unsigned int gpio_pin, u64 start, u64 period)
{

	u8 tmr_idx = hw->func_caps.ts_func_info.tmr_index_owned;
	u32 val = 0;
	int err = 0;

	/* 0. Reset mode & out_en in AUX_OUT */
	wr32(hw, GLTSYN_AUX_OUT(chan, tmr_idx), 0);

	/* HW toggles output when source clock hits the TGT and then adds
	 * GLTSYN_CLKO value to the target, so it ends up with 50% duty cycle.
	 */
	period >>= 1;

	/* For proper operation, GLTSYN_CLKO must be larger than clock tick and
	 * period has to fit in 32 bit register. Check before the E825 CGU 1PPS
	 * output is enabled, which nothing would disable on failure.
	 */
#define MIN_PULSE 3
	if (!!period && (period <= MIN_PULSE || period > U32_MAX)) {
		dev_err(ice_hw_to_dev(hw), "CLK period ticks must be >= %d && <= 2^32",
			MIN_PULSE);
		return -EIO;
	}

	if (hw->mac_type == ICE_MAC_GENERIC_3K_E825) {
		struct ice_pf *pf = container_of(hw, struct ice_pf, hw);

		/* Enable/disable CGU 1PPS output for E825C. The CGU is behind
		 * the sideband queue, which is not usable during or after a
		 * failed reset. Still disable the output in the timer and GPIO
		 * registers then, and report the error.
		 */
		scoped_guard(mutex, &pf->adapter->cgu_r9_lock)
			err = ice_tspll_cfg_pps_out_e825c(hw, !!period);
		if (err && period)
			return err;
	}

	/* 1. Write perout with half of required period value. */
	wr32(hw, GLTSYN_CLKO(chan, tmr_idx), lower_32_bits(period));

	/* 2. Write TARGET time */
	wr32(hw, GLTSYN_TGT_L(chan, tmr_idx), lower_32_bits(start));
	wr32(hw, GLTSYN_TGT_H(chan, tmr_idx), upper_32_bits(start));

	/* 3. Write AUX_OUT register */
	if (!!period)
		val = GLTSYN_AUX_OUT_0_OUT_ENA_M | GLTSYN_AUX_OUT_0_OUTMOD_M;
	wr32(hw, GLTSYN_AUX_OUT(chan, tmr_idx), val);

	/* 4. write GPIO CTL reg */
	/* TRI_CTL=1 drives SDPs high instead of tristating them */
	val = GLGEN_GPIO_CTL_PIN_DIR_M | GLGEN_GPIO_CTL_TRI_CTL_M;
	if (!!period)
		val |= FIELD_PREP(GLGEN_GPIO_CTL_PIN_FUNC_M,
				  8 + chan + (tmr_idx * 4));

	wr32(hw, GLGEN_GPIO_CTL(gpio_pin), val);
	ice_flush(hw);

	return err;
}

/**
 * ice_ptp_cfg_perout - Configure clock to generate periodic wave
 * @pf: Board private structure
 * @rq: Periodic output request
 * @on: Enable/disable flag
 *
 * Configure the internal clock generator modules to generate the clock wave of
 * specified period.
 *
 * Return: 0 on success, negative error code otherwise
 */
static int ice_ptp_cfg_perout(struct ice_pf *pf, struct ptp_perout_request *rq,
			      int on)
{
	unsigned int gpio_pin, prop_delay_ns;
	u64 clk, period, start, phase;
	struct ice_hw *hw = &pf->hw;
	int pin_desc_idx;
	int err;

	pin_desc_idx = ice_ptp_find_pin_idx(pf, PTP_PF_PEROUT, rq->index);
	if (pin_desc_idx < 0)
		return -EIO;

	gpio_pin = pf->ptp.ice_pin_desc[pin_desc_idx].gpio[1];
	prop_delay_ns = pf->ptp.ice_pin_desc[pin_desc_idx].delay[1];
	period = rq->period.sec * NSEC_PER_SEC + rq->period.nsec;

	/* If we're disabling the output or period is 0, clear out CLKO and TGT
	 * and keep output level low.
	 */
	if (!on || !period)
		return ice_ptp_write_perout(hw, rq->index, gpio_pin, 0, 0);

	if (strncmp(pf->ptp.pin_desc[pin_desc_idx].name, "1PPS", 64) == 0 &&
	    period != NSEC_PER_SEC && hw->mac_type == ICE_MAC_GENERIC) {
		dev_err(ice_pf_to_dev(pf), "1PPS pin supports only 1 s period\n");
		return -EOPNOTSUPP;
	}

	if (period & 0x1) {
		dev_err(ice_pf_to_dev(pf), "CLK Period must be an even value\n");
		return -EIO;
	}

	start = rq->start.sec * NSEC_PER_SEC + rq->start.nsec;

	/* If PTP_PEROUT_PHASE is set, rq has phase instead of start time */
	if (rq->flags & PTP_PEROUT_PHASE)
		phase = start;
	else
		div64_u64_rem(start, period, &phase);

	/* If we have only phase or start time is in the past, start the timer
	 * at the next multiple of period, maintaining phase at least 0.5 second
	 * from now, so we have time to write it to HW.
	 */
	err = ice_ptp_read_src_clk_reg(pf, NULL, &clk);
	if (err)
		return err;
	clk += NSEC_PER_MSEC * 500;
	if (rq->flags & PTP_PEROUT_PHASE || start <= clk - prop_delay_ns)
		start = div64_u64(clk + period - 1, period) * period + phase;

	/* Compensate for propagation delay from the generator to the pin. */
	start -= prop_delay_ns;

	return ice_ptp_write_perout(hw, rq->index, gpio_pin, start, period);
}

/**
 * ice_ptp_disable_all_perout - Disable all currently configured outputs
 * @pf: Board private structure
 * @final: the outputs are not enabled again afterwards
 *
 * Disable all currently configured clock outputs. This is necessary before
 * certain changes to the PTP hardware clock. Use ice_ptp_enable_all_perout to
 * re-enable the clocks again.
 */
static void ice_ptp_disable_all_perout(struct ice_pf *pf, bool final)
{
	for (unsigned int i = 0; i < pf->ptp.info.n_per_out; i++) {
		int err;

		if (!pf->ptp.perout_rqs[i].period.sec &&
		    !pf->ptp.perout_rqs[i].period.nsec)
			continue;

		err = ice_ptp_cfg_perout(pf, &pf->ptp.perout_rqs[i], false);
		if (!err)
			continue;

		/* The sideband queue is busy once the reset OICR has arrived,
		 * which is before ice_ptp_prepare_for_reset() runs for an
		 * EMPR, or a CORER or GLOBR started by the firmware or another
		 * PF. A successful rebuild enables the output again, so only
		 * record the failure then. ice_ptp_report_perout_disable()
		 * warns if the reset or the PTP rebuild fails.
		 */
		if (pf->hw.reset_ongoing && !final) {
			WRITE_ONCE(pf->ptp.perout_disable_failed, true);
			dev_dbg(ice_pf_to_dev(pf),
				"Failed to disable periodic output %u during reset, err %d\n",
				i, err);
		} else {
			dev_warn(ice_pf_to_dev(pf),
				 "Failed to disable periodic output %u, err %d\n",
				 i, err);
		}
	}
}

/**
 * ice_ptp_report_perout_disable - Warn about outputs left enabled on reset
 * @pf: Board private structure
 *
 * Called when a reset, or the PTP rebuild after it, fails. The periodic
 * outputs are then not enabled again, so a failure to disable one of them
 * during the reset leaves it in an unknown state.
 */
static void ice_ptp_report_perout_disable(struct ice_pf *pf)
{
	if (!READ_ONCE(pf->ptp.perout_disable_failed))
		return;

	WRITE_ONCE(pf->ptp.perout_disable_failed, false);
	dev_warn(ice_pf_to_dev(pf),
		 "Periodic outputs may still be enabled after a failed reset\n");
}

/**
 * ice_ptp_enable_all_perout - Enable all configured periodic clock outputs
 * @pf: Board private structure
 *
 * Enable all currently configured clock outputs. Use this after
 * ice_ptp_disable_all_perout to reconfigure the output signals according to
 * their configuration.
 */
static void ice_ptp_enable_all_perout(struct ice_pf *pf)
{
	for (unsigned int i = 0; i < pf->ptp.info.n_per_out; i++)
		if (pf->ptp.perout_rqs[i].period.sec ||
		    pf->ptp.perout_rqs[i].period.nsec)
			ice_ptp_cfg_perout(pf, &pf->ptp.perout_rqs[i],
					   true);
}

/**
 * ice_verify_pin - verify if pin supports requested pin function
 * @info: the driver's PTP info structure
 * @pin: Pin index
 * @func: Assigned function
 * @chan: Assigned channel
 *
 * Return: 0 on success, -EOPNOTSUPP when function is not supported.
 */
static int ice_verify_pin(struct ptp_clock_info *info, unsigned int pin,
			  enum ptp_pin_function func, unsigned int chan)
{
	struct ice_pf *pf = ptp_info_to_pf(info);
	const struct ice_ptp_pin_desc *pin_desc;

	pin_desc = &pf->ptp.ice_pin_desc[pin];

	/* Is assigned function allowed? */
	switch (func) {
	case PTP_PF_EXTTS:
		if (pin_desc->gpio[0] < 0)
			return -EOPNOTSUPP;
		break;
	case PTP_PF_PEROUT:
		if (pin_desc->gpio[1] < 0)
			return -EOPNOTSUPP;
		break;
	case PTP_PF_NONE:
		break;
	case PTP_PF_PHYSYNC:
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

/**
 * ice_ptp_gpio_enable - Enable/disable ancillary features of PHC
 * @info: The driver's PTP info structure
 * @rq: The requested feature to change
 * @on: Enable/disable flag
 *
 * Return: 0 on success, negative error code otherwise
 */
static int ice_ptp_gpio_enable(struct ptp_clock_info *info,
			       struct ptp_clock_request *rq, int on)
{
	struct ice_pf *pf = ptp_info_to_pf(info);
	int err;

	switch (rq->type) {
	case PTP_CLK_REQ_PEROUT:
	{
		struct ptp_perout_request *cached =
			&pf->ptp.perout_rqs[rq->perout.index];
		bool was_enabled = cached->period.sec || cached->period.nsec;

		err = ice_ptp_cfg_perout(pf, &rq->perout, on);
		if (!err) {
			*cached = rq->perout;
		} else {
			cached->period.sec = 0;
			cached->period.nsec = 0;
			/* The output of the previous request may still
			 * run. Disable it, so that the hardware matches
			 * the empty cache. Skip a channel which never had
			 * a successful request then: it left no output
			 * running, and the disable clears the adapter-wide
			 * 1PPS output enable on E825, which the other
			 * channels may still need.
			 */
			if (on && was_enabled &&
			    ice_ptp_cfg_perout(pf, &rq->perout, 0))
				dev_warn(ice_pf_to_dev(pf), "Failed to disable periodic output %u after a failed request\n",
					 rq->perout.index);
		}
		return err;
	}
	case PTP_CLK_REQ_EXTTS:
	{
		struct ptp_extts_request *cached =
			&pf->ptp.extts_rqs[rq->extts.index];

		err = ice_ptp_cfg_extts(pf, &rq->extts, on);
		if (!err)
			*cached = rq->extts;
		else
			cached->flags &= ~PTP_ENABLE_FEATURE;
		return err;
	}
	default:
		return -EOPNOTSUPP;
	}
}

/**
 * ice_ptp_gettimex64 - Get the time of the clock
 * @info: the driver's PTP info structure
 * @ts: timespec64 structure to hold the current time value
 * @sts: Optional parameter for holding a pair of system timestamps from
 *       the system clock. Will be ignored if NULL is given.
 *
 * Read the device clock and return the correct value on ns, after converting it
 * into a timespec struct.
 */
static int
ice_ptp_gettimex64(struct ptp_clock_info *info, struct timespec64 *ts,
		   struct ptp_system_timestamp *sts)
{
	struct ice_pf *pf = ptp_info_to_pf(info);
	u64 time_ns;
	int err;

	err = ice_ptp_read_src_clk_reg(pf, sts, &time_ns);
	if (err)
		return err;

	*ts = ns_to_timespec64(time_ns);
	return 0;
}

/**
 * __ice_ptp_settime64 - Set the time of the clock without checking the state
 * @info: the driver's PTP info structure
 * @ts: timespec64 structure that holds the new time value
 *
 * Set the device clock to the user input value. The conversion from timespec
 * to ns happens in the write function.
 */
static int
__ice_ptp_settime64(struct ptp_clock_info *info, const struct timespec64 *ts)
{
	struct ice_pf *pf = ptp_info_to_pf(info);
	struct timespec64 ts64 = *ts;
	struct ice_hw *hw = &pf->hw;
	int err;

	/* For Vernier mode on E82X, we need to recalibrate after new settime.
	 * Start with marking timestamps as invalid.
	 */
	if (hw->mac_type == ICE_MAC_GENERIC) {
		err = ice_ptp_clear_phy_offset_ready_e82x(hw);
		if (err)
			dev_warn(ice_pf_to_dev(pf), "Failed to mark timestamps as invalid before settime\n");
	}

	mutex_lock(ice_hw_to_ptp_lock(hw));

	/* Disable periodic outputs */
	ice_ptp_disable_all_perout(pf, false);

	err = ice_ptp_write_init(pf, &ts64);
	mutex_unlock(ice_hw_to_ptp_lock(hw));

	if (!err)
		ice_ptp_reset_cached_phctime(pf);

	/* Reenable periodic outputs */
	ice_ptp_enable_all_perout(pf);

	/* Recalibrate and re-enable timestamp blocks for E822/E823 */
	if (hw->mac_type == ICE_MAC_GENERIC)
		ice_ptp_restart_all_phy(pf);

	if (err) {
		dev_err(ice_pf_to_dev(pf), "PTP failed to set time %d\n", err);
		return err;
	}

	return 0;
}

/**
 * ice_ptp_adjtime_nonatomic - Do a non-atomic clock adjustment
 * @info: the driver's PTP info structure
 * @delta: Offset in nanoseconds to adjust the time by
 */
static int ice_ptp_adjtime_nonatomic(struct ptp_clock_info *info, s64 delta)
{
	struct timespec64 now, then;
	int ret;

	then = ns_to_timespec64(delta);
	ret = ice_ptp_gettimex64(info, &now, NULL);
	if (ret)
		return ret;
	now = timespec64_add(now, then);

	return __ice_ptp_settime64(info, (const struct timespec64 *)&now);
}

/**
 * __ice_ptp_adjtime - Adjust the time of the clock by the indicated delta
 * @info: the driver's PTP info structure
 * @delta: Offset in nanoseconds to adjust the time by
 */
static int __ice_ptp_adjtime(struct ptp_clock_info *info, s64 delta)
{
	struct ice_pf *pf = ptp_info_to_pf(info);
	struct ice_hw *hw = &pf->hw;
	struct device *dev;
	int err;

	dev = ice_pf_to_dev(pf);

	/* Hardware only supports atomic adjustments using signed 32-bit
	 * integers. For any adjustment outside this range, perform
	 * a non-atomic get->adjust->set flow.
	 */
	if (delta > S32_MAX || delta < S32_MIN) {
		dev_dbg(dev, "delta = %lld, adjtime non-atomic\n", delta);
		err = ice_ptp_adjtime_nonatomic(info, delta);
		ice_trace(ptp_clk_adjtime, pf, delta, err);
		return err;
	}

	mutex_lock(ice_hw_to_ptp_lock(hw));

	/* Disable periodic outputs */
	ice_ptp_disable_all_perout(pf, false);

	err = ice_ptp_write_adj(pf, delta);

	/* Reenable periodic outputs */
	ice_ptp_enable_all_perout(pf);

	mutex_unlock(ice_hw_to_ptp_lock(hw));

	ice_trace(ptp_clk_adjtime, pf, delta, err);
	if (err) {
		dev_err(dev, "PTP failed to adjust time, err %d\n", err);
		return err;
	}

	ice_ptp_reset_cached_phctime(pf);

	return 0;
}

/**
 * ice_ptp_settime64 - Set the time of the clock
 * @info: the driver's PTP info structure
 * @ts: timespec64 structure that holds the new time value
 *
 * Refuse to change the time unless PTP is READY. During a reset, the source
 * timer is stopped, and the PHC is restored from a sample of the running
 * clock, see ice_ptp_rebuild_owner(). A sample of the stopped clock taken
 * after a time change would break that. Hold the state lock, which reset
 * preparation holds while it stops the timer.
 *
 * Context: Acquires pf->ptp.state_lock.
 * Return: 0 on success, -EBUSY if PTP is not READY, other negative error code
 * otherwise.
 */
static int
ice_ptp_settime64(struct ptp_clock_info *info, const struct timespec64 *ts)
{
	struct ice_pf *pf = ptp_info_to_pf(info);

	guard(mutex)(&pf->ptp.state_lock);
	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return -EBUSY;

	return __ice_ptp_settime64(info, ts);
}

/**
 * ice_ptp_adjtime - Adjust the time of the clock by the indicated delta
 * @info: the driver's PTP info structure
 * @delta: Offset in nanoseconds to adjust the time by
 *
 * Refuse to change the time unless PTP is READY, see ice_ptp_settime64().
 *
 * Context: Acquires pf->ptp.state_lock.
 * Return: 0 on success, -EBUSY if PTP is not READY, other negative error code
 * otherwise.
 */
static int ice_ptp_adjtime(struct ptp_clock_info *info, s64 delta)
{
	struct ice_pf *pf = ptp_info_to_pf(info);

	guard(mutex)(&pf->ptp.state_lock);
	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY) {
		ice_trace(ptp_clk_adjtime, pf, delta, -EBUSY);
		return -EBUSY;
	}

	return __ice_ptp_adjtime(info, delta);
}

/**
 * struct ice_crosststamp_cfg - Device cross timestamp configuration
 * @lock_reg: The hardware semaphore lock to use
 * @lock_busy: Bit in the semaphore lock indicating the lock is busy
 * @ctl_reg: The hardware register to request cross timestamp
 * @ctl_active: Bit in the control register to request cross timestamp
 * @art_time_l: Lower 32-bits of ART system time
 * @art_time_h: Upper 32-bits of ART system time
 * @dev_time_l: Lower 32-bits of device time (per timer index)
 * @dev_time_h: Upper 32-bits of device time (per timer index)
 */
struct ice_crosststamp_cfg {
	/* HW semaphore lock register */
	u32 lock_reg;
	u32 lock_busy;

	/* Capture control register */
	u32 ctl_reg;
	u32 ctl_active;

	/* Time storage */
	u32 art_time_l;
	u32 art_time_h;
	u32 dev_time_l[2];
	u32 dev_time_h[2];
};

static const struct ice_crosststamp_cfg ice_crosststamp_cfg_e82x = {
	.lock_reg = PFHH_SEM,
	.lock_busy = PFHH_SEM_BUSY_M,
	.ctl_reg = GLHH_ART_CTL,
	.ctl_active = GLHH_ART_CTL_ACTIVE_M,
	.art_time_l = GLHH_ART_TIME_L,
	.art_time_h = GLHH_ART_TIME_H,
	.dev_time_l[0] = GLTSYN_HHTIME_L(0),
	.dev_time_h[0] = GLTSYN_HHTIME_H(0),
	.dev_time_l[1] = GLTSYN_HHTIME_L(1),
	.dev_time_h[1] = GLTSYN_HHTIME_H(1),
};

#ifdef CONFIG_ICE_HWTS
static const struct ice_crosststamp_cfg ice_crosststamp_cfg_e830 = {
	.lock_reg = E830_PFPTM_SEM,
	.lock_busy = E830_PFPTM_SEM_BUSY_M,
	.ctl_reg = E830_GLPTM_ART_CTL,
	.ctl_active = E830_GLPTM_ART_CTL_ACTIVE_M,
	.art_time_l = E830_GLPTM_ART_TIME_L,
	.art_time_h = E830_GLPTM_ART_TIME_H,
	.dev_time_l[0] = E830_GLTSYN_PTMTIME_L(0),
	.dev_time_h[0] = E830_GLTSYN_PTMTIME_H(0),
	.dev_time_l[1] = E830_GLTSYN_PTMTIME_L(1),
	.dev_time_h[1] = E830_GLTSYN_PTMTIME_H(1),
};

#endif /* CONFIG_ICE_HWTS */
/**
 * struct ice_crosststamp_ctx - Device cross timestamp context
 * @snapshot: snapshot of system clocks for historic interpolation
 * @snapshot_clock_id: System clock ID for @snapshot
 * @pf: pointer to the PF private structure
 * @cfg: pointer to hardware configuration for cross timestamp
 */
struct ice_crosststamp_ctx {
	struct system_time_snapshot snapshot;
	clockid_t snapshot_clock_id;
	struct ice_pf *pf;
	const struct ice_crosststamp_cfg *cfg;
};

/**
 * ice_capture_crosststamp - Capture a device/system cross timestamp
 * @device: Current device time
 * @system: System counter value read synchronously with device time
 * @__ctx: Context passed from ice_ptp_getcrosststamp
 *
 * Read device and system (ART) clock simultaneously and return the corrected
 * clock values in ns.
 *
 * Return: zero on success, or a negative error code on failure.
 */
static int ice_capture_crosststamp(ktime_t *device,
				   struct system_counterval_t *system,
				   void *__ctx)
{
	struct ice_crosststamp_ctx *ctx = __ctx;
	const struct ice_crosststamp_cfg *cfg;
	u32 lock, ctl, ts_lo, ts_hi, tmr_idx;
	struct ice_pf *pf;
	struct ice_hw *hw;
	int err;
	u64 ts;

	cfg = ctx->cfg;
	pf = ctx->pf;
	hw = &pf->hw;

	tmr_idx = hw->func_caps.ts_func_info.tmr_index_assoc;
	if (tmr_idx > 1)
		return -EINVAL;

	/* Poll until we obtain the cross-timestamp hardware semaphore */
	err = rd32_poll_timeout(hw, cfg->lock_reg, lock,
				!(lock & cfg->lock_busy),
				10 * USEC_PER_MSEC, 50 * USEC_PER_MSEC);
	if (err) {
		dev_err(ice_pf_to_dev(pf), "PTP failed to get cross timestamp lock\n");
		return -EBUSY;
	}

	/* Snapshot system time for historic interpolation */
	ktime_get_snapshot_id(ctx->snapshot_clock_id, &ctx->snapshot);

	/* Start the ART and device clock sync sequence */
	ctl = rd32(hw, cfg->ctl_reg);
	ctl |= cfg->ctl_active;
	wr32(hw, cfg->ctl_reg, ctl);

	/* Poll until hardware completes the capture */
	err = rd32_poll_timeout(hw, cfg->ctl_reg, ctl, !(ctl & cfg->ctl_active),
				5, 20 * USEC_PER_MSEC);
	if (err)
		goto err_timeout;

	/* Read ART system time */
	ts_lo = rd32(hw, cfg->art_time_l);
	ts_hi = rd32(hw, cfg->art_time_h);
	ts = ((u64)ts_hi << 32) | ts_lo;
	system->cycles = ts;
	system->cs_id = CSID_X86_ART;
	system->use_nsecs = true;

	/* Read Device source clock time */
	ts_lo = rd32(hw, cfg->dev_time_l[tmr_idx]);
	ts_hi = rd32(hw, cfg->dev_time_h[tmr_idx]);
	ts = ((u64)ts_hi << 32) | ts_lo;
	*device = ns_to_ktime(ts);

err_timeout:
	/* Release HW lock */
	lock = rd32(hw, cfg->lock_reg);
	lock &= ~cfg->lock_busy;
	wr32(hw, cfg->lock_reg, lock);

	return err;
}

/**
 * ice_ptp_getcrosststamp - Capture a device cross timestamp
 * @info: the driver's PTP info structure
 * @cts: The memory to fill the cross timestamp info
 *
 * Capture a cross timestamp between the ART and the device PTP hardware
 * clock. Fill the cross timestamp information and report it back to the
 * caller.
 *
 * In order to correctly correlate the ART timestamp back to the TSC time, the
 * CPU must have X86_FEATURE_TSC_KNOWN_FREQ.
 *
 * Return: zero on success, or a negative error code on failure.
 */
static int ice_ptp_getcrosststamp(struct ptp_clock_info *info,
				  struct system_device_crosststamp *cts)
{
	struct ice_pf *pf = ptp_info_to_pf(info);
	struct ice_crosststamp_ctx ctx = {
		.snapshot_clock_id = cts->clock_id,
		.pf = pf,
	};

	switch (pf->hw.mac_type) {
	case ICE_MAC_GENERIC:
	case ICE_MAC_GENERIC_3K_E825:
		ctx.cfg = &ice_crosststamp_cfg_e82x;
		break;
#ifdef CONFIG_ICE_HWTS
	case ICE_MAC_E830:
		ctx.cfg = &ice_crosststamp_cfg_e830;
		break;
#endif /* CONFIG_ICE_HWTS */
	default:
		return -EOPNOTSUPP;
	}

	return get_device_system_crosststamp(ice_capture_crosststamp, &ctx,
					     &ctx.snapshot, cts);
}

/**
 * ice_ptp_hwtstamp_get - interface to read the timestamping config
 * @netdev: Pointer to network interface device structure
 * @config: Timestamping configuration structure
 *
 * Copy the timestamping config to user buffer
 */
int ice_ptp_hwtstamp_get(struct net_device *netdev,
			 struct kernel_hwtstamp_config *config)
{
	struct ice_pf *pf = ice_netdev_to_pf(netdev);

	if (pf->ptp.state != ICE_PTP_READY)
		return -EIO;

	*config = pf->ptp.tstamp_config;

	return 0;
}

/**
 * ice_ptp_set_timestamp_mode - Setup driver for requested timestamp mode
 * @pf: Board private structure
 * @config: hwtstamp settings requested or saved
 *
 * Context: must hold pf->ptp.state_lock.
 * Return: 0 on success, negative error code otherwise.
 */
static int ice_ptp_set_timestamp_mode(struct ice_pf *pf,
				      struct kernel_hwtstamp_config *config)
{
	switch (config->tx_type) {
	case HWTSTAMP_TX_OFF:
		pf->ptp.tstamp_config.tx_type = HWTSTAMP_TX_OFF;
		break;
	case HWTSTAMP_TX_ON:
		pf->ptp.tstamp_config.tx_type = HWTSTAMP_TX_ON;
		break;
	default:
		return -ERANGE;
	}

	switch (config->rx_filter) {
	case HWTSTAMP_FILTER_NONE:
		pf->ptp.tstamp_config.rx_filter = HWTSTAMP_FILTER_NONE;
		break;
	case HWTSTAMP_FILTER_PTP_V1_L4_EVENT:
	case HWTSTAMP_FILTER_PTP_V1_L4_SYNC:
	case HWTSTAMP_FILTER_PTP_V1_L4_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_L2_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_L4_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_L2_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_L4_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_L4_DELAY_REQ:
	case HWTSTAMP_FILTER_NTP_ALL:
	case HWTSTAMP_FILTER_ALL:
		pf->ptp.tstamp_config.rx_filter = HWTSTAMP_FILTER_ALL;
		break;
	default:
		return -ERANGE;
	}

	/* Immediately update the device timestamping mode */
	return __ice_ptp_restore_timestamp_mode(pf);
}

/**
 * ice_ptp_hwtstamp_set - interface to control the timestamping
 * @netdev: Pointer to network interface device structure
 * @config: Timestamping configuration structure
 * @extack: Netlink extended ack structure for error reporting
 *
 * Get the user config and store it
 */
int ice_ptp_hwtstamp_set(struct net_device *netdev,
			 struct kernel_hwtstamp_config *config,
			 struct netlink_ext_ack *extack)
{
	struct ice_pf *pf = ice_netdev_to_pf(netdev);
	int err;

	/* Check the state and program the device under the state lock, so
	 * that the configuration reported as set has reached the device.
	 */
	guard(mutex)(&pf->ptp.state_lock);
	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return -EAGAIN;

	err = ice_ptp_set_timestamp_mode(pf, config);
	if (err)
		return err;

	/* Return the actual configuration set */
	*config = pf->ptp.tstamp_config;

	return 0;
}

/**
 * ice_ptp_get_rx_hwts - Get packet Rx timestamp in ns
 * @rx_desc: Receive descriptor
 * @pkt_ctx: Packet context to get the cached time
 *
 * The driver receives a notification in the receive descriptor with timestamp.
 */
u64 ice_ptp_get_rx_hwts(const union ice_32b_rx_flex_desc *rx_desc,
			const struct ice_pkt_ctx *pkt_ctx)
{
	u64 ts_ns, cached_time;
	u32 ts_high;

	if (!(rx_desc->wb.time_stamp_low & ICE_PTP_TS_VALID))
		return 0;

	cached_time = READ_ONCE(pkt_ctx->cached_phctime);

	/* Do not report a timestamp if we don't have a cached PHC time */
	if (!cached_time)
		return 0;

	/* Use ice_ptp_extend_32b_ts directly, using the ring-specific cached
	 * PHC value, rather than accessing the PF. This also allows us to
	 * simply pass the upper 32bits of nanoseconds directly. Calling
	 * ice_ptp_extend_40b_ts is unnecessary as it would just discard these
	 * bits itself.
	 */
	ts_high = le32_to_cpu(rx_desc->wb.flex_ts.ts_high);
	ts_ns = ice_ptp_extend_32b_ts(cached_time, ts_high);

	ice_trace(rx_hwtstamp, cached_time, ts_high, ts_ns);

	return ts_ns;
}

/**
 * ice_ptp_setup_pin_cfg - setup PTP pin_config structure
 * @pf: Board private structure
 */
static void ice_ptp_setup_pin_cfg(struct ice_pf *pf)
{
	for (unsigned int i = 0; i < pf->ptp.info.n_pins; i++) {
		const struct ice_ptp_pin_desc *desc = &pf->ptp.ice_pin_desc[i];
		struct ptp_pin_desc *pin = &pf->ptp.pin_desc[i];
		const char *name;

		if (!ice_is_feature_supported(pf, ICE_F_SMA_CTRL))
			name = ice_pin_names[desc->name_idx];
		else
			name = ice_pin_names_dpll[desc->name_idx];

		strscpy(pin->name, name, sizeof(pin->name));

		pin->index = i;
	}

	pf->ptp.info.pin_config = pf->ptp.pin_desc;
}

/**
 * ice_ptp_disable_pins - Disable PTP pins
 * @pf: pointer to the PF structure
 *
 * Disable the OS access to the pins. Called to clear out the OS
 * indications of pin support when we fail to setup pin array.
 */
static void ice_ptp_disable_pins(struct ice_pf *pf)
{
	struct ptp_clock_info *info = &pf->ptp.info;

	dev_warn(ice_pf_to_dev(pf), "Failed to configure PTP pin control\n");

	info->enable = NULL;
	info->verify = NULL;
	info->n_pins = 0;
	info->n_ext_ts = 0;
	info->n_per_out = 0;
}

/**
 * ice_ptp_parse_sdp_entries - update ice_ptp_pin_desc structure from NVM
 * @pf: pointer to the PF structure
 * @entries: SDP connection section from NVM
 * @num_entries: number of valid entries in sdp_entries
 * @pins: PTP pins array to update
 *
 * Return: 0 on success, negative error code otherwise.
 */
static int ice_ptp_parse_sdp_entries(struct ice_pf *pf, __le16 *entries,
				     unsigned int num_entries,
				     struct ice_ptp_pin_desc *pins)
{
	unsigned int n_pins = 0;
	unsigned int i;

	/* Setup ice_pin_desc array */
	for (i = 0; i < ICE_N_PINS_MAX; i++) {
		pins[i].name_idx = -1;
		pins[i].gpio[0] = -1;
		pins[i].gpio[1] = -1;
	}

	for (i = 0; i < num_entries; i++) {
		u16 entry = le16_to_cpu(entries[i]);
		DECLARE_BITMAP(bitmap, GPIO_NA);
		unsigned int idx;
		bool dir;
		u16 gpio;

		*bitmap = FIELD_GET(ICE_AQC_NVM_SDP_AC_PIN_M, entry);

		/* Check if entry's pin bitmap is valid. */
		if (bitmap_empty(bitmap, GPIO_NA))
			continue;

		dir = !!FIELD_GET(ICE_AQC_NVM_SDP_AC_DIR_M, entry);
		gpio = FIELD_GET(ICE_AQC_NVM_SDP_AC_SDP_NUM_M, entry);

		for (idx = 0; idx < ICE_N_PINS_MAX; idx++) {
			if (pins[idx].name_idx == gpio)
				break;
		}

		if (idx == ICE_N_PINS_MAX) {
			/* Pin not found, setup its entry and name */
			idx = n_pins++;
			pins[idx].name_idx = gpio;
		}
		pins[idx].gpio[dir] = gpio;
	}

	for (i = 0; i < n_pins; i++) {
		dev_dbg(ice_pf_to_dev(pf),
			"NVM pin entry[%d] : name_idx %d gpio_out %d gpio_in %d\n",
			i, pins[i].name_idx, pins[i].gpio[1], pins[i].gpio[0]);
	}

	pf->ptp.info.n_pins = n_pins;
	return 0;
}

/**
 * ice_ptp_set_funcs_e82x - Set specialized functions for E82X support
 * @pf: Board private structure
 *
 * Assign functions to the PTP capabilities structure for E82X devices.
 * Functions which operate across all device families should be set directly
 * in ice_ptp_set_caps. Only add functions here which are distinct for E82X
 * devices.
 */
static void ice_ptp_set_funcs_e82x(struct ice_pf *pf)
{
	pf->ptp.info.getcrosststamp = ice_ptp_getcrosststamp;

	if (pf->hw.mac_type == ICE_MAC_GENERIC_3K_E825) {
		pf->ptp.ice_pin_desc = ice_pin_desc_e825c;
		pf->ptp.info.n_pins = ARRAY_SIZE(ice_pin_desc_e825c);
	} else {
		pf->ptp.ice_pin_desc = ice_pin_desc_e82x;
		pf->ptp.info.n_pins = ARRAY_SIZE(ice_pin_desc_e82x);
	}
	ice_ptp_setup_pin_cfg(pf);
}

/**
 * ice_ptp_set_funcs_e810 - Set specialized functions for E810 support
 * @pf: Board private structure
 *
 * Assign functions to the PTP capabiltiies structure for E810 devices.
 * Functions which operate across all device families should be set directly
 * in ice_ptp_set_caps. Only add functions here which are distinct for E810
 * devices.
 */
static void ice_ptp_set_funcs_e810(struct ice_pf *pf)
{
	__le16 entries[ICE_AQC_NVM_SDP_AC_MAX_SIZE];
	struct ice_ptp_pin_desc *desc = NULL;
	struct ice_ptp *ptp = &pf->ptp;
	unsigned int num_entries;
	int err;

	err = ice_ptp_read_sdp_ac(&pf->hw, entries, &num_entries);
	if (err) {
		/* SDP section does not exist in NVM or is corrupted */
		if (ice_is_feature_supported(pf, ICE_F_SMA_CTRL)) {
			ptp->ice_pin_desc = ice_pin_desc_dpll;
			ptp->info.n_pins = ARRAY_SIZE(ice_pin_desc_dpll);
		} else {
			pf->ptp.ice_pin_desc = ice_pin_desc_e810;
			pf->ptp.info.n_pins = ARRAY_SIZE(ice_pin_desc_e810);
		}
		err = 0;
	} else {
		desc = devm_kzalloc_objs(ice_pf_to_dev(pf),
					 struct ice_ptp_pin_desc,
					 ICE_N_PINS_MAX);
		if (!desc)
			goto err;

		err = ice_ptp_parse_sdp_entries(pf, entries, num_entries, desc);
		if (err)
			goto err;

		ptp->ice_pin_desc = (const struct ice_ptp_pin_desc *)desc;
	}

	ptp->info.pin_config = ptp->pin_desc;
	ice_ptp_setup_pin_cfg(pf);

err:
	if (err) {
		devm_kfree(ice_pf_to_dev(pf), desc);
		ice_ptp_disable_pins(pf);
	}
}

/**
 * ice_ptp_set_funcs_e830 - Set specialized functions for E830 support
 * @pf: Board private structure
 *
 * Assign functions to the PTP capabiltiies structure for E830 devices.
 * Functions which operate across all device families should be set directly
 * in ice_ptp_set_caps. Only add functions here which are distinct for E830
 * devices.
 */
static void ice_ptp_set_funcs_e830(struct ice_pf *pf)
{
#ifdef CONFIG_ICE_HWTS
	if (pcie_ptm_enabled(pf->pdev) && boot_cpu_has(X86_FEATURE_ART))
		pf->ptp.info.getcrosststamp = ice_ptp_getcrosststamp;

#endif /* CONFIG_ICE_HWTS */
	/* Rest of the config is the same as base E810 */
	pf->ptp.ice_pin_desc = ice_pin_desc_e810;
	pf->ptp.info.n_pins = ARRAY_SIZE(ice_pin_desc_e810);
	ice_ptp_setup_pin_cfg(pf);
}

/**
 * ice_ptp_set_caps - Set PTP capabilities
 * @pf: Board private structure
 */
static void ice_ptp_set_caps(struct ice_pf *pf)
{
	struct ptp_clock_info *info = &pf->ptp.info;
	struct device *dev = ice_pf_to_dev(pf);

	snprintf(info->name, sizeof(info->name) - 1, "%s-%s-clk",
		 dev_driver_string(dev), dev_name(dev));
	info->owner = THIS_MODULE;
	info->max_adj = 100000000;
	info->adjtime = ice_ptp_adjtime;
	info->adjfine = ice_ptp_adjfine;
	info->gettimex64 = ice_ptp_gettimex64;
	info->settime64 = ice_ptp_settime64;
	info->n_per_out = GLTSYN_TGT_H_IDX_MAX;
	info->n_ext_ts = GLTSYN_EVNT_H_IDX_MAX;
	info->enable = ice_ptp_gpio_enable;
	info->verify = ice_verify_pin;

	info->supported_extts_flags = PTP_RISING_EDGE |
				      PTP_FALLING_EDGE |
				      PTP_STRICT_FLAGS;
	info->supported_perout_flags = PTP_PEROUT_PHASE;

	switch (pf->hw.mac_type) {
	case ICE_MAC_E810:
		ice_ptp_set_funcs_e810(pf);
		return;
	case ICE_MAC_E830:
		ice_ptp_set_funcs_e830(pf);
		return;
	case ICE_MAC_GENERIC:
	case ICE_MAC_GENERIC_3K_E825:
		ice_ptp_set_funcs_e82x(pf);
		return;
	default:
		return;
	}
}

/**
 * ice_ptp_create_clock - Create PTP clock device for userspace
 * @pf: Board private structure
 *
 * This function creates a new PTP clock device. It only creates one if we
 * don't already have one. Will return error if it can't create one, but success
 * if we already have a device. Should be used by ice_ptp_init to create clock
 * initially, and prevent global resets from creating new clock devices.
 */
static long ice_ptp_create_clock(struct ice_pf *pf)
{
	struct ptp_clock_info *info;
	struct ptp_clock *clock;
	struct device *dev;

	/* No need to create a clock device if we already have one */
	if (pf->ptp.clock)
		return 0;

	ice_ptp_set_caps(pf);

	info = &pf->ptp.info;
	dev = ice_pf_to_dev(pf);

	/* Attempt to register the clock before enabling the hardware. */
	clock = ptp_clock_register(info, dev);
	if (IS_ERR(clock)) {
		dev_err(ice_pf_to_dev(pf), "Failed to register PTP clock device");
		return PTR_ERR(clock);
	}

	/* Sibling PFs read it locklessly with acquire ordering, paired
	 * with ice_ptp_clock_index(): a PF that sees the clock pointer also
	 * sees the index that ptp_clock_register() has written.
	 */
	smp_store_release(&pf->ptp.clock, clock);

	return 0;
}

/**
 * ice_ptp_tx_submitted - Record when a timestamped frame is submitted for DMA
 * @tx: the PTP Tx timestamp tracker the timestamp was requested from
 * @idx: the timestamp index returned by ice_ptp_request_ts()
 * @skb: the SKB of the timestamp request
 *
 * Called from the transmit path right before the Tx ring tail is written to
 * hand the frame over to the hardware. E825 measures from this point whether
 * the PHY timestamp block takes too long to report the timestamp. The slot
 * may have been released and claimed again since the request, for instance by
 * a tracker flush, so only record the time if it still holds @skb, which the
 * transmit path keeps alive.
 */
void ice_ptp_tx_submitted(struct ice_ptp_tx *tx, s8 idx, struct sk_buff *skb)
{
	u8 slot = idx - tx->offset;

	if (!tx->track_submit)
		return;

	guard(spinlock_irqsave)(&tx->lock);
	if (tx->init && slot < tx->len && test_bit(slot, tx->in_use) &&
	    tx->tstamps[slot].skb == skb)
		tx->tstamps[slot].submit_ns = ktime_get_ns();
}

/**
 * ice_ptp_request_ts - Request an available Tx timestamp index
 * @tx: the PTP Tx timestamp tracker to request from
 * @skb: the SKB to associate with this timestamp request
 */
s8 ice_ptp_request_ts(struct ice_ptp_tx *tx, struct sk_buff *skb)
{
	struct ice_ptp_port *ptp_port = container_of(tx, struct ice_ptp_port,
						     tx);
	struct ice_pf *pf = ptp_port_to_pf(ptp_port);
	struct ice_ptp *ctrl_ptp;
	unsigned long flags;
	bool ready;
	u8 idx;

	spin_lock_irqsave(&tx->lock, flags);

	/* Read under tx->lock to order against the flush in ice_ptp_rebuild().
	 * In ICE_PTP_TX_INTERRUPT_NONE mode the clock owner services the tracker.
	 * Requests are refused in RESETTING too, as nothing processes Tx
	 * timestamps until PTP is READY again.
	 */
	if (pf->ptp.tx_interrupt_mode == ICE_PTP_TX_INTERRUPT_NONE) {
		scoped_guard(rcu) {
			ctrl_ptp = ice_get_ctrl_ptp(pf);
			ready = ctrl_ptp &&
				READ_ONCE(ctrl_ptp->state) == ICE_PTP_READY;
		}
	} else {
		ready = READ_ONCE(pf->ptp.state) == ICE_PTP_READY;
	}

	if (!ready || !ice_ptp_is_tx_tracker_up(tx)) {
		spin_unlock_irqrestore(&tx->lock, flags);
		return -1;
	}

	/* Find and set the first available index, starting after the last one
	 * handed out in round-robin mode, or after the last one read by the
	 * firmware in low latency mode.
	 */
	idx = find_next_zero_bit(tx->in_use, tx->len,
				 tx->round_robin ? tx->next_idx :
				 tx->last_ll_ts_idx_read + 1);
	if (idx == tx->len)
		idx = find_first_zero_bit(tx->in_use, tx->len);

	if (idx < tx->len) {
		/* A timestamp may have been latched into the slot after it was
		 * released without its timestamp being read, for instance by
		 * a flush or a timeout. Clear it, so that it is not reported
		 * for this request. This cannot catch a timestamp latched
		 * after the slot is handed out, which round-robin allocation
		 * makes unlikely.
		 */
		ice_clear_stale_phy_tstamp(&pf->hw, tx->block,
					   idx + tx->offset);
		tx->next_idx = idx + 1;

		/* We got a valid index that no other thread could have set. Store
		 * a reference to the skb and the start time to allow discarding old
		 * requests.
		 */
		tx->tstamps[idx].start_ns = ktime_get_ns();
		tx->tstamps[idx].retained = false;
		tx->tstamps[idx].submit_ns = 0;
		tx->tstamps[idx].skb = skb_get(skb);
		tx->tstamps[idx].claim = ++tx->last_claim;
		skb_shinfo(skb)->tx_flags |= SKBTX_IN_PROGRESS;
		clear_bit(idx, tx->stale);
		/* ice_ptp_process_tx_tstamp() samples the slot under the
		 * tracker lock
		 */
		set_bit(idx, tx->in_use);
		ice_trace(tx_tstamp_request, ice_ptp_tx_netdev(tx), skb, idx,
		  tx->tstamps[idx].claim);
	}

	spin_unlock_irqrestore(&tx->lock, flags);

	/* return the appropriate PHY timestamp register index, -1 if no
	 * indexes were available.
	 */
	if (idx >= tx->len)
		return -1;
	else
		return idx + tx->offset;
}

void ice_ptp_process_ts(struct ice_pf *pf)
{
	/* Paired with smp_store_release() in ice_ptp_rebuild() */
	if (smp_load_acquire(&pf->ptp.state) != ICE_PTP_READY)
		return;

	switch (pf->ptp.tx_interrupt_mode) {
	case ICE_PTP_TX_INTERRUPT_NONE:
		/* This device has the clock owner handle timestamps for it */
		return;
	case ICE_PTP_TX_INTERRUPT_SELF: {
		u64 pass_ns = ktime_get_ns();

		/* This device handles its own timestamps */
		if (READ_ONCE(pf->ptp.tx_tstamp_resume_stale)) {
			WRITE_ONCE(pf->ptp.tx_tstamp_resume_stale, false);
			ice_ptp_mark_late_tx_tracker_stale(&pf->ptp.port.tx,
							   pass_ns);
		}
		ice_ptp_process_tx_tstamp(&pf->ptp.port.tx, pass_ns);
		return;
	}
	case ICE_PTP_TX_INTERRUPT_ALL: {
		u64 pass_ns = ktime_get_ns();

		/* This device handles timestamps for all ports. It is not
		 * called before the reset has completed, so this is where
		 * the processing resumes after a rebuild.
		 */
		if (READ_ONCE(pf->ptp.tx_tstamp_resume_stale)) {
			WRITE_ONCE(pf->ptp.tx_tstamp_resume_stale, false);
			ice_ptp_mark_all_late_tx_tracker_stale(pf, pass_ns);
		}
		ice_ptp_tx_tstamp_owner(pf, pass_ns);
		return;
	}
	default:
		WARN_ONCE(1, "Unexpected Tx timestamp interrupt mode %u\n",
			  pf->ptp.tx_interrupt_mode);
		return;
	}
}

static bool ice_port_has_timestamps(struct ice_ptp_tx *tx)
{
	unsigned int idx;

	scoped_guard(spinlock_irqsave, &tx->lock) {
		if (!tx->init)
			return false;

		/* Quarantined slots are no longer processed */
		for_each_set_bit(idx, tx->in_use, tx->len)
			if (!ice_ptp_tx_slot_quarantined(tx, idx))
				return true;
	}

	return false;
}

static bool ice_any_port_has_timestamps(struct ice_pf *pf)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	bool have_tstamps = false;
	struct ice_ptp_port *port;
	int srcu_idx;

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		if (!kref_get_unless_zero(&port->ref))
			continue;

		if (ice_port_has_timestamps(&port->tx))
			have_tstamps = true;

		kref_put(&port->ref, ice_ptp_release_port_srcu);

		if (have_tstamps)
			break;
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);

	return have_tstamps;
}

bool ice_ptp_tx_tstamps_pending(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;
	int ret;

	/* Nothing processes the timestamps unless PTP is READY, so re-arming
	 * the interrupt would only make it fire again.
	 */
	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return false;

	/* Check software indicator */
	switch (pf->ptp.tx_interrupt_mode) {
	case ICE_PTP_TX_INTERRUPT_NONE:
		return false;
	case ICE_PTP_TX_INTERRUPT_SELF:
		if (ice_port_has_timestamps(&pf->ptp.port.tx))
			return true;
		break;
	case ICE_PTP_TX_INTERRUPT_ALL:
		if (ice_any_port_has_timestamps(pf))
			return true;
		break;
	default:
		WARN_ONCE(1, "Unexpected Tx timestamp interrupt mode %u\n",
			  pf->ptp.tx_interrupt_mode);
		break;
	}

	/* Check hardware indicator */
	ret = ice_check_phy_tx_tstamp_ready(hw);
	if (ret < 0) {
		dev_dbg(ice_pf_to_dev(pf), "Unable to read PHY Tx timestamp ready bitmap, err %d\n",
			ret);
		/* Stop triggering IRQs if we're unable to read PHY */
		return false;
	}

	/* ice_check_phy_tx_tstamp_ready() returns 1 if there are timestamps
	 * available, 0 if there are no waiting timestamps, and a negative
	 * value if there was an error (which we checked for above).
	 */
	return ret > 0;
}

/**
 * ice_ptp_ts_irq - Process the PTP Tx timestamps in IRQ context
 * @pf: Board private structure
 *
 * Return: IRQ_WAKE_THREAD if Tx timestamp read has to be handled in the bottom
 *         half of the interrupt and IRQ_HANDLED otherwise.
 */
irqreturn_t ice_ptp_ts_irq(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;

	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return IRQ_HANDLED;

	switch (hw->mac_type) {
	case ICE_MAC_E810:
		/* E810 capable of low latency timestamping with interrupt can
		 * request a single timestamp in the top half and wait for
		 * a second LL TS interrupt from the FW when it's ready.
		 */
		if (hw->dev_caps.ts_dev_info.ts_ll_int_read) {
			struct ice_ptp_tx *tx = &pf->ptp.port.tx;

			if (!ice_pf_state_is_nominal(pf))
				return IRQ_HANDLED;

			/* If a request is in flight, this is noted and served
			 * when it completes.
			 */
			spin_lock(&tx->lock);
			tx->ll_ts_rearm = true;
			ice_ptp_req_next_tx_single_tstamp(tx);
			spin_unlock(&tx->lock);

			return IRQ_HANDLED;
		}
		fallthrough; /* non-LL_TS E810 */
	case ICE_MAC_GENERIC:
	case ICE_MAC_GENERIC_3K_E825:
		/* All other devices process timestamps in the bottom half due
		 * to sleeping or polling.
		 */
		if (!ice_ptp_pf_handles_tx_interrupt(pf))
			return IRQ_HANDLED;

		set_bit(ICE_MISC_THREAD_TX_TSTAMP, pf->misc_thread);
		return IRQ_WAKE_THREAD;
	case ICE_MAC_E830:
		/* E830 can read timestamps in the top half using rd32() */
		ice_ptp_process_ts(pf);

		if (ice_ptp_tx_tstamps_pending(pf)) {
			/* Process outstanding Tx timestamps. If there
			 * is more work, re-arm the interrupt to trigger again.
			 */
			wr32(hw, PFINT_OICR, PFINT_OICR_TSYN_TX_M);
			ice_flush(hw);
		}
		return IRQ_HANDLED;
	default:
		return IRQ_HANDLED;
	}
}

/**
 * ice_ptp_maybe_trigger_tx_interrupt - Trigger Tx timstamp interrupt
 * @pf: Board private structure
 *
 * The device PHY issues Tx timestamp interrupts to the driver for processing
 * timestamp data from the PHY. It will not interrupt again until all
 * current timestamp data is read. In rare circumstances, it is possible that
 * the driver fails to read all outstanding data.
 *
 * To avoid getting permanently stuck, periodically check if the PHY has
 * outstanding timestamp data. If so, trigger an interrupt from software to
 * process this data.
 *
 * On E810 with the low latency Tx timestamp interrupt, complete or abandon
 * a request whose completion interrupt was lost, and issue the next request
 * directly instead, see ice_ptp_kick_ll_tx_tstamp().
 */
static void ice_ptp_maybe_trigger_tx_interrupt(struct ice_pf *pf)
{
	struct device *dev = ice_pf_to_dev(pf);
	struct ice_hw *hw = &pf->hw;
	int ret;

	/* Avoid re-triggering OICR on E810 with low latency interrupt path,
	 * restart the low latency requests instead. The capability bit is
	 * parsed from the firmware whatever the MAC type, while the low
	 * latency interface is only used on E810.
	 */
	if (hw->mac_type == ICE_MAC_E810 &&
	    hw->dev_caps.ts_dev_info.ts_ll_int_read) {
		ice_ptp_kick_ll_tx_tstamp(pf);
		return;
	}

	if (!pf->ptp.port.tx.has_ready_bitmap)
		return;

	if (!ice_pf_src_tmr_owned(pf))
		return;

	ret = ice_check_phy_tx_tstamp_ready(hw);
	if (ret < 0) {
		dev_dbg(dev, "PTP periodic task unable to read PHY timestamp ready bitmap, err %d\n",
			ret);
	} else if (ret) {
		dev_dbg(dev, "PTP periodic task detected waiting timestamps. Triggering Tx timestamp interrupt now.\n");

		wr32(hw, PFINT_OICR, PFINT_OICR_TSYN_TX_M);
		ice_flush(hw);
	}
}

/**
 * ice_ptp_tspll_monitor - poll and recover TSPLL lock on E825 owner PFs
 * @pf: Board private structure
 *
 * Called from the PTP periodic worker. On E825 devices that own the source
 * timer, poll the TSPLL lock status via CGU registers and trigger a restart
 * if the lock has been lost. The result is cached in @pf->ptp.tspll_locked
 * so it can be consumed by the DPLL periodic worker via READ_ONCE().
 *
 * TSPLL lock is critical for PHC operation and must be monitored regardless
 * of whether DPLL init succeeded or CONFIG_DPLL is enabled. Placing the
 * monitor here makes recovery independent of the dpll subsystem.
 *
 * AQ read errors are rate-limited and do not stop monitoring. Lock-lost
 * events are logged every 120 retries (~60 s at normal poll rate) to
 * surface persistent failures without flooding the log.
 */
static void ice_ptp_tspll_monitor(struct ice_pf *pf)
{
	bool lock_lost;
	int err;

	if (pf->hw.mac_type != ICE_MAC_GENERIC_3K_E825 ||
	    !ice_pf_src_tmr_owned(pf))
		return;

	/* Serialize the entire monitor tick against TSPLL userspace reconfig
	 * (ice_dpll_tspll_state_on_dpll_set()). Both paths read HW state and
	 * write pf->ptp.tspll_locked; without holding pf->dplls.lock across
	 * the HW read here, a preempted monitor could observe stale HW state
	 * and then overwrite an accurate cache update from the DPLL callback.
	 * pf->dplls.lock is initialized in ice_init_features() before the PTP
	 * kworker starts and destroyed in ice_deinit_features() only after
	 * ice_ptp_release() has drained the kworker, so it is always valid.
	 */
	mutex_lock(&pf->dplls.lock);
	err = ice_tspll_lost_lock_e825c(&pf->hw, &lock_lost);
	if (err) {
		mutex_unlock(&pf->dplls.lock);
		dev_err_ratelimited(ice_pf_to_dev(pf),
				    "Failed reading TimeSync PLL lock status (err: %d). Retrying.\n",
				    err);
		return;
	}

	if (lock_lost) {
		WRITE_ONCE(pf->ptp.tspll_locked, false);
		if (!(pf->ptp.tspll_lock_retries % ICE_TSPLL_LOG_INTERVAL))
			dev_warn(ice_pf_to_dev(pf),
				 "TimeSync PLL lock lost. Retrying to acquire lock.\n");
		err = ice_tspll_restart_e825c(&pf->hw);
		if (err)
			dev_err_ratelimited(ice_pf_to_dev(pf),
					    "Failed to restart TimeSync PLL (err: %d).\n",
					    err);
		pf->ptp.tspll_lock_retries++;
	} else {
		if (pf->ptp.tspll_lock_retries) {
			const char *src_str = "unknown";
			enum ice_clk_src clk_src;

			if (!ice_tspll_get_clk_src(&pf->hw, &clk_src))
				src_str = ice_tspll_clk_src_str(clk_src);
			dev_info(ice_pf_to_dev(pf),
				 "TimeSync PLL lock acquired with %s clock source after %u retries.\n",
				 src_str, pf->ptp.tspll_lock_retries);
		}
		WRITE_ONCE(pf->ptp.tspll_locked, true);
		pf->ptp.tspll_lock_retries = 0;
	}
	mutex_unlock(&pf->dplls.lock);
}

/**
 * ice_ptp_restart_after_link_fault - Restart the PHY after a parallel fault
 * @pf: Board private structure
 *
 * ice_ptp_link_fault() stops the PHY timestamping block of the port, and
 * leaves restarting it to the next link status event. If the fault was
 * handled with the link up and no link status event has followed within
 * ICE_PTP_LINK_FAULT_RESTART_DELAY_NS, the link is taken to have stayed up,
 * so restart the PHY here, as Tx and Rx timestamping would otherwise stay
 * disabled. A failed restart is retried by the next runs of the periodic
 * work, for up to ICE_PTP_LINK_FAULT_RESTART_TRIES attempts in total.
 *
 * The link state is only known from the link status events. If the link-down
 * event of the cycle comes later than the delay, the PHY is restarted on a
 * link which is down, and accepts Tx timestamp requests until that event
 * stops it again.
 *
 * Context: called from the periodic work; ice_ptp_port_phy_restart() takes
 * the port ps_lock.
 */
static void ice_ptp_restart_after_link_fault(struct ice_pf *pf)
{
	struct ice_ptp_port *port = &pf->ptp.port;
	u64 fault_ns = READ_ONCE(port->link_fault_ns);
	int err;

	if (!fault_ns ||
	    ktime_get_ns() - fault_ns < ICE_PTP_LINK_FAULT_RESTART_DELAY_NS)
		return;

	/* A link status event or a restart may have taken over meanwhile */
	if (READ_ONCE(port->link_fault_ns) != fault_ns ||
	    pf->ptp.state != ICE_PTP_READY || pf->hw.reset_ongoing ||
	    !ice_pf_state_is_nominal(pf))
		return;

	/* Do not clear the time of a fault handled since it was read */
	if (!READ_ONCE(port->link_up)) {
		cmpxchg64(&port->link_fault_ns, fault_ns, 0);
		return;
	}

	/* A successful restart clears link_fault_ns */
	err = ice_ptp_port_phy_restart(port);
	if (!err)
		return;

	/* A fault handled meanwhile starts the count over */
	if (READ_ONCE(port->link_fault_ns) != fault_ns)
		return;

	WRITE_ONCE(port->link_fault_tries, port->link_fault_tries + 1);
	if (port->link_fault_tries < ICE_PTP_LINK_FAULT_RESTART_TRIES ||
	    cmpxchg64(&port->link_fault_ns, fault_ns, 0) != fault_ns)
		return;

	dev_err(ice_pf_to_dev(pf),
		"Failed to restart PTP on port %u after a parallel fault, err %d; timestamping disabled until the PHY is next restarted\n",
		port->port_num, err);
}

/**
 * ice_ptp_recover_invalid_tx_tstamp - Recover the port after a late Tx timestamp
 * @pf: Board private structure
 *
 * When ice_ptp_tx_tstamp_recover() handles a late Tx timestamp, it disables Tx
 * timestamp requests on the port, marks the requests in flight stale and
 * marks recovery pending. Restart the PHY timestamping block of the port,
 * which resets the PHY timestamp memory and re-enables requests on success.
 *
 * Leave the recovery pending while the PF is being reset, suspended or is
 * otherwise not in its nominal state, which also keeps it from running in the
 * middle of a rebuild. The periodic work, queued again once the rebuild has
 * completed, retries it then.
 *
 * The recovery stays pending if the restart fails, so the next run of the
 * periodic work retries it, for up to ICE_PTP_TX_TSTAMP_RECOVERY_TRIES
 * attempts in total. After that, the recovery is no longer pending and Tx
 * timestamping stays disabled until the PHY is next restarted, by a link
 * status event or a rebuild of the clock owner. While the link is down, the
 * recovery is left to the next link-up.
 *
 * Context: called from the periodic work and from the recovery work;
 * ice_ptp_port_phy_restart() takes the port ps_lock.
 */
static void ice_ptp_recover_invalid_tx_tstamp(struct ice_pf *pf)
{
	struct ice_ptp_port *port = &pf->ptp.port;
	int err;

	if ((pf->hw.mac_type != ICE_MAC_GENERIC_3K_E825 &&
	     pf->hw.mac_type != ICE_MAC_E830) ||
	    !READ_ONCE(port->tx_tstamp_recovery_pending))
		return;

	/* Another PHY restart may have completed the recovery meanwhile */
	if (!READ_ONCE(port->tx_tstamp_recovery_pending) ||
	    pf->ptp.state != ICE_PTP_READY || pf->hw.reset_ongoing ||
	    !ice_pf_state_is_nominal(pf) || !READ_ONCE(port->link_up))
		return;

	dev_warn_ratelimited(ice_pf_to_dev(pf),
			     "Recovering invalid PTP Tx timestamp on port %u\n",
			     port->port_num);
	ice_trace(ptp_tx_recovery, pf, port->port_num, true,
		  READ_ONCE(port->link_up), 0,
		  ICE_PTP_TRACE_TX_IN_USE(ptp_tx_recovery, &port->tx), false);
	err = ice_ptp_port_phy_restart(port);
	if (!err) {
		ice_trace(ptp_tx_recovery, pf, port->port_num, false,
			  READ_ONCE(port->link_up), err, 0, false);
		return;
	}
	if (++port->tx_tstamp_recovery_tries <
	    ICE_PTP_TX_TSTAMP_RECOVERY_TRIES) {
		ice_trace(ptp_tx_recovery, pf, port->port_num, false,
			  READ_ONCE(port->link_up), err, 0, true);
		return;
	}

	/* Give up. Tx timestamping stays disabled until the next restart. */
	port->tx_tstamp_recovery_tries = 0;
	scoped_guard(spinlock_irqsave, &port->tx.lock)
		WRITE_ONCE(port->tx_tstamp_recovery_pending, false);
	ice_trace(ptp_tx_recovery, pf, port->port_num, false,
		  READ_ONCE(port->link_up), err, 0, false);
	dev_err(ice_pf_to_dev(pf),
		"Failed to recover invalid PTP Tx timestamp on port %u, err %d; Tx timestamps disabled until the PHY is next restarted\n",
		port->port_num, err);
}

/**
 * ice_ptp_tx_tstamp_recovery_work - Recover the port after a late Tx timestamp
 * @work: the tx_tstamp_recovery_work of the PF owning the port
 *
 * Scheduled by ice_ptp_tx_tstamp_recover() as soon as a late Tx timestamp is
 * detected. Only performs the recovery, and does not requeue itself, unlike
 * the periodic work, which is stopped while the PF is reset or suspended.
 */
static void ice_ptp_tx_tstamp_recovery_work(struct kthread_work *work)
{
	struct ice_ptp *ptp = container_of(work, struct ice_ptp,
					   tx_tstamp_recovery_work);

	ice_ptp_recover_invalid_tx_tstamp(container_of(ptp, struct ice_pf,
						       ptp));
}

static void ice_ptp_periodic_work(struct kthread_work *work)
{
	struct ice_ptp *ptp = container_of(work, struct ice_ptp, work.work);
	struct ice_pf *pf = container_of(ptp, struct ice_pf, ptp);
	int err;

	if (READ_ONCE(pf->ptp.state) != ICE_PTP_READY)
		return;

	ice_ptp_tspll_monitor(pf);

	err = ice_ptp_update_cached_phctime(pf);

	ice_ptp_restart_after_link_fault(pf);
	ice_ptp_recover_invalid_tx_tstamp(pf);

	ice_ptp_maybe_trigger_tx_interrupt(pf);

	/* A hung low latency interface has no completion chain to notice it
	 * on an E810 which reads through the low latency interface without
	 * the completion interrupt. Check it once per cycle, so that the
	 * PF reset is requested after ICE_PTP_LL_PROXY_STUCK_RUNS cycles.
	 */
	if (pf->hw.mac_type == ICE_MAC_E810 &&
	    pf->hw.dev_caps.ts_dev_info.ts_ll_read &&
	    !pf->hw.dev_caps.ts_dev_info.ts_ll_int_read &&
	    !READ_ONCE(pf->hw.reset_ongoing)) {
		struct ice_e810_params *params = &pf->hw.ptp.phy.e810;
		unsigned long flags;
		bool in_progress, exec;

		spin_lock_irqsave(&params->atqbal_wq.lock, flags);
		in_progress = params->atqbal_flags & ATQBAL_FLAGS_INTR_IN_PROGRESS;
		exec = rd32(&pf->hw, REG_LL_PROXY_H) & REG_LL_PROXY_H_EXEC;
		spin_unlock_irqrestore(&params->atqbal_wq.lock, flags);

		ice_ptp_check_ll_proxy_stuck(pf, exec, in_progress);
	}

	/* Run twice a second, or retry soon if another thread was busy
	 * updating the Rx rings. Other errors, such as a missing control PF,
	 * do not clear up on their own and must not turn the periodic worker
	 * into a busy loop.
	 */
	kthread_queue_delayed_work(ptp->kworker, &ptp->work,
				   msecs_to_jiffies(err == -EAGAIN ? 10 : 500));
}

/**
 * ice_ptp_queue_work - Queue PTP periodic work for a PF
 * @pf: Board private structure
 *
 * Helper function to queue PTP periodic work after VSI rebuild completes.
 * This ensures that PTP work only runs when VSI structures are ready.
 *
 * Context: Acquires pf->ptp.state_lock, so that ice_ptp_release() cannot
 * destroy the kworker between the state check and the queueing.
 */
void ice_ptp_queue_work(struct ice_pf *pf)
{
	if (!test_bit(ICE_FLAG_PTP_SUPPORTED, pf->flags))
		return;

	guard(mutex)(&pf->ptp.state_lock);
	if (pf->ptp.state == ICE_PTP_READY)
		kthread_queue_delayed_work(pf->ptp.kworker, &pf->ptp.work, 0);
}

static void __ice_ptp_prepare_for_reset(struct ice_pf *pf,
					enum ice_reset_req reset_type);
static void __ice_ptp_rebuild(struct ice_pf *pf,
			      enum ice_reset_req reset_type);

#define ICE_PTP_PEER_PREP_RETRIES	100

/**
 * ice_ptp_prepare_rebuild_sec - Prepare second NAC for PTP reset or rebuild
 * @pf: Board private structure
 * @rebuild: rebuild if true, prepare if false
 * @reset_type: the reset type being performed
 *
 * Context: Called with the state lock of @pf, the clock owner, held.
 * Acquires the state lock of each secondary PF under it to rebuild it, and
 * only tries to acquire it to prepare it, waiting briefly for a bounded
 * PHC operation which holds it; a peer outside READY prepares itself as
 * part of its own reset or rebuild.
 */
static void ice_ptp_prepare_rebuild_sec(struct ice_pf *pf, bool rebuild,
					enum ice_reset_req reset_type)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp_port *port;
	int srcu_idx;

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		struct ice_pf *peer_pf = ptp_port_to_pf(port);

		if (!kref_get_unless_zero(&port->ref))
			continue;

		if (!ice_is_primary(&peer_pf->hw)) {
			if (rebuild) {
				/* TODO: When implementing rebuild=true:
				 * 1. Ensure secondary PFs' VSIs are rebuilt
				 * 2. Call ice_ptp_queue_work(peer_pf) after VSI rebuild
				 */
				mutex_lock_nested(&peer_pf->ptp.state_lock,
						  SINGLE_DEPTH_NESTING);
				__ice_ptp_rebuild(peer_pf, reset_type);
				mutex_unlock(&peer_pf->ptp.state_lock);
			} else {
				unsigned int tries = 0;

				/* A peer outside READY prepares itself as
				 * part of its own reset or rebuild. The
				 * state lock is otherwise held only for
				 * bounded PHC and link reconfiguration
				 * operations, so wait for one rather than
				 * leaving a READY peer timestamping against
				 * a source clock which stops below.
				 */
				for (;;) {
					if (mutex_trylock(&peer_pf->ptp.state_lock)) {
						__ice_ptp_prepare_for_reset(peer_pf,
									    reset_type);
						mutex_unlock(&peer_pf->ptp.state_lock);
						break;
					}
					if (READ_ONCE(peer_pf->ptp.state) != ICE_PTP_READY)
						break;
					if (tries++ >= ICE_PTP_PEER_PREP_RETRIES) {
						dev_warn(ice_pf_to_dev(pf), "Failed to prepare PTP of PF %u for the reset; its timestamps may be lost\n",
							 peer_pf->hw.pf_id);
						break;
					}
					usleep_range(1000, 2000);
				}
			}
		}

		kref_put(&port->ref, ice_ptp_release_port_srcu);
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);
}

/**
 * __ice_ptp_prepare_for_reset - Prepare PTP for reset
 * @pf: Board private structure
 * @reset_type: the reset type being performed
 *
 * A PF reset only stops the timestamping of this PF. If PTP is already
 * RESETTING after only that, because the PF reset or the rebuild after a
 * reset failed, complete the preparation for any other reset, which also
 * stops the periodic outputs and the source timer.
 *
 * Context: must hold pf->ptp.state_lock.
 */
static void __ice_ptp_prepare_for_reset(struct ice_pf *pf,
					enum ice_reset_req reset_type)
{
	struct ice_ptp *ptp = &pf->ptp;
	struct ice_hw *hw = &pf->hw;
	u8 src_tmr;

	lockdep_assert_held(&ptp->state_lock);

	if (ptp->state == ICE_PTP_READY) {
		WRITE_ONCE(ptp->state, ICE_PTP_RESETTING);

		/* Disable timestamping for both Tx and Rx */
		ice_ptp_disable_timestamp_mode(pf);

		kthread_cancel_delayed_work_sync(&ptp->work);
		kthread_cancel_work_sync(&ptp->tx_tstamp_recovery_work);

		if (hw->mac_type == ICE_MAC_GENERIC)
			kthread_cancel_delayed_work_sync(&ptp->port.ov_work);

		ptp->global_prep_pending = true;
	} else if (ptp->state != ICE_PTP_RESETTING ||
		   !ptp->global_prep_pending) {
		return;
	}

	if (reset_type == ICE_RESET_PFR)
		return;

	ptp->global_prep_pending = false;

	if (ice_pf_src_tmr_owned(pf) && hw->mac_type == ICE_MAC_GENERIC_3K_E825)
		ice_ptp_prepare_rebuild_sec(pf, false, reset_type);

	/* The clock owner may process this port's tracker under its
	 * phy_ts_lock, see ice_ptp_tx_tstamp_owner(). Detach it under the
	 * same lock.
	 */
	scoped_guard(mutex, &pf->ptp.port.phy_ts_lock)
		ice_ptp_release_tx_tracker(pf, &pf->ptp.port.tx);

	/* Disable periodic outputs */
	ice_ptp_disable_all_perout(pf, false);

	src_tmr = ice_get_ptp_src_clock_index(&pf->hw);

	/* Disable source clock */
	wr32(&pf->hw, GLTSYN_ENA(src_tmr), (u32)~GLTSYN_ENA_TSYN_ENA_M);

	if (ice_pf_src_tmr_owned(pf))
		ptp->src_tmr_stopped = true;
}

/**
 * ice_ptp_prepare_for_reset - Prepare PTP for reset
 * @pf: Board private structure
 * @reset_type: the reset type being performed
 *
 * Context: Acquires pf->ptp.state_lock, so that the PTP state does not
 * change while ice_ptp_release() tears PTP down. On an E825 clock owner, for
 * resets other than a PF reset, also tries to acquire the state lock of each
 * secondary PF under it, see ice_ptp_prepare_rebuild_sec(). Waits for no
 * lock which another PF holds across its rebuild, as a PF which still has to
 * prepare must not wait for the rebuild of another PF: the clock owner may
 * have turned the source timer back on by then. On E825, disabling the
 * periodic outputs takes the adapter-wide adapter->cgu_r9_lock, which is
 * only held across CGU accesses.
 */
void ice_ptp_prepare_for_reset(struct ice_pf *pf, enum ice_reset_req reset_type)
{
	guard(mutex)(&pf->ptp.state_lock);
	__ice_ptp_prepare_for_reset(pf, reset_type);
}

/**
 * ice_ptp_init_tspll - Initialize the TSPLL and turn the CGU 1PPS output off
 * @pf: Board private structure
 *
 * On E825, the TSPLL configuration preserves the 1PPS output enable of the
 * CGU. A failed disable during a reset or on release can leave it set, with
 * no periodic output request to account for it. Turn it off, the periodic
 * outputs which are still configured are enabled again afterwards. Do so
 * also when the TSPLL is configured but fails to lock, as the CGU was
 * reachable then, and the caller fails. A failure to turn the output off
 * is only reported, and does not fail the TSPLL initialization.
 *
 * Return: 0 on success, negative error code from ice_tspll_init()
 * otherwise.
 */
static int ice_ptp_init_tspll(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;
	int err, pps_err;

	guard(mutex)(&pf->adapter->cgu_r9_lock);

	err = ice_tspll_init(hw);
	if ((err && err != -EAGAIN) || hw->mac_type != ICE_MAC_GENERIC_3K_E825)
		return err;

	pps_err = ice_tspll_cfg_pps_out_e825c(hw, false);
	if (pps_err)
		dev_warn(ice_pf_to_dev(pf),
			 "Failed to disable the CGU 1PPS output, err %d\n",
			 pps_err);

	return err;
}

/**
 * ice_ptp_init_phc_locked - Initialize the PHC with no PHY timer start running
 * @pf: Board private structure of the clock owner
 *
 * On E825, the PHC initialization soft-resets every port, which must not
 * overlap a PHY timer start of the same port by the PF owning it, see
 * ice_ptp_port_phy_restart(). Hold the phy_ts_lock of every port meanwhile,
 * with a reference to the port, so that it is not unlinked.
 *
 * Context: must hold pf->ptp.state_lock.
 * Return: the result of ice_ptp_init_phc().
 */
static int ice_ptp_init_phc_locked(struct ice_pf *pf)
{
	/* An E825 adapter has 8 PFs, on one NAC or split over two */
	struct ice_ptp_port *held[ICE_MAX_PORT_PER_PCI_DEV];
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp_port *port;
	unsigned int n = 0;
	int srcu_idx, err;

	lockdep_assert_held(&pf->ptp.state_lock);

	if (pf->hw.mac_type != ICE_MAC_GENERIC_3K_E825)
		return ice_ptp_init_phc(&pf->hw);

	srcu_idx = srcu_read_lock(&ports->srcu);
	list_for_each_entry_srcu(port, &ports->list, list_node,
				 srcu_read_lock_held(&ports->srcu)) {
		if (n == ARRAY_SIZE(held) || !kref_get_unless_zero(&port->ref))
			continue;

		mutex_lock_nest_lock(&port->phy_ts_lock, &pf->ptp.state_lock);
		held[n++] = port;
	}
	srcu_read_unlock(&ports->srcu, srcu_idx);

	err = ice_ptp_init_phc(&pf->hw);

	while (n--) {
		mutex_unlock(&held[n]->phy_ts_lock);
		kref_put(&held[n]->ref, ice_ptp_release_port_srcu);
	}

	return err;
}

/**
 * ice_ptp_rebuild_owner - Initialize PTP clock owner after reset
 * @pf: Board private structure
 *
 * Companion function for ice_ptp_rebuild() which handles tasks that only the
 * PTP clock owner instance should perform.
 */
static int ice_ptp_rebuild_owner(struct ice_pf *pf)
{
	struct ice_ptp *ptp = &pf->ptp;
	struct ice_hw *hw = &pf->hw;
	struct timespec64 ts;
	u64 phc_time, mono_ns;
	int err;

	err = ice_ptp_init_phc_locked(pf);
	if (err)
		return err;

	err = ice_ptp_init_tspll(pf);
	if (err)
		return err;
	/* Rebuild reinitialized TSPLL, so reset monitor retry state. */
	WRITE_ONCE(ptp->tspll_locked, true);
	ptp->tspll_lock_retries = 0;

	mutex_lock(ice_hw_to_ptp_lock(hw));

	/* Write the increment time value to PHY and LAN */
	err = ice_ptp_write_incval(hw, ice_base_incval(pf));
	if (err)
		goto err_unlock;

	/* Write the initial Time value to PHY and LAN using the latest PHC
	 * time sampled while the clock was running, and the time elapsed
	 * since then, as if the clock had kept running.
	 */
	scoped_guard(spinlock, &ptp->phc_sample_lock) {
		phc_time = ptp->phc_sample_time;
		mono_ns = ptp->phc_sample_mono_ns;
	}
	if (phc_time)
		ts = ns_to_timespec64(phc_time + ktime_get_ns() - mono_ns);
	else
		ts = ktime_to_timespec64(ktime_get_real());

	err = ice_ptp_write_init(pf, &ts);
	if (err)
		goto err_unlock;

	/* Release the global hardware lock */
	mutex_unlock(ice_hw_to_ptp_lock(hw));

	/* Flush software tracking of any outstanding timestamps since we're
	 * about to flush the PHY timestamp block.
	 */
	ice_ptp_flush_all_tx_tracker(pf, false);

	/* Enable quad interrupts */
	err = ice_ptp_cfg_phy_interrupt(pf, true, 1);
	if (err)
		return err;

	ice_ptp_restart_all_phy(pf);

	/* Re-enable all periodic outputs and external timestamp events */
	ice_ptp_enable_all_perout(pf);
	ice_ptp_enable_all_extts(pf);

	return 0;

err_unlock:
	mutex_unlock(ice_hw_to_ptp_lock(hw));
	return err;
}

/**
 * __ice_ptp_rebuild - Initialize PTP hardware clock support after reset
 * @pf: Board private structure
 * @reset_type: the reset type being performed
 *
 * Context: must hold pf->ptp.state_lock.
 */
static void __ice_ptp_rebuild(struct ice_pf *pf,
			      enum ice_reset_req reset_type)
{
	struct ice_ptp *ptp = &pf->ptp;
	int err;

	lockdep_assert_held(&ptp->state_lock);

	if (ptp->state == ICE_PTP_UNINIT) {
		dev_dbg(ice_pf_to_dev(pf), "PTP was not initialized, skipping rebuild\n");
		return;
	}

	if (ptp->state != ICE_PTP_READY && ptp->state != ICE_PTP_RESETTING) {
		err = -EINVAL;
		dev_err(ice_pf_to_dev(pf), "PTP was not initialized\n");
		goto err;
	}

	/* Also completes a preparation done only for a PF reset */
	__ice_ptp_prepare_for_reset(pf, reset_type);

	/* The reset is complete, any low latency request in flight is lost */
	ice_ptp_abort_ll_ts_req(pf);

	/* The preparation released the Tx tracker of this PF for any reset
	 * other than a PF reset and nothing allocated it again, so Tx
	 * timestamps would silently stay broken after the rebuild
	 * completed. Allocate it now that the hardware is back, before the
	 * clock owner reprograms the timestamp state and services the
	 * trackers.
	 */
	if (!pf->ptp.port.tx.init) {
		if (pf->hw.mac_type == ICE_MAC_GENERIC)
			err = ice_ptp_init_tx_e82x(pf, &pf->ptp.port.tx,
						   ptp->port.port_num);
		else
			err = ice_ptp_init_tx(pf, &pf->ptp.port.tx,
					      ptp->port.port_num);
		if (err)
			goto err;
	}

	/* A PF reset rebuild after a failed full reset still finds the
	 * source clock stopped by the earlier global preparation, and must
	 * reprogram it despite the PF reset type.
	 */
	if (ice_pf_src_tmr_owned(pf) &&
	    (reset_type != ICE_RESET_PFR || ptp->src_tmr_stopped)) {
		err = ice_ptp_rebuild_owner(pf);
		if (err)
			goto err;
		ptp->src_tmr_stopped = false;
	}

	ice_ptp_restart_tx_drain(&ptp->port.tx);
	WRITE_ONCE(ptp->perout_disable_failed, false);

	ptp->global_prep_pending = false;

	/* The clock owner processes the Tx timestamps of all ports on E825,
	 * and only resumes once its reset has completed, while the other PFs
	 * may already request timestamps again. Those which have waited too
	 * long by then complete late, so have them discarded then, rather
	 * than taken for an out of sync PHY timestamp block. An E830 PF keeps
	 * the requests made before a PF reset, which complete late as well.
	 */
	if (pf->hw.mac_type == ICE_MAC_E830 ||
	    (pf->hw.mac_type == ICE_MAC_GENERIC_3K_E825 &&
	     ptp->tx_interrupt_mode == ICE_PTP_TX_INTERRUPT_ALL))
		WRITE_ONCE(ptp->tx_tstamp_resume_stale, true);

	/* Publish tx_tstamp_resume_stale to ice_ptp_process_ts() */
	smp_store_release(&ptp->state, ICE_PTP_READY);

	dev_info(ice_pf_to_dev(pf), "PTP reset successful\n");
	return;

err:
	WRITE_ONCE(ptp->state, ICE_PTP_ERROR);

	/* Nothing processes Tx timestamps in ERROR, drop the accepted ones */
	ice_ptp_flush_serviced_tx_trackers(pf, false);

	ice_ptp_report_perout_disable(pf);
	dev_err(ice_pf_to_dev(pf), "PTP reset failed %d\n", err);
}

/**
 * ice_ptp_rebuild - Initialize PTP hardware clock support after reset
 * @pf: Board private structure
 * @reset_type: the reset type being performed
 *
 * Context: Acquires pf->ptp.state_lock for the whole rebuild, which
 * ice_ptp_release() and ice_ptp_init() also hold while they change the
 * state, so that neither runs in the middle of the rebuild, and a rebuild
 * after the release sees PTP uninitialized.
 */
void ice_ptp_rebuild(struct ice_pf *pf, enum ice_reset_req reset_type)
{
	guard(mutex)(&pf->ptp.state_lock);
	__ice_ptp_rebuild(pf, reset_type);
}

/**
 * ice_ptp_reset_failed - Release Tx timestamps after a failed device reset
 * @pf: Board private structure
 *
 * Called when a device reset or the rebuild after it fails. If the failure
 * happened after ice_ptp_rebuild() set PTP READY, the timestamp mode is not
 * restored and the periodic work is not queued, so nothing services the Tx
 * trackers. Move PTP back to ICE_PTP_RESETTING in that case, as the reset
 * did not complete. In ICE_PTP_RESETTING, Tx timestamps are neither
 * processed nor accepted, so release the SKBs of the outstanding requests. A
 * later successful rebuild can still bring PTP back to READY. The hardware
 * may not be usable, so keep the timestamp slots reserved until then.
 *
 * Context: Acquires pf->ptp.state_lock.
 */
void ice_ptp_reset_failed(struct ice_pf *pf)
{
	guard(mutex)(&pf->ptp.state_lock);

	ice_ptp_report_perout_disable(pf);

	/* PFR only stops this PF's timestamping, the clock is left running */
	if (READ_ONCE(pf->ptp.state) == ICE_PTP_READY)
		__ice_ptp_prepare_for_reset(pf, ICE_RESET_PFR);

	if (READ_ONCE(pf->ptp.state) != ICE_PTP_RESETTING)
		return;

	/* Wait for a Tx timestamp processor which may still have seen READY,
	 * so that it does not release a slot the SKB drop retains.
	 */
	synchronize_irq(pf->oicr_irq.virq);

	ice_ptp_flush_serviced_tx_trackers(pf, true);
}

static void ice_ptp_setup_adapter(struct ice_pf *pf)
{
	guard(rwsem_write)(&pf->adapter->ctrl_pf_lock);

	rcu_assign_pointer(pf->adapter->ctrl_pf, pf);
}

static void ice_ptp_cleanup_adapter(struct ice_pf *pf)
{
	bool synchronize = false;

	scoped_guard(rwsem_write, &pf->adapter->ctrl_pf_lock) {
		/* Zero out adapter->ctrl_pf pointer when the ctrl_pf itself
		 * is being removed to prevent any secondary PFs from accessing
		 * it after it is deleted.
		 */
		if (ice_get_ctrl_pf(pf) == pf) {
			rcu_assign_pointer(pf->adapter->ctrl_pf, NULL);
			synchronize = true;
		}
	}

	if (synchronize)
		synchronize_rcu();
}

static int ice_ptp_setup_pf(struct ice_pf *pf)
{
	struct ice_ptp *ptp = &pf->ptp;
	struct ice_ptp *ctrl_ptp;

	guard(rwsem_read)(&pf->adapter->ctrl_pf_lock);

	ctrl_ptp = ice_get_ctrl_ptp(pf);
	if (!ctrl_ptp) {
		dev_info(ice_pf_to_dev(pf),
			 "PTP unavailable: no controlling PF\n");
		return -EOPNOTSUPP;
	}

	if (pf->hw.mac_type == ICE_MAC_UNKNOWN)
		return -ENODEV;

	INIT_LIST_HEAD(&ptp->port.list_node);
	kref_init(&ptp->port.ref);

	spin_lock(&pf->adapter->ports.lock);
	list_add_rcu(&ptp->port.list_node, &pf->adapter->ports.list);
	spin_unlock(&pf->adapter->ports.lock);

	/* Seed the per-PHY Tx reference clock usage map for this port.
	 * Only meaningful on E825 (other MAC types don't expose tx-clk
	 * selection). No locking is needed because this runs during
	 * ice_ptp_init() before pf->dplls.lock exists and before any
	 * link event or DPLL callback can observe the map.
	 */
	if (pf->hw.mac_type == ICE_MAC_GENERIC_3K_E825) {
		u8 port_num, phy;

		port_num = ptp->port.port_num;
		phy = port_num / pf->hw.ptp.ports_per_phy;
		set_bit(port_num,
			&ctrl_ptp->tx_refclks[phy][pf->ptp.port.tx_clk]);
	}

	return 0;
}

static void ice_ptp_cleanup_pf(struct ice_pf *pf)
{
	struct ice_port_list *ports = &pf->adapter->ports;
	struct ice_ptp *ptp = &pf->ptp;
	struct kref *ref;

	if (pf->hw.mac_type == ICE_MAC_UNKNOWN)
		return;

	spin_lock(&ports->lock);
	list_del_rcu(&ptp->port.list_node);
	spin_unlock(&ports->lock);

	ref = &ptp->port.ref;
	kref_put(ref, ice_ptp_release_port_srcu);

	wait_var_event(ref, !kref_read(ref));

	synchronize_srcu(&ports->srcu);
}

/**
 * ice_ptp_clock_index - Get the PTP clock index for this device
 * @pf: Board private structure
 *
 * Returns: the PTP clock index associated with this PF, or -1 if no PTP clock
 * is associated.
 */
int ice_ptp_clock_index(struct ice_pf *pf)
{
	struct ice_ptp *ctrl_ptp;
	struct ptp_clock *clock;

	guard(rcu)();

	ctrl_ptp = ice_get_ctrl_ptp(pf);
	if (!ctrl_ptp)
		return -1;

	clock = smp_load_acquire(&ctrl_ptp->clock);

	return clock ? ptp_clock_index(clock) : -1;
}

/**
 * ice_ptp_init_owner - Initialize PTP_1588_CLOCK device
 * @pf: Board private structure
 *
 * Setup and initialize a PTP clock device that represents the device hardware
 * clock. Save the clock index for other functions connected to the same
 * hardware resource.
 */
static int ice_ptp_init_owner(struct ice_pf *pf)
{
	struct ice_hw *hw = &pf->hw;
	struct timespec64 ts;
	int err;

	/* The source clock is programmed fresh below */
	pf->ptp.src_tmr_stopped = false;

	err = ice_ptp_init_phc_locked(pf);
	if (err) {
		dev_err(ice_pf_to_dev(pf), "Failed to initialize PHC, err %d\n",
			err);
		return err;
	}

	err = ice_ptp_init_tspll(pf);
	if (err) {
		dev_err(ice_pf_to_dev(pf), "Failed to initialize CGU, status %d\n",
			err);
		return err;
	}

	mutex_lock(ice_hw_to_ptp_lock(hw));

	/* Write the increment time value to PHY and LAN */
	err = ice_ptp_write_incval(hw, ice_base_incval(pf));
	if (err)
		goto err_unlock;

	ts = ktime_to_timespec64(ktime_get_real());
	/* Write the initial Time value to PHY and LAN */
	err = ice_ptp_write_init(pf, &ts);
	if (err)
		goto err_unlock;

	/* Release the global hardware lock */
	mutex_unlock(ice_hw_to_ptp_lock(hw));

	/* Configure PHY interrupt settings */
	err = ice_ptp_cfg_phy_interrupt(pf, true, 1);
	if (err)
		goto err_exit;

	/* Ensure we have a clock device */
	err = ice_ptp_create_clock(pf);
	if (err)
		goto err_clk;

	return 0;
err_clk:
	WRITE_ONCE(pf->ptp.clock, NULL);
err_exit:
	return err;

err_unlock:
	mutex_unlock(ice_hw_to_ptp_lock(hw));
	return err;
}

/**
 * ice_ptp_init_work - Initialize PTP work threads
 * @pf: Board private structure
 * @ptp: PF PTP structure
 *
 * Allocate the kworker and initialize the periodic work function. The
 * periodic work is not queued here. ice_ptp_init() queues it once the PTP
 * state is set to ICE_PTP_READY, but PHC operations may queue it through
 * ice_ptp_reset_cached_phctime() as soon as the clock is registered, while
 * the state is still ICE_PTP_INITIALIZING. The work does nothing unless PTP
 * is READY.
 */
static int ice_ptp_init_work(struct ice_pf *pf, struct ice_ptp *ptp)
{
	struct kthread_worker *kworker;

	/* Initialize work functions */
	kthread_init_delayed_work(&ptp->work, ice_ptp_periodic_work);
	kthread_init_work(&ptp->tx_tstamp_recovery_work,
			  ice_ptp_tx_tstamp_recovery_work);

	/* Allocate a kworker for handling work required for the ports
	 * connected to the PTP hardware clock.
	 */
	kworker = kthread_run_worker(0, "ice-ptp-%s",
					dev_name(ice_pf_to_dev(pf)));
	if (IS_ERR(kworker))
		return PTR_ERR(kworker);

	ptp->kworker = kworker;

	return 0;
}

/**
 * ice_ptp_deinit_work - Stop the periodic work and destroy the PTP kworker
 * @ptp: PF PTP structure
 *
 * Call only once the PTP clock is unregistered, or was never registered, as
 * PHC operations may queue the periodic work through
 * ice_ptp_reset_cached_phctime() until then.
 */
static void ice_ptp_deinit_work(struct ice_ptp *ptp)
{
	if (!ptp->kworker)
		return;

	kthread_cancel_delayed_work_sync(&ptp->work);
	kthread_cancel_work_sync(&ptp->tx_tstamp_recovery_work);
	kthread_destroy_worker(ptp->kworker);
	ptp->kworker = NULL;
}

/**
 * ice_ptp_init_port - Initialize PTP port structure
 * @pf: Board private structure
 * @ptp_port: PTP port structure
 *
 * Return: 0 on success, -ENODEV on invalid MAC type, -ENOMEM on failed alloc.
 */
static int ice_ptp_init_port(struct ice_pf *pf, struct ice_ptp_port *ptp_port)
{
	struct ice_hw *hw = &pf->hw;

	switch (hw->mac_type) {
	case ICE_MAC_E810:
	case ICE_MAC_E830:
	case ICE_MAC_GENERIC_3K_E825:
		return ice_ptp_init_tx(pf, &ptp_port->tx, ptp_port->port_num);
	case ICE_MAC_GENERIC:
		kthread_init_delayed_work(&ptp_port->ov_work,
					  ice_ptp_wait_for_offsets);
		return ice_ptp_init_tx_e82x(pf, &ptp_port->tx,
					    ptp_port->port_num);
	default:
		return -ENODEV;
	}
}

/**
 * ice_ptp_init_tx_interrupt_mode - Initialize device Tx interrupt mode
 * @pf: Board private structure
 *
 * Initialize the Tx timestamp interrupt mode for this device. For most device
 * types, each PF processes the interrupt and manages its own timestamps. For
 * E822-based devices, only the clock owner processes the timestamps. Other
 * PFs disable the interrupt and do not process their own timestamps.
 */
static void ice_ptp_init_tx_interrupt_mode(struct ice_pf *pf)
{
	switch (pf->hw.mac_type) {
	case ICE_MAC_GENERIC:
	case ICE_MAC_GENERIC_3K_E825:
		/* E82x hardware has the clock owner process timestamps for
		 * all ports.
		 */
		if (ice_pf_src_tmr_owned(pf))
			pf->ptp.tx_interrupt_mode = ICE_PTP_TX_INTERRUPT_ALL;
		else
			pf->ptp.tx_interrupt_mode = ICE_PTP_TX_INTERRUPT_NONE;
		break;
	default:
		/* other PHY types handle their own Tx interrupt */
		pf->ptp.tx_interrupt_mode = ICE_PTP_TX_INTERRUPT_SELF;
	}
}

/**
 * ice_ptp_unregister_clock - Unregister the PTP clock and disable its outputs
 * @pf: Board private structure
 *
 * Disable the periodic outputs only once the clock is unregistered. Until
 * then, a PEROUT request or a time adjustment through the PHC can re-enable
 * them, also while PTP is RESETTING or in ERROR.
 *
 * The PTP core disables the EXTTS channels on unregister, but leaves the pin
 * assignments alone. struct ice_pf survives a devlink reload, so forget the
 * periodic output requests, which the next clock would otherwise re-enable on
 * its first time adjustment, and all pin assignments, which it would
 * otherwise report.
 *
 * Return: true if a clock was registered.
 */
static bool ice_ptp_unregister_clock(struct ice_pf *pf)
{
	struct ice_ptp *ptp = &pf->ptp;

	if (!ptp->clock)
		return false;

	ptp_clock_unregister(ptp->clock);
	WRITE_ONCE(ptp->clock, NULL);

	ice_ptp_disable_all_perout(pf, true);

	memset(ptp->perout_rqs, 0, sizeof(ptp->perout_rqs));
	for (unsigned int i = 0; i < ptp->info.n_pins; i++) {
		ptp->pin_desc[i].func = PTP_PF_NONE;
		ptp->pin_desc[i].chan = 0;
	}

	return true;
}

/**
 * ice_ptp_init - Initialize PTP hardware clock support
 * @pf: Board private structure
 *
 * Set up the device for interacting with the PTP hardware clock for all
 * functions, both the function that owns the clock hardware, and the
 * functions connected to the clock hardware.
 *
 * The clock owner will allocate and register a ptp_clock with the
 * PTP_1588_CLOCK infrastructure. All functions allocate a kthread and work
 * items used for asynchronous work such as Tx timestamps and periodic work.
 */
void ice_ptp_init(struct ice_pf *pf)
{
	struct ice_ptp *ptp = &pf->ptp;
	struct ice_hw *hw = &pf->hw;
	int err;

	/* The service task is already running, and may be handling a reset,
	 * for instance one signalled by the firmware or another PF. Keep
	 * ice_ptp_rebuild() from running, and changing the state, while PTP is
	 * initialized. Nothing taken below takes the state lock, and the
	 * periodic work, which reset preparation cancels under it, does not
	 * take it either.
	 */
	mutex_lock(&ptp->state_lock);

	WRITE_ONCE(ptp->state, ICE_PTP_INITIALIZING);

	/* struct ice_pf survives a devlink reload. Do not report a failure
	 * recorded by the previous instance, nor restore the PHC from its
	 * sample.
	 */
	WRITE_ONCE(ptp->perout_disable_failed, false);
	scoped_guard(spinlock, &ptp->phc_sample_lock) {
		ptp->phc_sample_time = 0;
		ptp->phc_sample_mono_ns = 0;
	}

	if (hw->lane_num < 0) {
		err = hw->lane_num;
		goto err_exit;
	}
	ptp->port.port_num = hw->lane_num;

	ptp->tspll_locked = true;
	ice_ptp_init_hw(hw);

	ice_ptp_init_tx_interrupt_mode(pf);

	/* PHC operations may queue the periodic work as soon as the clock is
	 * registered, so create the kworker first.
	 */
	err = ice_ptp_init_work(pf, ptp);
	if (err)
		goto err_exit;

	/* If this function owns the clock hardware, it must allocate and
	 * configure the PTP clock device to represent it.
	 */
	if (ice_pf_src_tmr_owned(pf)) {
		err = ice_ptp_init_owner(pf);
		if (err)
			goto err_release_clock;

		/* Publish the control PF only once the source clock has
		 * been programmed. Secondary PFs take a published
		 * control PF as permission to read and command the
		 * timesync registers, and must not sample GLTSYN_TIME
		 * before the initial time or load GLTSYN_INCVAL before
		 * ice_ptp_write_incval() have landed.
		 */
		ice_ptp_setup_adapter(pf);
	}

	ptp->port.tx_clk = ICE_REF_CLK_ENET;
	ptp->port.tx_clk_req = ICE_REF_CLK_ENET;
	if (hw->mac_type == ICE_MAC_GENERIC_3K_E825) {
		enum ice_e825c_ref_clk tx_ref_clk;

		err = ice_get_serdes_ref_sel_e825c(hw, ptp->port.port_num,
						   &tx_ref_clk);
		if (!err) {
			ptp->port.tx_clk = tx_ref_clk;
			ptp->port.tx_clk_req = tx_ref_clk;
		}
	}

	/* Initialize the locks, work items and Tx tracker of the port
	 * before ice_ptp_setup_pf() publishes it to the clock owner, so
	 * that an owner restarting the PHYs of all ports can never reach
	 * a port whose locks are not initialized yet.
	 */
	err = ice_ptp_init_port(pf, &ptp->port);
	if (err)
		goto err_release_clock;

	err = ice_ptp_setup_pf(pf);
	if (err)
		goto err_setup_pf;

	/* Seed the cached PTP link state from the current PHY link status
	 * before restarting the PHY timestamping block. On a fresh load
	 * the port structure is zeroed (link_up == false); if the link is
	 * already up at probe (for example after a PXE boot or a kexec)
	 * no link-change edge will follow, and ice_ptp_link_change() is
	 * edge-driven, so the flag would stay stale. Seeding it here also
	 * lets ice_ptp_port_phy_restart() make the correct start/stop
	 * decision instead of stopping the PHY timer on an already-up
	 * link.
	 */
	if (pf->hw.port_info)
		WRITE_ONCE(ptp->port.link_up,
			   !!(pf->hw.port_info->phy.link_info.link_info &
			      ICE_AQ_LINK_UP));

	if (ice_pf_src_tmr_owned(pf)) {
		/* Restart the PHY timestamping block of this port and of
		 * every other port on the adapter, the same way
		 * ice_ptp_rebuild_owner() does, to restore the ports of
		 * PFs which stayed up while this PF became the clock
		 * owner. The sweep skips a port without link, so take
		 * this one down when its link is off; a link event will
		 * not come for it before the link is back.
		 */
		ice_ptp_restart_all_phy(pf);
		if (!ptp->port.link_up)
			ice_ptp_port_phy_restart(&ptp->port);
	} else {
		/* Only the PF which owns the source clock may command
		 * the PHYs of the other ports; a secondary PF must not
		 * disturb the timestamping of the clock owner. Take
		 * this PF's own port down, which also stops the block
		 * of a port without link.
		 */
		ice_ptp_port_phy_restart(&ptp->port);
	}

	/* Configure initial Tx interrupt settings */
	ice_ptp_cfg_tx_interrupt(pf);

	WRITE_ONCE(ptp->state, ICE_PTP_READY);

	/* Start periodic work now that the state is READY */
	kthread_queue_delayed_work(ptp->kworker, &ptp->work, 0);

	mutex_unlock(&ptp->state_lock);
	dev_info(ice_pf_to_dev(pf), "PTP init successful\n");
	return;

err_setup_pf:
	/* ice_ptp_setup_pf() failed before publishing the port, so
	 * ice_ptp_cleanup_pf() must not run; release what
	 * ice_ptp_init_port() allocated.
	 */
	ice_ptp_release_tx_tracker(pf, &ptp->port.tx);
	goto err_release_clock;

err_after_unlock:
	ice_ptp_cleanup_adapter(pf);
	/* If we registered a PTP clock, release it */
	ice_ptp_unregister_clock(pf);
	ice_ptp_deinit_work(ptp);
	goto err_print;

err_release_clock:
	/* ice_ptp_settime64() and ice_ptp_adjtime() take the state lock with
	 * the clock held by the PTP core, and ptp_clock_unregister() waits
	 * for them, so drop the lock first. They then find PTP UNINIT, and so
	 * do ice_ptp_rebuild() and reset preparation.
	 */
	WRITE_ONCE(ptp->state, ICE_PTP_UNINIT);
	mutex_unlock(&ptp->state_lock);
	goto err_after_unlock;

err_exit:
	/* Keep ICE_PTP_UNINIT state to avoid ambiguity at driver unload
	 * and to avoid duplicated resources release.
	 */
	WRITE_ONCE(ptp->state, ICE_PTP_UNINIT);
	mutex_unlock(&ptp->state_lock);
err_print:
	dev_err(ice_pf_to_dev(pf), "PTP failed %d\n", err);
}

/**
 * ice_ptp_release - Disable the driver/HW support and unregister the clock
 * @pf: Board private structure
 *
 * This function handles the cleanup work required from the initialization by
 * clearing out the important information and unregistering the clock
 */
void ice_ptp_release(struct ice_pf *pf)
{
	struct ice_ptp *ptp = &pf->ptp;
	enum ice_ptp_state state;
	bool was_ready;

	/* The service task may still be handling a reset, for instance on
	 * devlink reload. ice_ptp_rebuild(), reset preparation, the reset
	 * failure handling, ice_ptp_restore_timestamp_mode() and
	 * ice_ptp_queue_work() all check and change the state under the state
	 * lock. Taking it waits for a rebuild in progress, and once the state
	 * is UNINIT, none of them reprograms the hardware or queues the
	 * periodic work while PTP is torn down. Hold the state lock only for
	 * the transition and for disabling timestamping, as the clock owner
	 * takes it on secondary PFs while holding a reference to their port,
	 * which ice_ptp_cleanup_pf() waits for. Of all these, only
	 * ice_ptp_init() changes the state once it is UNINIT, and the devlink
	 * lock keeps it from running concurrently with this.
	 */
	scoped_guard(mutex, &ptp->state_lock) {
		state = READ_ONCE(ptp->state);
		if (state == ICE_PTP_UNINIT)
			return;

		WRITE_ONCE(ptp->state, ICE_PTP_UNINIT);

		/* Disable timestamping for both Tx and Rx before stopping the
		 * periodic work, which keeps the cached PHC time used to
		 * extend Rx timestamps up to date.
		 */
		ice_ptp_disable_timestamp_mode(pf);
	}
	was_ready = state == ICE_PTP_READY;

	if (ptp->kworker)
		kthread_cancel_delayed_work_sync(&ptp->work);

	/* In ICE_PTP_TX_INTERRUPT_ALL mode, this PF services the trackers of
	 * the other PFs on the clock. They refuse new requests now that it
	 * is not READY, and nothing would complete the pending ones until
	 * another clock owner is initialized, so release them.
	 */
	if (ptp->tx_interrupt_mode == ICE_PTP_TX_INTERRUPT_ALL)
		ice_ptp_flush_serviced_tx_trackers(pf, false);

	/* Wait for sibling timestamp and recovery handlers to drop port refs */
	ice_ptp_cleanup_pf(pf);

	/* The clock owner queues the Tx timestamp recovery work of this PF
	 * while holding a reference to its port, which ice_ptp_cleanup_pf()
	 * waited for.
	 */
	if (ptp->kworker)
		kthread_cancel_work_sync(&ptp->tx_tstamp_recovery_work);

	/* The clock owner can queue the offset work through
	 * ice_ptp_restart_all_phy() until the port is unlinked above, and the
	 * work re-arms itself. Cancel it here for the non-READY path, which
	 * does not stop the PHY; the READY path cancels it again in
	 * ice_ptp_port_phy_stop().
	 */
	if (ptp->kworker && pf->hw.mac_type == ICE_MAC_GENERIC)
		kthread_cancel_delayed_work_sync(&ptp->port.ov_work);

	if (was_ready) {
		ice_ptp_port_phy_stop(&ptp->port);

		ice_ptp_disable_all_extts(pf);
	}

	/* This also synchronizes the miscellaneous and low latency timestamp
	 * interrupts, so that no timestamp processing runs against the tracker
	 * being freed, and abandons a low latency request in flight, so that
	 * the flush does not wait for it forever.
	 */
	ice_ptp_release_tx_tracker(pf, &ptp->port.tx);

	/* Unregister only once no sibling PF can reach ptp->clock through
	 * adapter->ctrl_pf any more.
	 */
	ice_ptp_cleanup_adapter(pf);
	if (ice_ptp_unregister_clock(pf))
		dev_info(ice_pf_to_dev(pf), "Removed PTP clock\n");

	/* A PHY restart which found PTP READY before the state changed may
	 * still be running, see ice_ptp_port_phy_restart(). It holds the port
	 * ps_lock throughout, which ice_ptp_port_phy_stop() was taken with on
	 * the READY path, so wait for it on the others. On E82x, it may have
	 * queued the offset work after it was cancelled above, so cancel it
	 * again before the kworker is destroyed.
	 */
	if (!was_ready) {
		mutex_lock(&ptp->port.ps_lock);
		mutex_unlock(&ptp->port.ps_lock);

		if (ptp->kworker && pf->hw.mac_type == ICE_MAC_GENERIC)
			kthread_cancel_delayed_work_sync(&ptp->port.ov_work);
	}

	ice_ptp_deinit_work(ptp);
}
