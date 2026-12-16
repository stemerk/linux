/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2021 Intel Corporation. */

/* Modeled on trace-events-sample.h */

/* The trace subsystem name for ice will be "ice".
 *
 * This file is named ice_trace.h.
 *
 * Since this include file's name is different from the trace
 * subsystem name, we'll have to define TRACE_INCLUDE_FILE at the end
 * of this file.
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM ice

/* See trace-events-sample.h for a detailed description of why this
 * guard clause is different from most normal include files.
 */
#if !defined(_ICE_TRACE_H_) || defined(TRACE_HEADER_MULTI_READ)
#define _ICE_TRACE_H_

#include <linux/tracepoint.h>
#include "ice_eswitch_br.h"

/* ice_trace() macro enables shared code to refer to trace points
 * like:
 *
 * trace_ice_example(args...)
 *
 * ... as:
 *
 * ice_trace(example, args...)
 *
 * ... to resolve to the PF version of the tracepoint without
 * ifdefs, and to allow tracepoints to be disabled entirely at build
 * time.
 *
 * Trace point should always be referred to in the driver via this
 * macro.
 *
 * Similarly, ice_trace_enabled(trace_name) wraps references to
 * trace_ice_<trace_name>_enabled() functions.
 * @trace_name: name of tracepoint
 */
#define _ICE_TRACE_NAME(trace_name) (trace_##ice##_##trace_name)
#define ICE_TRACE_NAME(trace_name) _ICE_TRACE_NAME(trace_name)

#define ice_trace(trace_name, args...) ICE_TRACE_NAME(trace_name)(args)

#define ice_trace_enabled(trace_name) ICE_TRACE_NAME(trace_name##_enabled)()

/* This is for events common to PF. Corresponding versions will be named
 * trace_ice_*. The ice_trace() macro above will select the right trace point
 * name for the driver.
 */

/* Begin tracepoints */

/* Global tracepoints */

/* Events related to DIM, q_vectors and ring containers */
DECLARE_EVENT_CLASS(ice_rx_dim_template,
		    TP_PROTO(struct ice_q_vector *q_vector, struct dim *dim),
		    TP_ARGS(q_vector, dim),
		    TP_STRUCT__entry(__field(u16, q_index)
				     __field(u8, state)
				     __field(u8, profile_ix)
				     __field(u8, tune_state)
				     __field(u8, steps_right)
				     __field(u8, steps_left)
				     __field(u8, tired)
				     __string(devname, q_vector->rx.rx_ring->netdev->name)),

		    TP_fast_assign(__entry->q_index = q_vector->rx.rx_ring->q_index;
				   __entry->state = dim->state;
				   __entry->profile_ix = dim->profile_ix;
				   __entry->tune_state = dim->tune_state;
				   __entry->steps_right = dim->steps_right;
				   __entry->steps_left = dim->steps_left;
				   __entry->tired = dim->tired;
				   __assign_str(devname);),

		    TP_printk("netdev: %s Rx-Q: %d dim-state: %d dim-profile: %d dim-tune: %d dim-st-right: %d dim-st-left: %d dim-tired: %d",
			      __get_str(devname),
			      __entry->q_index,
			      __entry->state,
			      __entry->profile_ix,
			      __entry->tune_state,
			      __entry->steps_right,
			      __entry->steps_left,
			      __entry->tired)
);

DEFINE_EVENT(ice_rx_dim_template, ice_rx_dim_work,
	     TP_PROTO(struct ice_q_vector *q_vector, struct dim *dim),
	     TP_ARGS(q_vector, dim)
);

DECLARE_EVENT_CLASS(ice_tx_dim_template,
		    TP_PROTO(struct ice_q_vector *q_vector, struct dim *dim),
		    TP_ARGS(q_vector, dim),
		    TP_STRUCT__entry(__field(u16, q_index)
				     __field(u8, state)
				     __field(u8, profile_ix)
				     __field(u8, tune_state)
				     __field(u8, steps_right)
				     __field(u8, steps_left)
				     __field(u8, tired)
				     __string(devname, q_vector->tx.tx_ring->netdev->name)),

		    TP_fast_assign(__entry->q_index = q_vector->tx.tx_ring->q_index;
				   __entry->state = dim->state;
				   __entry->profile_ix = dim->profile_ix;
				   __entry->tune_state = dim->tune_state;
				   __entry->steps_right = dim->steps_right;
				   __entry->steps_left = dim->steps_left;
				   __entry->tired = dim->tired;
				   __assign_str(devname);),

		    TP_printk("netdev: %s Tx-Q: %d dim-state: %d dim-profile: %d dim-tune: %d dim-st-right: %d dim-st-left: %d dim-tired: %d",
			      __get_str(devname),
			      __entry->q_index,
			      __entry->state,
			      __entry->profile_ix,
			      __entry->tune_state,
			      __entry->steps_right,
			      __entry->steps_left,
			      __entry->tired)
);

DEFINE_EVENT(ice_tx_dim_template, ice_tx_dim_work,
	     TP_PROTO(struct ice_q_vector *q_vector, struct dim *dim),
	     TP_ARGS(q_vector, dim)
);

/* Events related to a vsi & ring */
DECLARE_EVENT_CLASS(ice_tx_template,
		    TP_PROTO(struct ice_tx_ring *ring, struct ice_tx_desc *desc,
			     struct ice_tx_buf *buf),

		    TP_ARGS(ring, desc, buf),
		    TP_STRUCT__entry(__field(void *, ring)
				     __field(void *, desc)
				     __field(void *, buf)
				     __string(devname, ring->netdev->name)),

		    TP_fast_assign(__entry->ring = ring;
				   __entry->desc = desc;
				   __entry->buf = buf;
				   __assign_str(devname);),

		    TP_printk("netdev: %s ring: %p desc: %p buf %p", __get_str(devname),
			      __entry->ring, __entry->desc, __entry->buf)
);

#define DEFINE_TX_TEMPLATE_OP_EVENT(name) \
DEFINE_EVENT(ice_tx_template, name, \
	     TP_PROTO(struct ice_tx_ring *ring, \
		      struct ice_tx_desc *desc, \
		      struct ice_tx_buf *buf), \
	     TP_ARGS(ring, desc, buf))

DEFINE_TX_TEMPLATE_OP_EVENT(ice_clean_tx_irq);
DEFINE_TX_TEMPLATE_OP_EVENT(ice_clean_tx_irq_unmap);
DEFINE_TX_TEMPLATE_OP_EVENT(ice_clean_tx_irq_unmap_eop);

DECLARE_EVENT_CLASS(ice_rx_template,
		    TP_PROTO(struct ice_rx_ring *ring, union ice_32b_rx_flex_desc *desc),

		    TP_ARGS(ring, desc),

		    TP_STRUCT__entry(__field(void *, ring)
				     __field(void *, desc)
				     __string(devname, ring->netdev->name)),

		    TP_fast_assign(__entry->ring = ring;
				   __entry->desc = desc;
				   __assign_str(devname);),

		    TP_printk("netdev: %s ring: %p desc: %p", __get_str(devname),
			      __entry->ring, __entry->desc)
);
DEFINE_EVENT(ice_rx_template, ice_clean_rx_irq,
	     TP_PROTO(struct ice_rx_ring *ring, union ice_32b_rx_flex_desc *desc),
	     TP_ARGS(ring, desc)
);

DECLARE_EVENT_CLASS(ice_rx_indicate_template,
		    TP_PROTO(struct ice_rx_ring *ring, union ice_32b_rx_flex_desc *desc,
			     struct sk_buff *skb),

		    TP_ARGS(ring, desc, skb),

		    TP_STRUCT__entry(__field(void *, ring)
				     __field(void *, desc)
				     __field(void *, skb)
				     __string(devname, ring->netdev->name)),

		    TP_fast_assign(__entry->ring = ring;
				   __entry->desc = desc;
				   __entry->skb = skb;
				   __assign_str(devname);),

		    TP_printk("netdev: %s ring: %p desc: %p skb %p", __get_str(devname),
			      __entry->ring, __entry->desc, __entry->skb)
);

DEFINE_EVENT(ice_rx_indicate_template, ice_clean_rx_irq_indicate,
	     TP_PROTO(struct ice_rx_ring *ring, union ice_32b_rx_flex_desc *desc,
		      struct sk_buff *skb),
	     TP_ARGS(ring, desc, skb)
);

DECLARE_EVENT_CLASS(ice_xmit_template,
		    TP_PROTO(struct ice_tx_ring *ring, struct sk_buff *skb),

		    TP_ARGS(ring, skb),

		    TP_STRUCT__entry(__field(void *, ring)
				     __field(void *, skb)
				     __string(devname, ring->netdev->name)),

		    TP_fast_assign(__entry->ring = ring;
				   __entry->skb = skb;
				   __assign_str(devname);),

		    TP_printk("netdev: %s skb: %p ring: %p", __get_str(devname),
			      __entry->skb, __entry->ring)
);

#define DEFINE_XMIT_TEMPLATE_OP_EVENT(name) \
DEFINE_EVENT(ice_xmit_template, name, \
	     TP_PROTO(struct ice_tx_ring *ring, struct sk_buff *skb), \
	     TP_ARGS(ring, skb))

DEFINE_XMIT_TEMPLATE_OP_EVENT(ice_xmit_frame_ring);
DEFINE_XMIT_TEMPLATE_OP_EVENT(ice_xmit_frame_ring_drop);

DECLARE_EVENT_CLASS(ice_tx_tstamp_template,
		    TP_PROTO(struct net_device *ndev, struct sk_buff *skb,
			     u8 idx, u32 seq),

		    TP_ARGS(ndev, skb, idx, seq),

		    TP_STRUCT__entry(__array(char, netdev_name, IFNAMSIZ)
				     __field(void *, skb)
				     __field(u8, idx)
				     __field(u32, seq)),

		    TP_fast_assign(strscpy(__entry->netdev_name,
					   ndev ? netdev_name(ndev) : "-",
					   IFNAMSIZ);
				   __entry->skb = skb;
				   __entry->idx = idx;
				   __entry->seq = seq;),

		    TP_printk("netdev=%s idx=%u seq=%u skb=%p",
			      __entry->netdev_name, __entry->idx,
			      __entry->seq, __entry->skb)
);
#define DEFINE_TX_TSTAMP_OP_EVENT(name) \
DEFINE_EVENT(ice_tx_tstamp_template, name, \
	     TP_PROTO(struct net_device *ndev, struct sk_buff *skb, \
		      u8 idx, u32 seq), \
	     TP_ARGS(ndev, skb, idx, seq))

DEFINE_TX_TSTAMP_OP_EVENT(ice_tx_tstamp_request);
DEFINE_TX_TSTAMP_OP_EVENT(ice_tx_tstamp_fw_req);
DEFINE_TX_TSTAMP_OP_EVENT(ice_tx_tstamp_fw_done);
DEFINE_TX_TSTAMP_OP_EVENT(ice_tx_tstamp_complete);
DEFINE_TX_TSTAMP_OP_EVENT(ice_tx_tstamp_pkt_cleaned);
DEFINE_TX_TSTAMP_OP_EVENT(ice_tx_tstamp_stale);
DEFINE_TX_TSTAMP_OP_EVENT(ice_tx_tstamp_flushed);

/* Trace event for Rx timestamp */
TRACE_EVENT(ice_rx_hwtstamp,
	    TP_PROTO(u64 cached_time, u32 ts_high, u64 ts_ns),

	    TP_ARGS(cached_time, ts_high, ts_ns),

	    TP_STRUCT__entry(__field(u64, cached_time)
			     __field(u32, ts_high)
			     __field(u64, ts_ns)),

	    TP_fast_assign(__entry->cached_time = cached_time;
			   __entry->ts_high = ts_high;
			   __entry->ts_ns = ts_ns;),

	    TP_printk("cached_time=%llu ts_high=%u ts_ns=%llu",
		      __entry->cached_time, __entry->ts_high, __entry->ts_ns)
);

TRACE_EVENT(ice_rx_hwtstamp_discard,
	    TP_PROTO(struct net_device *ndev, struct sk_buff *skb,
		     u64 cached_time),

	    TP_ARGS(ndev, skb, cached_time),

	    TP_STRUCT__entry(__array(char, netdev_name, IFNAMSIZ)
			     __field(void *, skb)
			     __field(u64, cached_time)),

	    TP_fast_assign(strscpy(__entry->netdev_name,
				   ndev ? netdev_name(ndev) : "-",
				   IFNAMSIZ);
			   __entry->skb = skb;
			   __entry->cached_time = cached_time;),

	    TP_printk("netdev=%s skb=%p cached_time=%llu",
		      __entry->netdev_name, __entry->skb,
		      __entry->cached_time)
);

DECLARE_EVENT_CLASS(ice_tx_tstamp_fault_template,
		    TP_PROTO(struct net_device *ndev, struct ice_ptp_tx *tx,
			     int idx, int err, bool stuck),

		    TP_ARGS(ndev, tx, idx, err, stuck),

		    TP_STRUCT__entry(__array(char, dev_name, IFNAMSIZ)
				     __field(void *, tx)
				     __field(int, idx)
				     __field(int, err)
				     __field(bool, stuck)),

		    TP_fast_assign(strscpy(__entry->dev_name,
					   ndev ? netdev_name(ndev) : "-",
					   IFNAMSIZ);
				   __entry->tx = tx;
				   __entry->idx = idx;
				   __entry->err = err;
				   __entry->stuck = stuck;),

		    TP_printk("netdev=%s tx=%p idx=%d err=%d stuck=%d",
			      __entry->dev_name, __entry->tx, __entry->idx,
			      __entry->err, __entry->stuck)
);

DEFINE_EVENT(ice_tx_tstamp_fault_template, ice_tx_tstamp_ready_fault,
	     TP_PROTO(struct net_device *ndev, struct ice_ptp_tx *tx,
		      int idx, int err, bool stuck),
	     TP_ARGS(ndev, tx, idx, err, stuck));

TRACE_EVENT(ice_tx_tstamp_unexpected,
	    TP_PROTO(struct net_device *ndev, u8 phy_idx, int err),

	    TP_ARGS(ndev, phy_idx, err),

	    TP_STRUCT__entry(__array(char, dev_name, IFNAMSIZ)
			     __field(u8, phy_idx)
			     __field(int, err)),

	    TP_fast_assign(strscpy(__entry->dev_name,
				   ndev ? netdev_name(ndev) : "-",
				   IFNAMSIZ);
			   __entry->phy_idx = phy_idx;
			   __entry->err = err;),

	    TP_printk("netdev=%s phy_idx=%u clear_err=%d",
		      __entry->dev_name, __entry->phy_idx, __entry->err)
);

TRACE_EVENT(ice_ptp_tx_tstamp_late,
	    TP_PROTO(struct ice_pf *pf, u8 port, u64 raw_tstamp, u64 tstamp,
		     u64 elapsed_ns, bool has_ctrl_pf),

	    TP_ARGS(pf, port, raw_tstamp, tstamp, elapsed_ns, has_ctrl_pf),

	    TP_STRUCT__entry(__field(void *, pf)
			     __field(u8, port)
			     __field(u64, raw_tstamp)
			     __field(u64, tstamp)
			     __field(u64, elapsed_ns)
			     __field(bool, has_ctrl_pf)),

	    TP_fast_assign(__entry->pf = pf;
			   __entry->port = port;
			   __entry->raw_tstamp = raw_tstamp;
			   __entry->tstamp = tstamp;
			   __entry->elapsed_ns = elapsed_ns;
			   __entry->has_ctrl_pf = has_ctrl_pf;),

	    TP_printk("pf=%p p=%u raw=0x%llx ext=%llu elapsed_ns=%llu ctrl=%d",
		      __entry->pf, __entry->port, __entry->raw_tstamp,
		      __entry->tstamp, __entry->elapsed_ns,
		      __entry->has_ctrl_pf)
);

TRACE_EVENT(ice_ptp_tx_tstamp_recover,
	    TP_PROTO(struct ice_pf *pf, u8 port, u32 restarts_at_tstamp,
		     u32 restarts, bool start, bool queued),

	    TP_ARGS(pf, port, restarts_at_tstamp, restarts, start, queued),

	    TP_STRUCT__entry(__field(void *, pf)
			     __field(u8, port)
			     __field(u32, restarts_at_tstamp)
			     __field(u32, restarts)
			     __field(bool, start)
			     __field(bool, queued)),

	    TP_fast_assign(__entry->pf = pf;
			   __entry->port = port;
			   __entry->restarts_at_tstamp = restarts_at_tstamp;
			   __entry->restarts = restarts;
			   __entry->start = start;
			   __entry->queued = queued;),

	    TP_printk("pf=%p p=%u restarts_at_tstamp=%u restarts=%u start=%d queued=%d",
		      __entry->pf, __entry->port,
		      __entry->restarts_at_tstamp, __entry->restarts,
		      __entry->start, __entry->queued)
);

TRACE_EVENT(ice_ptp_tx_recovery,
	    TP_PROTO(struct ice_pf *pf, u8 port, bool start, bool link_up,
		     int err, u32 in_use, bool retry),

	    TP_ARGS(pf, port, start, link_up, err, in_use, retry),

	    TP_STRUCT__entry(__field(void *, pf)
			     __field(u8, port)
			     __field(bool, start)
			     __field(bool, link_up)
			     __field(int, err)
			     __field(u32, in_use)
			     __field(bool, retry)),

	    TP_fast_assign(__entry->pf = pf;
			   __entry->port = port;
			   __entry->start = start;
			   __entry->link_up = link_up;
			   __entry->err = err;
			   __entry->in_use = in_use;
			   __entry->retry = retry;),

	    TP_printk("pf=%p p=%u start=%d up=%d err=%d in_use=%u retry=%d",
		      __entry->pf, __entry->port, __entry->start,
		      __entry->link_up, __entry->err, __entry->in_use,
		      __entry->retry)
);

TRACE_EVENT(ice_ptp_link_fault,
	    TP_PROTO(struct ice_pf *pf, u32 port),

	    TP_ARGS(pf, port),

	    TP_STRUCT__entry(__field(void *, pf)
			     __field(u32, port)),

	    TP_fast_assign(__entry->pf = pf;
			   __entry->port = port;),

	    TP_printk("pf=%p port=%u", __entry->pf, __entry->port)
);

TRACE_EVENT(ice_ptp_phy_stop,
	    TP_PROTO(struct ice_hw *hw, u8 port, bool start, u32 pending,
		     int err),

	    TP_ARGS(hw, port, start, pending, err),

	    TP_STRUCT__entry(__field(void *, hw)
			     __field(u8, port)
			     __field(bool, start)
			     __field(u32, pending)
			     __field(int, err)),

	    TP_fast_assign(__entry->hw = hw;
			   __entry->port = port;
			   __entry->start = start;
			   __entry->pending = pending;
			   __entry->err = err;),

	    TP_printk("hw=%p port=%u start=%d in_use=%u err=%d",
		      __entry->hw, __entry->port, __entry->start,
		      __entry->pending, __entry->err)
);

TRACE_EVENT(ice_ptp_phy_restart,
	    TP_PROTO(struct ice_hw *hw, u8 port, bool start, bool link_up,
		     u32 pending, int err),

	    TP_ARGS(hw, port, start, link_up, pending, err),

	    TP_STRUCT__entry(__field(void *, hw)
			     __field(u8, port)
			     __field(bool, start)
			     __field(bool, link_up)
			     __field(u32, pending)
			     __field(int, err)),

	    TP_fast_assign(__entry->hw = hw;
			   __entry->port = port;
			   __entry->start = start;
			   __entry->link_up = link_up;
			   __entry->pending = pending;
			   __entry->err = err;),

	    TP_printk("hw=%p port=%u start=%d up=%d in_use=%u err=%d",
		      __entry->hw, __entry->port, __entry->start,
		      __entry->link_up, __entry->pending, __entry->err)
);

TRACE_EVENT(ice_ptp_phy_soft_reset,
	    TP_PROTO(struct ice_hw *hw, u8 port, bool start, int err),

	    TP_ARGS(hw, port, start, err),

	    TP_STRUCT__entry(__field(void *, hw)
			     __field(u8, port)
			     __field(bool, start)
			     __field(int, err)),

	    TP_fast_assign(__entry->hw = hw;
			   __entry->port = port;
			   __entry->start = start;
			   __entry->err = err;),

	    TP_printk("hw=%p port=%u start=%d err=%d",
		      __entry->hw, __entry->port, __entry->start,
		      __entry->err)
);

TRACE_EVENT(ice_ptp_tx_memory,
	    TP_PROTO(struct ice_hw *hw, u8 port, bool reset, int err),

	    TP_ARGS(hw, port, reset, err),

	    TP_STRUCT__entry(__field(void *, hw)
			     __field(u8, port)
			     __field(bool, reset)
			     __field(int, err)),

	    TP_fast_assign(__entry->hw = hw;
			   __entry->port = port;
			   __entry->reset = reset;
			   __entry->err = err;),

	    TP_printk("hw=%p port=%u reset=%d err=%d",
		      __entry->hw, __entry->port, __entry->reset,
		      __entry->err)
);

TRACE_EVENT(ice_ptp_clk_adjfine,
	    TP_PROTO(struct ice_pf *pf, long scaled_ppm, u64 incval,
		     int err),

	    TP_ARGS(pf, scaled_ppm, incval, err),

	    TP_STRUCT__entry(__field(void *, pf)
			     __field(long, scaled_ppm)
			     __field(u64, incval)
			     __field(int, err)),

	    TP_fast_assign(__entry->pf = pf;
			   __entry->scaled_ppm = scaled_ppm;
			   __entry->incval = incval;
			   __entry->err = err;),

	    TP_printk("pf=%p scaled_ppm=%ld incval=0x%010llx err=%d",
		      __entry->pf, __entry->scaled_ppm, __entry->incval,
		      __entry->err)
);

TRACE_EVENT(ice_ptp_clk_adjtime,
	    TP_PROTO(struct ice_pf *pf, s64 delta, int err),

	    TP_ARGS(pf, delta, err),

	    TP_STRUCT__entry(__field(void *, pf)
			     __field(s64, delta)
			     __field(int, err)),

	    TP_fast_assign(__entry->pf = pf;
			   __entry->delta = delta;
			   __entry->err = err;),

	    TP_printk("pf=%p delta=%lld err=%d",
		      __entry->pf, __entry->delta, __entry->err)
);

DECLARE_EVENT_CLASS(ice_esw_br_fdb_template,
		    TP_PROTO(struct ice_esw_br_fdb_entry *fdb),
		    TP_ARGS(fdb),
		    TP_STRUCT__entry(__array(char, dev_name, IFNAMSIZ)
				     __array(unsigned char, addr, ETH_ALEN)
				     __field(u16, vid)
				     __field(int, flags)),
		    TP_fast_assign(strscpy(__entry->dev_name,
					   netdev_name(fdb->dev),
					   IFNAMSIZ);
				   memcpy(__entry->addr, fdb->data.addr, ETH_ALEN);
				   __entry->vid = fdb->data.vid;
				   __entry->flags = fdb->flags;),
		    TP_printk("net_device=%s addr=%pM vid=%u flags=%x",
			      __entry->dev_name,
			      __entry->addr,
			      __entry->vid,
			      __entry->flags)
);

DEFINE_EVENT(ice_esw_br_fdb_template,
	     ice_eswitch_br_fdb_entry_create,
	     TP_PROTO(struct ice_esw_br_fdb_entry *fdb),
	     TP_ARGS(fdb)
);

DEFINE_EVENT(ice_esw_br_fdb_template,
	     ice_eswitch_br_fdb_entry_find_and_delete,
	     TP_PROTO(struct ice_esw_br_fdb_entry *fdb),
	     TP_ARGS(fdb)
);

DECLARE_EVENT_CLASS(ice_esw_br_vlan_template,
		    TP_PROTO(struct ice_esw_br_vlan *vlan),
		    TP_ARGS(vlan),
		    TP_STRUCT__entry(__field(u16, vid)
				     __field(u16, flags)),
		    TP_fast_assign(__entry->vid = vlan->vid;
				   __entry->flags = vlan->flags;),
		    TP_printk("vid=%u flags=%x",
			      __entry->vid,
			      __entry->flags)
);

DEFINE_EVENT(ice_esw_br_vlan_template,
	     ice_eswitch_br_vlan_create,
	     TP_PROTO(struct ice_esw_br_vlan *vlan),
	     TP_ARGS(vlan)
);

DEFINE_EVENT(ice_esw_br_vlan_template,
	     ice_eswitch_br_vlan_cleanup,
	     TP_PROTO(struct ice_esw_br_vlan *vlan),
	     TP_ARGS(vlan)
);

#define ICE_ESW_BR_PORT_NAME_L 16

DECLARE_EVENT_CLASS(ice_esw_br_port_template,
		    TP_PROTO(struct ice_esw_br_port *port),
		    TP_ARGS(port),
		    TP_STRUCT__entry(__field(u16, vport_num)
				     __array(char, port_type, ICE_ESW_BR_PORT_NAME_L)),
		    TP_fast_assign(__entry->vport_num = port->vsi_idx;
					if (port->type == ICE_ESWITCH_BR_UPLINK_PORT)
						strscpy(__entry->port_type,
							"Uplink",
							ICE_ESW_BR_PORT_NAME_L);
					else
						strscpy(__entry->port_type,
							"VF Representor",
							ICE_ESW_BR_PORT_NAME_L);),
		    TP_printk("vport_num=%u port type=%s",
			      __entry->vport_num,
			      __entry->port_type)
);

DEFINE_EVENT(ice_esw_br_port_template,
	     ice_eswitch_br_port_link,
	     TP_PROTO(struct ice_esw_br_port *port),
	     TP_ARGS(port)
);

DEFINE_EVENT(ice_esw_br_port_template,
	     ice_eswitch_br_port_unlink,
	     TP_PROTO(struct ice_esw_br_port *port),
	     TP_ARGS(port)
);

DECLARE_EVENT_CLASS(ice_switch_stats_template,
		    TP_PROTO(struct ice_switch_info *sw_info),
		    TP_ARGS(sw_info),
		    TP_STRUCT__entry(__field(u16, rule_cnt)
				     __field(u8, recp_cnt)),
		    TP_fast_assign(__entry->rule_cnt = sw_info->rule_cnt;
				   __entry->recp_cnt = sw_info->recp_cnt;),
		    TP_printk("rules=%u recipes=%u",
			      __entry->rule_cnt,
			      __entry->recp_cnt)
);

DEFINE_EVENT(ice_switch_stats_template,
	     ice_aq_sw_rules,
	     TP_PROTO(struct ice_switch_info *sw_info),
	     TP_ARGS(sw_info)
);

/* End tracepoints */

#endif /* _ICE_TRACE_H_ */
/* This must be outside ifdef _ICE_TRACE_H */

/* This trace include file is not located in the .../include/trace
 * with the kernel tracepoint definitions, because we're a loadable
 * module.
 */
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE ../../drivers/net/ethernet/intel/ice/ice_trace
#include <trace/define_trace.h>
