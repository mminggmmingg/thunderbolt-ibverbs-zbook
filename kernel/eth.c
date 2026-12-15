// SPDX-License-Identifier: GPL-2.0
/*
 * tbv over ether (2026-12-14, experiment): an Ethernet net_device whose
 * frames ride the native tbv rails as TBV_NATIVE_DATA_OP_ETH data frames,
 * so IP shares the NHI rings that RDMA already owns instead of needing
 * thunderbolt_net and its own ring.
 *
 * A packet of up to 64 KiB (TSO/GSO super packets, or a large MTU) is split
 * into frames of up to 4048 payload bytes that travel contiguously on one
 * rail and are reassembled per RX path. Checksums are not computed: a
 * CHECKSUM_PARTIAL skb carries csum_start/csum_offset to the peer, which
 * delivers it as CHECKSUM_PARTIAL (the veth/virtio model) — integrity rests
 * on the link, as it does for tbv RDMA. One TX rail at a time (the first
 * usable one; the next takes over when it goes down); ETH frames are served
 * ahead of queued RDMA data. Point-to-point: every usable native rail is
 * assumed to reach the same remote host.
 *
 * A rail is usable when its data path is ready and its peer advertised
 * TBV_NATIVE_WIRE_CAP_ETH in HELLO — an older peer never receives an ETH
 * frame (it would reject the opcode and never return the RX credit).
 */

#include <linux/dmi.h>
#include <linux/etherdevice.h>
#include <linux/jhash.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/sizes.h>
#include <linux/skbuff.h>
#include <linux/utsname.h>
#include <linux/workqueue.h>

#include "../proto/native_data.h"
#include "../proto/native_wire.h"
#include "tbv.h"

static bool eth_enable;
module_param(eth_enable, bool, 0444);
MODULE_PARM_DESC(eth_enable,
		 "Create the tbv over ether net_device and advertise CAP_ETH (default: 0)");

static char *eth_ifname = "tbe%d";
module_param(eth_ifname, charp, 0444);
MODULE_PARM_DESC(eth_ifname, "Name of the tbv over ether net_device (default: tbe%d)");

static unsigned int eth_tx_max = 448;
module_param(eth_tx_max, uint, 0644);
MODULE_PARM_DESC(eth_tx_max,
		 "Queued+in-flight ETH frames (not packets) before the netdev queue stops (default: 448)");

/* Payload bytes per frame and per packet. */
#define TBV_ETH_CHUNK		TBV_NATIVE_DATA_MAX_PAYLOAD
#define TBV_ETH_MAX_FRAMES	17
#define TBV_ETH_MAX_PKT		(TBV_ETH_CHUNK * TBV_ETH_MAX_FRAMES)
#define TBV_ETH_DEF_MTU		(TBV_ETH_CHUNK - ETH_HLEN)
#define TBV_ETH_MAX_MTU		(SZ_64K - ETH_HLEN - 1)

/*
 * ETH header fields (opcode ETH; QP fields are unused by verbs here):
 * length = this frame's bytes, frag_offset = its offset in the packet,
 * imm_data = packet bytes, psn = packet sequence (same in all frames),
 * dest_qp = csum_start << 16 | csum_offset, src_qp = TBV_ETH_F_* flags,
 * rkey = gso_size of a TSO packet (0 otherwise).
 */
#define TBV_ETH_F_CSUM_PARTIAL	BIT(0)
#define TBV_ETH_F_GSO_TCPV4	BIT(1)
#define TBV_ETH_F_GSO_TCPV6	BIT(2)
#define TBV_ETH_F_GSO_ECN	BIT(3)

struct tbv_eth {
	struct tbv_state *state;
	struct net_device *dev;
	/* tx_rail is written under state->lock + lock; xmit reads under lock. */
	spinlock_t lock;
	struct tbv_rail *tx_rail;	/* holds one rail reference */
	struct work_struct kick_work;
	struct workqueue_struct *wq;
	atomic_t tx_inflight;
	atomic64_t tx_packets;
	atomic64_t tx_bytes;
	atomic64_t tx_dropped;
	atomic64_t tx_errors;
	atomic64_t rx_packets;
	atomic64_t rx_bytes;
	atomic64_t rx_dropped;
	atomic_t tx_seq;
};

struct tbv_eth_tx_meta {
	u32 total;
	u32 seq;
	u32 csum;	/* dest_qp */
	u32 flags;	/* src_qp */
	u32 gso_size;	/* rkey */
};

static struct tbv_rail *tbv_eth_get_tx_rail(struct tbv_eth *eth)
{
	struct tbv_rail *rail;
	unsigned long flags;

	spin_lock_irqsave(&eth->lock, flags);
	rail = eth->tx_rail;
	if (rail)
		refcount_inc(&rail->refcnt);
	spin_unlock_irqrestore(&eth->lock, flags);
	return rail;
}

/*
 * Kick the scheduler for frames queued by xmit. While the ring has frames in
 * flight, their TX completions run the scheduler anyway (tx_inflight is
 * decremented before tbv_path_schedule_tx), so the kick would only end up
 * draining RDMA data in this worker — 12-14 the kernel flagged it for hogging
 * a CPU >10 ms 35 times. Runs on an unbound high-priority queue.
 */
static void tbv_eth_kick_work(struct work_struct *work)
{
	struct tbv_eth *eth = container_of(work, struct tbv_eth, kick_work);
	struct tbv_rail *rail = tbv_eth_get_tx_rail(eth);

	if (!rail)
		return;
	if (!atomic_read(&rail->path.tx_inflight))
		tbv_path_kick_tx(&rail->path);
	tbv_rail_put(rail);
}

/* tbv_path_tx_stage_fn: copy packet bytes [offset, offset + len) after the header. */
static int tbv_eth_stage(void *ctx, u32 offset, void *dst, u32 len)
{
	struct sk_buff *skb = ctx;

	if (offset > skb->len || len > skb->len - offset)
		return -EINVAL;
	return skb_copy_bits(skb, offset, dst, len);
}

/* tbv_path_eth_hdr_fn */
static void tbv_eth_build_hdr(void *hdr_ctx, u32 offset, u32 len, bool last,
			      u8 *buf)
{
	const struct tbv_eth_tx_meta *m = hdr_ctx;
	struct tbv_native_data_header hdr = {
		.opcode = TBV_NATIVE_DATA_OP_ETH,
		.flags = last ? TBV_NATIVE_DATA_F_LAST : 0,
		.dest_qp = m->csum,
		.src_qp = m->flags,
		.psn = m->seq,
		.rkey = m->gso_size,
		.length = len,
		.imm_data = m->total,
		.frag_offset = offset,
	};

	/* len <= TBV_ETH_CHUNK, so this cannot fail. */
	tbv_native_data_build_header(buf, TBV_NATIVE_DATA_HDR_SIZE, &hdr);
}

static void tbv_eth_tx_release_slot(struct tbv_eth *eth)
{
	unsigned int max = READ_ONCE(eth_tx_max);

	if (atomic_dec_return(&eth->tx_inflight) < max / 2 + 1 &&
	    netif_queue_stopped(eth->dev))
		netif_wake_queue(eth->dev);
}

/*
 * tbv_path_tx_done_fn, once per frame (sent, failed, or flushed with its
 * path). Every frame holds one skb reference; the last frame also counts the
 * packet.
 */
static void tbv_eth_tx_done_frame(struct sk_buff *skb, int status, bool last)
{
	struct tbv_eth *eth = netdev_priv(skb->dev);

	if (status) {
		if (last)
			atomic64_inc(&eth->tx_errors);
		dev_kfree_skb_any(skb);
	} else {
		if (last) {
			atomic64_inc(&eth->tx_packets);
			atomic64_add(skb->len, &eth->tx_bytes);
		}
		dev_consume_skb_any(skb);
	}
	tbv_eth_tx_release_slot(eth);
}

static void tbv_eth_tx_done_frag(void *ctx, int status)
{
	tbv_eth_tx_done_frame(ctx, status, false);
}

static void tbv_eth_tx_done_last(void *ctx, int status)
{
	tbv_eth_tx_done_frame(ctx, status, true);
}

static netdev_tx_t tbv_eth_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct tbv_eth *eth = netdev_priv(dev);
	struct tbv_eth_tx_meta m = {};
	struct tbv_rail *rail;
	unsigned int max;
	u32 frames, i;
	int ret;

	if (skb->len < ETH_HLEN || skb->len > TBV_ETH_MAX_PKT)
		goto drop;

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		int start = skb_checksum_start_offset(skb);

		if (start < 0 || start > U16_MAX || skb->csum_offset > U16_MAX)
			goto drop;
		m.csum = (u32)start << 16 | skb->csum_offset;
		m.flags |= TBV_ETH_F_CSUM_PARTIAL;
	}
	/*
	 * A TSO super packet keeps its MSS so the peer can hand it to TCP as a
	 * GSO skb (otherwise TCP sees a 64 KiB segment, mis-estimates rcv_mss
	 * and warns about a "suspect GRO implementation").
	 */
	if (skb_is_gso(skb) && (m.flags & TBV_ETH_F_CSUM_PARTIAL)) {
		unsigned int t = skb_shinfo(skb)->gso_type;

		if (t & SKB_GSO_TCPV4)
			m.flags |= TBV_ETH_F_GSO_TCPV4;
		else if (t & SKB_GSO_TCPV6)
			m.flags |= TBV_ETH_F_GSO_TCPV6;
		if ((m.flags & (TBV_ETH_F_GSO_TCPV4 | TBV_ETH_F_GSO_TCPV6)) &&
		    (t & SKB_GSO_TCP_ECN))
			m.flags |= TBV_ETH_F_GSO_ECN;
		if (m.flags & (TBV_ETH_F_GSO_TCPV4 | TBV_ETH_F_GSO_TCPV6))
			m.gso_size = skb_shinfo(skb)->gso_size;
	}
	m.total = skb->len;
	m.seq = (u32)atomic_inc_return(&eth->tx_seq);
	frames = DIV_ROUND_UP(skb->len, TBV_ETH_CHUNK);

	rail = tbv_eth_get_tx_rail(eth);
	if (!rail)
		goto drop;
	/* A re-HELLO from an older peer can clear CAP_ETH without a down event. */
	if (!(READ_ONCE(rail->remote_caps) & TBV_NATIVE_WIRE_CAP_ETH)) {
		tbv_rail_put(rail);
		goto drop;
	}

	max = READ_ONCE(eth_tx_max);
	if (atomic_add_return(frames, &eth->tx_inflight) + TBV_ETH_MAX_FRAMES >
	    max)
		netif_stop_queue(dev);

	/* One skb reference per frame; the stack's reference is the first. */
	for (i = 1; i < frames; i++)
		skb_get(skb);

	ret = tbv_path_send_eth_frames(&rail->path, skb->len, TBV_ETH_CHUNK,
				       TBV_NATIVE_DATA_HDR_SIZE,
				       tbv_eth_build_hdr, &m,
				       tbv_eth_stage, skb,
				       tbv_eth_tx_done_frag,
				       tbv_eth_tx_done_last);
	tbv_rail_put(rail);
	if (ret) {
		for (i = 1; i < frames; i++)
			kfree_skb(skb);
		for (i = 0; i < frames; i++)
			tbv_eth_tx_release_slot(eth);
		goto drop;
	}

	/* Scheduler runs in process context (see tbv_path_send_eth_frames). */
	queue_work(eth->wq, &eth->kick_work);
	return NETDEV_TX_OK;

drop:
	atomic64_inc(&eth->tx_dropped);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static void tbv_eth_rx_drop_partial(struct tbv_eth *eth,
				    struct tbv_path *path)
{
	if (!path->rx_eth_skb)
		return;
	kfree_skb(path->rx_eth_skb);
	path->rx_eth_skb = NULL;
	atomic64_inc(&eth->rx_dropped);
}

/*
 * Called from tbv_path_rx_complete for each ETH frame. RX completion is
 * serialized per path (process context), so path->rx_eth_* need no lock.
 * The frame buffer is reposted right after, so payload is copied.
 */
void tbv_eth_rx(struct tbv_state *state, struct tbv_path *path,
		const struct tbv_native_data_header *hdr, const void *payload)
{
	struct tbv_eth *eth = state ? state->eth : NULL;
	u32 total = hdr->imm_data;
	u32 off = hdr->frag_offset;
	u32 len = hdr->length;
	bool last = hdr->flags & TBV_NATIVE_DATA_F_LAST;
	struct sk_buff *skb;

	if (!eth)
		return;

	if (off == 0) {
		/* A new packet; anything half-built is lost. */
		tbv_eth_rx_drop_partial(eth, path);
		if (total < ETH_HLEN || total > TBV_ETH_MAX_PKT || !len ||
		    len > total || !netif_running(eth->dev)) {
			atomic64_inc(&eth->rx_dropped);
			return;
		}
		skb = netdev_alloc_skb_ip_align(eth->dev, len);
		if (!skb) {
			atomic64_inc(&eth->rx_dropped);
			return;
		}
		skb_put_data(skb, payload, len);
		path->rx_eth_skb = skb;
		path->rx_eth_off = len;
		path->rx_eth_total = total;
		path->rx_eth_seq = hdr->psn;
	} else {
		struct page *page;

		skb = path->rx_eth_skb;
		if (!skb || off != path->rx_eth_off ||
		    total != path->rx_eth_total || hdr->psn != path->rx_eth_seq ||
		    !len || len > total - off ||
		    skb_shinfo(skb)->nr_frags >= MAX_SKB_FRAGS) {
			if (skb)
				tbv_eth_rx_drop_partial(eth, path);
			else
				atomic64_inc(&eth->rx_dropped);
			return;
		}
		page = alloc_page(GFP_ATOMIC);
		if (!page) {
			tbv_eth_rx_drop_partial(eth, path);
			return;
		}
		memcpy(page_address(page), payload, len);
		skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags, page, 0, len,
				PAGE_SIZE);
		path->rx_eth_off += len;
	}

	if (path->rx_eth_off < total) {
		if (last)
			tbv_eth_rx_drop_partial(eth, path);
		return;
	}
	if (!last) {
		tbv_eth_rx_drop_partial(eth, path);
		return;
	}

	path->rx_eth_skb = NULL;
	if ((hdr->src_qp & TBV_ETH_F_CSUM_PARTIAL) &&
	    !skb_partial_csum_set(skb, hdr->dest_qp >> 16,
				  hdr->dest_qp & 0xffff)) {
		kfree_skb(skb);
		atomic64_inc(&eth->rx_dropped);
		return;
	}
	/* Same as virtio-net GUEST_TSO: a GSO skb the stack re-checks (DODGY). */
	if ((hdr->src_qp & (TBV_ETH_F_GSO_TCPV4 | TBV_ETH_F_GSO_TCPV6)) &&
	    (hdr->src_qp & TBV_ETH_F_CSUM_PARTIAL) && hdr->rkey &&
	    hdr->rkey <= U16_MAX && total > ETH_HLEN + hdr->rkey) {
		struct skb_shared_info *si = skb_shinfo(skb);

		si->gso_size = hdr->rkey;
		si->gso_type = SKB_GSO_DODGY |
			       ((hdr->src_qp & TBV_ETH_F_GSO_TCPV4) ?
				SKB_GSO_TCPV4 : SKB_GSO_TCPV6);
		if (hdr->src_qp & TBV_ETH_F_GSO_ECN)
			si->gso_type |= SKB_GSO_TCP_ECN;
		si->gso_segs = 0;
	}
	skb->protocol = eth_type_trans(skb, eth->dev);
	atomic64_inc(&eth->rx_packets);
	atomic64_add(total, &eth->rx_bytes);
	netif_rx(skb);
}

/* state->lock held. */
static bool tbv_eth_rail_usable(const struct tbv_rail *rail)
{
	return rail->peer && rail->peer->backend == TBV_BACKEND_NATIVE &&
	       !rail->removing &&
	       (rail->remote_caps & TBV_NATIVE_WIRE_CAP_ETH) &&
	       tbv_rail_data_ready(rail);
}

/* state->lock held, eth->tx_rail == NULL. */
static void tbv_eth_take_rail_locked(struct tbv_eth *eth,
				     struct tbv_rail *rail)
{
	unsigned long flags;

	refcount_inc(&rail->refcnt);
	spin_lock_irqsave(&eth->lock, flags);
	eth->tx_rail = rail;
	spin_unlock_irqrestore(&eth->lock, flags);
}

/*
 * Rail up/down edge (from tbv_ibdev_rail_event; callers never hold
 * state->lock). The reference is taken under state->lock, and
 * tbv_peer_remove_rail sets rail->removing under the same lock before its
 * down event, so a rail picked here is always released by that down event.
 */
void tbv_eth_rail_event(struct tbv_state *state, struct tbv_rail *rail,
			bool up)
{
	struct tbv_eth *eth = state ? state->eth : NULL;
	struct tbv_rail *dropped = NULL;
	struct tbv_rail *pick = NULL;
	struct tbv_peer *peer;
	struct tbv_rail *pos;
	unsigned long flags;

	if (!eth || !rail)
		return;

	mutex_lock(&state->lock);
	if (!up) {
		spin_lock_irqsave(&eth->lock, flags);
		if (eth->tx_rail == rail) {
			dropped = rail;
			eth->tx_rail = NULL;
		}
		spin_unlock_irqrestore(&eth->lock, flags);
	}
	if (!eth->tx_rail) {
		if (up && tbv_eth_rail_usable(rail)) {
			pick = rail;
		} else {
			list_for_each_entry(peer, &state->peers, node) {
				list_for_each_entry(pos, &peer->rails, node) {
					if (pos == dropped ||
					    !tbv_eth_rail_usable(pos))
						continue;
					pick = pos;
					goto found;
				}
			}
		}
found:
		if (pick) {
			tbv_eth_take_rail_locked(eth, pick);
			/* pick is only safe to dereference under state->lock. */
			netdev_info(eth->dev, "TX rail peer=%u rail=%u lane=%u\n",
				    pick->peer->peer_id, pick->rail_id,
				    pick->native_lane);
		}
	}
	/*
	 * Carrier is decided and set under state->lock so concurrent up/down
	 * events cannot leave it stale. netif_carrier_on/off do not sleep.
	 */
	if (eth->tx_rail) {
		if (!netif_carrier_ok(eth->dev))
			netif_carrier_on(eth->dev);
	} else if (netif_carrier_ok(eth->dev)) {
		netdev_info(eth->dev, "no usable rail — carrier off\n");
		netif_carrier_off(eth->dev);
	}
	mutex_unlock(&state->lock);

	if (dropped)
		tbv_rail_put(dropped);
}

static int tbv_eth_open(struct net_device *dev)
{
	netif_start_queue(dev);
	return 0;
}

static int tbv_eth_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	return 0;
}

static void tbv_eth_get_stats64(struct net_device *dev,
				struct rtnl_link_stats64 *s)
{
	struct tbv_eth *eth = netdev_priv(dev);

	s->tx_packets = atomic64_read(&eth->tx_packets);
	s->tx_bytes = atomic64_read(&eth->tx_bytes);
	s->tx_dropped = atomic64_read(&eth->tx_dropped);
	s->tx_errors = atomic64_read(&eth->tx_errors);
	s->rx_packets = atomic64_read(&eth->rx_packets);
	s->rx_bytes = atomic64_read(&eth->rx_bytes);
	s->rx_dropped = atomic64_read(&eth->rx_dropped);
}

static const struct net_device_ops tbv_eth_netdev_ops = {
	.ndo_open = tbv_eth_open,
	.ndo_stop = tbv_eth_stop,
	.ndo_start_xmit = tbv_eth_xmit,
	.ndo_get_stats64 = tbv_eth_get_stats64,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static void tbv_eth_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &tbv_eth_netdev_ops;
	/*
	 * Frames are copied with skb_copy_bits (any layout) and checksums are
	 * handed to the peer unfinished, so SG/HW_CSUM/TSO cost nothing here.
	 * ethtool -K can turn them off for comparison.
	 */
	dev->hw_features = NETIF_F_SG | NETIF_F_HW_CSUM | NETIF_F_TSO |
			   NETIF_F_TSO6 | NETIF_F_TSO_ECN;
	dev->features = dev->hw_features;
	netif_set_tso_max_size(dev, SZ_64K);
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = TBV_ETH_MAX_MTU;
	dev->mtu = TBV_ETH_DEF_MTU;
}

int tbv_eth_init(struct tbv_state *state)
{
	struct net_device *dev;
	struct tbv_eth *eth;
	const char *sys_uuid;
	u8 mac[ETH_ALEN];
	u32 h;
	int ret;

	if (!eth_enable)
		return 0;

	dev = alloc_netdev(sizeof(*eth), eth_ifname,
			   strchr(eth_ifname, '%') ? NET_NAME_ENUM :
						     NET_NAME_USER,
			   tbv_eth_setup);
	if (!dev)
		return -ENOMEM;

	eth = netdev_priv(dev);
	eth->state = state;
	eth->dev = dev;
	spin_lock_init(&eth->lock);
	INIT_WORK(&eth->kick_work, tbv_eth_kick_work);
	eth->wq = alloc_workqueue("tbv_eth", WQ_UNBOUND | WQ_HIGHPRI, 0);
	if (!eth->wq) {
		free_netdev(dev);
		return -ENOMEM;
	}

	/*
	 * Stable per host across reloads: locally administered, from the
	 * hostname and the DMI system UUID (distinct even if hostnames match).
	 */
	h = jhash(init_utsname()->nodename,
		  strnlen(init_utsname()->nodename, __NEW_UTS_LEN), 0x74626565);
	sys_uuid = dmi_get_system_info(DMI_PRODUCT_UUID);
	if (sys_uuid)
		h = jhash(sys_uuid, strlen(sys_uuid), h);
	mac[0] = 0x0a;
	mac[1] = 0xbe;
	mac[2] = h >> 24;
	mac[3] = h >> 16;
	mac[4] = h >> 8;
	mac[5] = h;
	eth_hw_addr_set(dev, mac);

	netif_carrier_off(dev);
	ret = register_netdev(dev);
	if (ret) {
		destroy_workqueue(eth->wq);
		free_netdev(dev);
		return ret;
	}

	state->eth = eth;
	netdev_info(dev, "tbv over ether: mtu %u mac %pM (carrier follows rails with CAP_ETH)\n",
		    dev->mtu, dev->dev_addr);
	return 0;
}

/* After tbv_services_stop: every path is destroyed, so no ETH skb is queued. */
void tbv_eth_exit(struct tbv_state *state)
{
	struct tbv_eth *eth = state ? state->eth : NULL;
	struct tbv_rail *rail;
	unsigned long flags;

	if (!eth)
		return;

	unregister_netdev(eth->dev);
	cancel_work_sync(&eth->kick_work);
	destroy_workqueue(eth->wq);

	mutex_lock(&state->lock);
	spin_lock_irqsave(&eth->lock, flags);
	rail = eth->tx_rail;
	eth->tx_rail = NULL;
	spin_unlock_irqrestore(&eth->lock, flags);
	state->eth = NULL;
	mutex_unlock(&state->lock);
	if (rail)
		tbv_rail_put(rail);

	free_netdev(eth->dev);
}
