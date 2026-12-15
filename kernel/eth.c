// SPDX-License-Identifier: GPL-2.0
/*
 * tbv over ether (2026-12-14, experiment): an Ethernet net_device whose
 * frames ride the native tbv rails as TBV_NATIVE_DATA_OP_ETH data frames,
 * so IP shares the NHI rings that RDMA already owns instead of needing
 * thunderbolt_net and its own ring.
 *
 * Phase 1 scope: one frame per packet (MTU = 4048 - 14), one TX rail at a
 * time (the first usable one; the next usable rail takes over when it goes
 * down), FIFO behind queued RDMA frames, no offloads. Point-to-point: every
 * usable native rail is assumed to reach the same remote host.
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

static unsigned int eth_tx_max = 256;
module_param(eth_tx_max, uint, 0644);
MODULE_PARM_DESC(eth_tx_max,
		 "Queued+in-flight ETH frames before the netdev queue stops (default: 256)");

#define TBV_ETH_MAX_FRAME	TBV_NATIVE_DATA_MAX_PAYLOAD
#define TBV_ETH_MAX_MTU		(TBV_ETH_MAX_FRAME - ETH_HLEN)

struct tbv_eth {
	struct tbv_state *state;
	struct net_device *dev;
	/* tx_rail is written under state->lock + lock; xmit reads under lock. */
	spinlock_t lock;
	struct tbv_rail *tx_rail;	/* holds one rail reference */
	struct work_struct kick_work;
	atomic_t tx_inflight;
	atomic64_t tx_packets;
	atomic64_t tx_bytes;
	atomic64_t tx_dropped;
	atomic64_t tx_errors;
	atomic64_t rx_packets;
	atomic64_t rx_bytes;
	atomic64_t rx_dropped;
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

static void tbv_eth_kick_work(struct work_struct *work)
{
	struct tbv_eth *eth = container_of(work, struct tbv_eth, kick_work);
	struct tbv_rail *rail = tbv_eth_get_tx_rail(eth);

	if (!rail)
		return;
	tbv_path_kick_tx(&rail->path);
	tbv_rail_put(rail);
}

/* tbv_path_tx_stage_fn: copy the whole Ethernet frame after the 48-byte header. */
static int tbv_eth_stage(void *ctx, u32 cookie, void *dst, u32 len)
{
	struct sk_buff *skb = ctx;

	if (len != skb->len)
		return -EINVAL;
	return skb_copy_bits(skb, 0, dst, len);
}

static void tbv_eth_tx_release_slot(struct tbv_eth *eth)
{
	unsigned int max = READ_ONCE(eth_tx_max);

	if (atomic_dec_return(&eth->tx_inflight) < max / 2 + 1 &&
	    netif_queue_stopped(eth->dev))
		netif_wake_queue(eth->dev);
}

/* tbv_path_tx_done_fn: frame sent (status 0), failed, or flushed with its path. */
static void tbv_eth_tx_done(void *ctx, int status)
{
	struct sk_buff *skb = ctx;
	struct tbv_eth *eth = netdev_priv(skb->dev);

	if (!status) {
		atomic64_inc(&eth->tx_packets);
		atomic64_add(skb->len, &eth->tx_bytes);
		dev_consume_skb_any(skb);
	} else {
		atomic64_inc(&eth->tx_errors);
		dev_kfree_skb_any(skb);
	}
	tbv_eth_tx_release_slot(eth);
}

static netdev_tx_t tbv_eth_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct tbv_eth *eth = netdev_priv(dev);
	struct tbv_native_data_header hdr = {};
	u8 hbuf[TBV_NATIVE_DATA_HDR_SIZE];
	struct tbv_rail *rail;
	unsigned int max;
	int ret;

	if (skb->len < ETH_HLEN || skb->len > TBV_ETH_MAX_FRAME)
		goto drop;

	hdr.opcode = TBV_NATIVE_DATA_OP_ETH;
	hdr.flags = TBV_NATIVE_DATA_F_LAST;
	hdr.length = skb->len;
	if (tbv_native_data_build_header(hbuf, sizeof(hbuf), &hdr) < 0)
		goto drop;

	rail = tbv_eth_get_tx_rail(eth);
	if (!rail)
		goto drop;
	/* A re-HELLO from an older peer can clear CAP_ETH without a down event. */
	if (!(READ_ONCE(rail->remote_caps) & TBV_NATIVE_WIRE_CAP_ETH)) {
		tbv_rail_put(rail);
		goto drop;
	}

	max = READ_ONCE(eth_tx_max);
	if (atomic_inc_return(&eth->tx_inflight) >= max)
		netif_stop_queue(dev);

	ret = tbv_path_send_staged_atomic(&rail->path, hbuf, sizeof(hbuf),
					  sizeof(hbuf) + skb->len,
					  tbv_eth_stage, skb,
					  tbv_eth_tx_done, skb);
	tbv_rail_put(rail);
	if (ret) {
		tbv_eth_tx_release_slot(eth);
		goto drop;
	}

	/* Scheduler runs in process context (see tbv_path_send_staged_atomic). */
	queue_work(system_highpri_wq, &eth->kick_work);
	return NETDEV_TX_OK;

drop:
	atomic64_inc(&eth->tx_dropped);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

/* Called from tbv_path_rx_complete (process context) for each ETH frame. */
void tbv_eth_rx(struct tbv_state *state, const void *frame, u32 len)
{
	struct tbv_eth *eth = state ? state->eth : NULL;
	struct sk_buff *skb;

	if (!eth)
		return;
	if (len < ETH_HLEN || !netif_running(eth->dev)) {
		atomic64_inc(&eth->rx_dropped);
		return;
	}

	skb = netdev_alloc_skb_ip_align(eth->dev, len);
	if (!skb) {
		atomic64_inc(&eth->rx_dropped);
		return;
	}
	skb_put_data(skb, frame, len);
	skb->protocol = eth_type_trans(skb, eth->dev);
	atomic64_inc(&eth->rx_packets);
	atomic64_add(len, &eth->rx_bytes);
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
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = TBV_ETH_MAX_MTU;
	dev->mtu = TBV_ETH_MAX_MTU;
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
