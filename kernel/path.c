// SPDX-License-Identifier: GPL-2.0

#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/thunderbolt.h>
#include <linux/timekeeping.h>

#include "../proto/native_data.h"
#include "tbv.h"

#define TBV_NATIVE_RING_SIZE 1024
/* Apple-originated bursts can exhaust a 256-entry RX ring before credits
 * recycle. 1024 entries passed checked Mac-to-Linux UC bursts beyond one full
 * ring while keeping per-direction buffer cost modest.
 */
#define TBV_APPLE_RING_SIZE 1024
#define TBV_DATA_FRAME_SIZE SZ_4K
/* Most payload frames in one raw sub-stream (2 MiB of 4 KiB pages). */
#define TBV_PATH_RAW_SUB_FRAMES 512
#define TBV_CONTROL_FRAME_SIZE 256
/* Max ETH frames waiting on one path's tx_eth_queue. */
#define TBV_ETH_QUEUE_LIMIT 512
#define TBV_CONTROL_QUEUE_MULTIPLIER 4
#define TBV_DATA_CREDIT_CONTROL_RESERVE 256
/*
 * 2026-12-15: under 4-ring bidirectional saturation the native RX rings lost
 * frames (data and PATH_CREDIT; data credits leaked 28-259 of 768 per path).
 * Data frames are bounded by credits, control frames are not: a few ms of
 * RX-processing stall let ACK/credit frames fill the 256-frame reserve.
 * native_rx_ring_size grows the RX ring while the data window stays at
 * TBV_DATA_CREDIT_WINDOW_MAX, so all the extra slots are reserve.
 */
#define TBV_DATA_CREDIT_WINDOW_MAX 768
static uint native_rx_ring_size = TBV_NATIVE_RING_SIZE;
module_param(native_rx_ring_size, uint, 0444);
MODULE_PARM_DESC(native_rx_ring_size,
		 "Native RX ring frames, 256-4096 (default 1024). The data credit window stays <= 768, the rest is reserve for control frames");
#define TBV_DATA_TX_MAX_INFLIGHT 32
#define TBV_TX_POLL_DELAY_MS 1
#define TBV_RX_SUPP_POLL_DELAY_MS 1
#define TBV_RX_SUPP_POLL_WINDOW_MS 16
/*
 * Raw-stream zcopy serializes each DMA path, so several QPs sharing a rail can
 * briefly queue a full TX-depth worth of packetized WRs behind one active
 * stream. Keep enough metadata headroom for qps=8/TX-depth=16/1 MiB WRITE and
 * qps=4/TX-depth=128/64 KiB without reporting a false SQ-full error.
 */
#define TBV_DATA_QUEUE_MULTIPLIER 64
#define TBV_DATA_PACKET_POOL_LIMIT 1024

typedef int (*tbv_ring_throttling_fn)(struct tb_ring *ring,
				      unsigned int interval_nsec);

extern int tb_ring_throttling(struct tb_ring *ring,
			      unsigned int interval_nsec);

static uint nhi_interrupt_throttle_ns;
module_param(nhi_interrupt_throttle_ns, uint, 0644);
MODULE_PARM_DESC(nhi_interrupt_throttle_ns,
		 "NHI interrupt throttling interval for TBV data rings in ns; 0 disables ring throttling");

/*
 * 송신 완료 인터럽트 묶기(2026-11-14). 데이터 링은 묶기가 꺼져 있어 송신 프레임마다 완료 인터럽트가 온다
 * (1케이블 11 Gb/s 에서 초당 33.6만 번, 시스템 events kworker 가 그때마다 깨어 ring_work 로 처리 — 송신 노드 CPU 34 %).
 * 송신 완료는 스테이징 프레임을 돌려주고 다음 프레임을 올리는 일뿐이고 verbs 완료는 ACK(수신)로 나므로
 * TX 링 벡터만 묶는다. NHI 의 throttling 은 인터럽트 사이 최소 간격이라 드문 송신(지연 시험·AR)은 바로 온다.
 * 링을 시작할 때 적용(다음 path 시작 때부터). 0 = nhi_interrupt_throttle_ns 를 따른다(기본 0 = 묶지 않음).
 */
static uint tx_irq_throttle_ns;
module_param(tx_irq_throttle_ns, uint, 0644);
MODULE_PARM_DESC(tx_irq_throttle_ns,
		 "NHI interrupt throttling interval for the TBV TX data ring vector only, in ns (256 ns granularity). 0 = use nhi_interrupt_throttle_ns. Applied when a path starts.");

static tbv_ring_throttling_fn tbv_ring_throttling;

void tbv_path_init_optional_symbols(void)
{
	tbv_ring_throttling = symbol_get(tb_ring_throttling);
	if (tbv_ring_throttling)
		pr_info("using optional tb_ring_throttling() helper\n");
	else
		pr_info("optional tb_ring_throttling() helper unavailable; using stock NHI interrupt throttling\n");
}

void tbv_path_exit_optional_symbols(void)
{
	if (!tbv_ring_throttling)
		return;

	symbol_put(tb_ring_throttling);
	tbv_ring_throttling = NULL;
}

static bool apple_tx_raw_mode;
module_param(apple_tx_raw_mode, bool, 0644);
MODULE_PARM_DESC(apple_tx_raw_mode,
		 "Use RAW descriptors for Apple-compatible TX rings; default keeps FRAME descriptors");

static bool apple_tx_e2e;
module_param(apple_tx_e2e, bool, 0644);
MODULE_PARM_DESC(apple_tx_e2e,
		 "Enable E2E flow control on Apple-compatible TX rings");

/*
 * 2026-12-18 (test): Y = 2b88866's equal sub-streams (a multiple of the
 * path count, first path turning with the PSN; a 1-1.5 MiB message is
 * split too). N = f8e0913's split (sub-streams of up to sub_max frames,
 * from paths[0]; such a message stays one sub-stream). Under GPU memory
 * load striped messages lost a frame on 12-18 (dsr-rnr); this tells the
 * two splits apart without a reload.
 */
/*
 * 2026-12-18: frames of a raw stream carry no header, so one lost frame
 * shifts the rest of the stream and swallows the next header (seen under GPU
 * memory load with striped messages, dsr-rnr). With raw_resync any frame
 * that carries a tbv header (magic, version and header size: a 64-bit
 * signature raw payload practically never starts with) ends the stream and
 * is then handled as a framed frame (raw header, control, ACK, another QP's
 * data); the broken message is invalidated (striped: the retransmission
 * rewrites it) or failed (in order: fail-stop), see tbv_ibdev_rx_raw_broken.
 * A frame that fails header parsing still returns its data credit (each one
 * leaked a credit before: 167/768 left on one lane after a few failures).
 */
bool tbv_raw_resync = true;
module_param_named(raw_resync, tbv_raw_resync, bool, 0644);
MODULE_PARM_DESC(raw_resync,
		 "Recover from a lost raw-stream frame: a frame carrying a tbv header ends the stream, the broken message is invalidated (striped) or failed (in order), unparsable payload frames return their credit, bad striped fragments get no error ACK. Default Y; read per frame (2026-12-18).");

/*
 * 2026-12-18 test9: an RX descriptor the NHI marked RING_DESC_CRC_ERROR or
 * RING_DESC_BUFFER_OVERRUN carries untrustworthy contents. Before, such a
 * frame was only counted and then processed: a full-length (4096 B)
 * CRC-flagged raw payload frame was placed as data, silently (B 15:26:52,
 * one Gufo answer changed). With Y it is treated as LOST: never placed or
 * parsed for its contents; inside a raw stream the stream ends and the
 * message is reported broken (striped: invalidated, the sender's retransmit
 * rewrites it; in order: failed, fail-stop); its RX data credit is returned
 * as if it had been processed. Meant together with raw_resync=Y (the frames
 * after a dropped raw header are then dropped with their credit).
 */
static bool rx_drop_flagged = true;
module_param(rx_drop_flagged, bool, 0644);
MODULE_PARM_DESC(rx_drop_flagged,
		 "Drop RX frames whose NHI descriptor reports CRC error or buffer overrun as lost (raw stream ends, message invalidated/failed, credit returned). Only acts while raw_resync=Y. Default Y; N = process them as data like before test9 (2026-12-18).");

static bool raw_stripe_equal = true;
module_param(raw_stripe_equal, bool, 0644);
MODULE_PARM_DESC(raw_stripe_equal,
		 "Striped raw SENDs: Y equal sub-streams over all paths (2b88866, default), N up to sub_max frames each from the first path (f8e0913). Read per post (test, 2026-12-18).");

static bool apple_rx_raw_mode;
module_param(apple_rx_raw_mode, bool, 0644);
MODULE_PARM_DESC(apple_rx_raw_mode,
		 "Compatibility no-op: Apple RAW RX is disabled because raw descriptor boundaries are not yet message-safe");

static uint native_tx_max_inflight = TBV_DATA_TX_MAX_INFLIGHT;
module_param(native_tx_max_inflight, uint, 0644);
MODULE_PARM_DESC(native_tx_max_inflight,
		 "Maximum native data TX descriptors posted per path before waiting for completions; 0 disables native throttling");

/*
 * hot-poll 손포팅(2026-10-21) — 근거: ftrace 프로파일에서 프레임당 비용이 지배적이었다.
 *   tbv_path_rx_complete 909만회(16.6%), tbv_path_schedule_tx 981만회,
 *   tbv_path_queue_delayed_work 913만회 vs 실제 복사 1.9%.
 * NHI 프레임 콜백이 커널 "events" kworker(NORMAL 우선순위) 홉을 거치므로 프레임당 그 비용이 붙는다.
 * mode 2(HOT) = delay 0 으로 재무장해 모듈 자신의 WQ_HIGHPRI 워크큐에서 연속 폴링 → kworker 홉 우회.
 * 트래픽이 흐르는 동안 코어 하나를 태운다(opt-in).
 * 업스트림 fork 의 hot-poll.patch 는 우리 리비전에 적용되지 않아(hunk 1·7 실패) 손포팅했다.
 * **native 한정**: Apple 백엔드 RX 프레임은 per-message 시퀀스가 없어 완료 소스를 하나로 유지해야 한다
 * (기존 주석의 근거). native 는 PSN 기반이고 TX 폴링도 이미 native 한정으로 켜져 있다.
 */
static int rx_supp_poll = -1;
module_param(rx_supp_poll, int, 0644);
MODULE_PARM_DESC(rx_supp_poll,
		 "RX 보조 완료 폴링: -1 auto(native 만, 기본), 0 off, 1 on(1ms 주기), 2 HOT(delay-0 재무장, WQ_HIGHPRI, kworker 홉 우회 — 코어 1개 소비). 다음 path 시작 때 적용.");

static int tx_progress_poll = -1;
module_param(tx_progress_poll, int, 0644);
MODULE_PARM_DESC(tx_progress_poll,
		 "TX 진행 폴링: -1 auto(native 만, 기본), 0 off, 1 on(1ms 주기), 2 HOT(delay-0 재무장). 다음 path 시작 때 적용.");

/*
 * 받은 프레임을 어디서 마무리하나(2026-11-07).
 * 기본 NHI 경로(start_poll 없음)는 인터럽트를 받은 CPU 의 시스템 작업 큐(events, nice 0) kworker 가 ring_work 로
 * 프레임 콜백을 부른다. 그 CPU 에서 바쁘게 도는 nice 0 스레드와는 3 ms 스케줄러 조각으로 CPU 를 나눠 쓰고,
 * 같은 events 풀에 1 초마다 9–13 ms CPU 를 쓰는 다른 작업이 앉으면 그동안 받은 메시지가 기다린다
 * (llm-engine-for-libtbvcoll fixcost/lnk-1107: 2노드 AR 의 2.9 ms·7–12 ms 늦음).
 * 링에 start_poll 을 주면 인터럽트는 링을 가리고 이 모듈의 작업만 건다. 작업이 tb_ring_poll 로 프레임을 꺼내 같은
 * 콜백을 부르고, 다 비면 tb_ring_poll_complete 로 인터럽트를 다시 연다(thunderbolt_net 의 NAPI 와 같은 꼴).
 * 완료 소스는 이 작업 하나뿐이라(같은 work 는 겹쳐 돌지 않음) 프레임 순서는 그대로다. rx_supp_poll 과는 같이 쓰지 않는다.
 */
static int rx_wq_poll = -1;
module_param(rx_wq_poll, int, 0644);
MODULE_PARM_DESC(rx_wq_poll,
		 "RX 프레임 마무리: -1 auto(native 면 1, 기본), 0 기본 NHI 경로(events kworker), 1 CPU 별 높은 우선순위 작업 큐(system_highpri_wq), 2 이 모듈의 작업 큐(WQ_UNBOUND|WQ_HIGHPRI). 다음 path 시작 때 적용.");

#define TBV_RX_WQ_BUDGET 256

/*
 * 받기 작업이 링을 다 비운 뒤 바로 인터럽트를 열지 않고 잠깐 더 보는 시간(2026-11-14).
 * 데이터 링은 인터럽트 묶기가 꺼져 있어(nhi_interrupt_throttle_ns=0) 프레임마다 인터럽트가 온다
 * (1018 실측: 수신 링 27.1 만 번/s, 4 KiB 프레임 28.0 만 개/s). rx_wq_poll 1/2 에서는 그때마다
 * 인터럽트 가리기(MMIO 읽기+쓰기) → 작업자 깨우기 → 프레임 1개 → 인터럽트 열기(MMIO 읽기+쓰기)가 되풀이되어
 * 연속 스트림에서 받기 작업이 코어 1개를 채우고(tbv_ibdev kworker 합 ≈100%) 케이블·방향당 ≈9.2 Gb/s 에 묶였다
 * (llm-engine-for-libtbvcoll fixcost/rxwq-ab-1114). 마지막 프레임 뒤 이 시간 안에 다음 프레임이 끝나면
 * 인터럽트를 가린 채 이어서 처리한다(NAPI 바쁜 폴링과 같은 꼴). 매 작업 시작 때 읽으므로 바로 바뀐다. 0 = 11-07 동작.
 */
static uint rx_wq_spin_ns = 10000;
module_param(rx_wq_spin_ns, uint, 0644);
MODULE_PARM_DESC(rx_wq_spin_ns,
		 "rx_wq_poll 1/2 에서 링이 빈 뒤 인터럽트를 열기 전에 더 볼 시간(ns, 기본 10000). 0 = 바로 연다. 바로 적용.");

struct tbv_data_frame {
	struct ring_frame frame;
	struct tbv_path *path;
	struct list_head free_node;
	void *buf;
	dma_addr_t dma;
	struct tbv_tx_packet *packet;
	tbv_path_tx_done_fn done;
	void *done_ctx;
	bool tx;
};

struct tbv_tx_packet {
	struct list_head node;
	struct tbv_path *path;
	u8 *buf;
	u32 len;
	struct ring_frame frame;
	dma_addr_t dma;
	tbv_path_tx_done_fn done;
	void *done_ctx;
	void *owner_ctx;
	u8 sof;
	u8 eof;
	u32 start_credit_group_frames;
	/* raw_stream_start: frames of this raw (sub-)stream, header included */
	u32 raw_group_frames;
	unsigned long queued_jiffies;
	bool control;
	bool pooled;
	bool queued;
	bool inflight;
	bool zcopy;
	bool unmap_dma;
	bool raw_stream_start;
	bool raw_stream_end;
	bool raw_stream_counted;
	/* Counted in path->data_tx_enqueued, not yet completed or dropped. */
	bool enq_counted;
	bool eth;	/* queued on tx_eth_queue (tbv over ether) */
	/* stage != NULL: buf 없음, 머리(stage_hdr_len 바이트)는 control_buf 에, 나머지는 스테이징 때 stage() 로 */
	tbv_path_tx_stage_fn stage;
	void *stage_ctx;
	u32 stage_cookie;
	u8 stage_hdr_len;
	u8 control_buf[TBV_CONTROL_FRAME_SIZE];
};

static u32 tbv_frame_len(const struct ring_frame *frame)
{
	return frame->size ? frame->size : (u32)TBV_DATA_FRAME_SIZE;
}

static struct tbv_state *tbv_path_state(struct tbv_path *path)
{
	return path->rail && path->rail->peer ? path->rail->peer->state : NULL;
}

static u32 tbv_path_control_packet_count(const struct tbv_path *path)
{
	u32 count = path->cfg.tx_ring_size * TBV_CONTROL_QUEUE_MULTIPLIER;

	return clamp_t(u32, count, 64, 4096);
}

static u32 tbv_path_tx_inflight_limit(const struct tbv_path *path)
{
	u32 limit = TBV_DATA_TX_MAX_INFLIGHT;

	if (path->rail && path->rail->peer &&
	    path->rail->peer->backend == TBV_BACKEND_NATIVE)
		limit = READ_ONCE(native_tx_max_inflight);
	if (!limit)
		return 0;

	return clamp_t(u32, limit, 1, path->cfg.tx_ring_size);
}

static u32 tbv_path_data_packet_count(const struct tbv_path *path)
{
	u32 count = path->cfg.tx_ring_size * TBV_DATA_QUEUE_MULTIPLIER;

	return min_t(u32, count, TBV_DATA_PACKET_POOL_LIMIT);
}

static u32 tbv_path_tx_control_frame_reserve(const struct tbv_path *path)
{
	u32 reserve;

	if (path->tx_frame_count <= 1)
		return 0;

	reserve = path->tx_frame_count / 4;
	return clamp_t(u32, reserve, 1, TBV_DATA_CREDIT_CONTROL_RESERVE);
}

static int tbv_path_configure_ring_throttling(struct tbv_path *path)
{
	u32 interval = READ_ONCE(nhi_interrupt_throttle_ns);
	u32 tx_interval = READ_ONCE(tx_irq_throttle_ns) ?: interval;
	int ret;

	if (!tbv_ring_throttling) {
		if (interval || tx_interval)
			pr_warn_once("nhi_interrupt_throttle_ns/tx_irq_throttle_ns require a kernel exporting tb_ring_throttling(); ignoring %u/%u ns\n",
				     interval, tx_interval);
		return 0;
	}

	ret = tbv_ring_throttling(path->tx_ring, tx_interval);
	if (ret) {
		pr_warn("TX ring throttling interval %u ns failed ret=%d\n",
			tx_interval, ret);
		return ret;
	}
	if (tx_interval != interval)
		pr_info("TX ring hop %d interrupt throttling %u ns (RX %u ns)\n",
			path->tx_ring->hop, tx_interval, interval);

	ret = tbv_ring_throttling(path->rx_ring, interval);
	if (ret) {
		pr_warn("RX ring throttling interval %u ns failed ret=%d\n",
			interval, ret);
		return ret;
	}

	return 0;
}

static void tbv_path_tx_packet_release(struct tbv_tx_packet *packet, int status)
{
	struct tbv_path *path = packet->path;
	unsigned long flags;

	if (packet->enq_counted) {
		packet->enq_counted = false;
		atomic64_inc(&path->data_tx_dropped);
	}

	if (packet->zcopy && packet->unmap_dma) {
		struct device *dma_dev = tb_ring_dma_device(path->tx_ring);

		if (tbv_dma_device_ready(dma_dev))
			dma_unmap_page(dma_dev, packet->dma, packet->len,
				       DMA_TO_DEVICE);
		else
			pr_warn_ratelimited("TX ring DMA device is not ready for zcopy unmapping\n");
	}

	if (packet->done)
		packet->done(packet->done_ctx, status);

	packet->done = NULL;
	packet->done_ctx = NULL;
	packet->owner_ctx = NULL;
	packet->len = 0;
	packet->start_credit_group_frames = 0;
	packet->queued_jiffies = 0;
	packet->queued = false;
	packet->inflight = false;

	if (packet->zcopy) {
		kfree(packet);
		return;
	}

	if (!packet->control && packet->pooled) {
		spin_lock_irqsave(&path->tx_lock, flags);
		list_add_tail(&packet->node, &path->tx_data_free);
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return;
	}

	if (!packet->control) {
		kfree(packet->buf);
		kfree(packet);
		return;
	}
	if (!packet->pooled) {
		kfree(packet);
		return;
	}

	packet->buf = packet->control_buf;
	spin_lock_irqsave(&path->tx_lock, flags);
	list_add_tail(&packet->node, &path->tx_control_free);
	spin_unlock_irqrestore(&path->tx_lock, flags);
}

static void tbv_path_schedule_tx(struct tbv_path *path);
static void tbv_path_tx_poll_work(struct work_struct *work);
static void tbv_path_rx_supp_poll_work(struct work_struct *work);
static void tbv_path_rx_wq_work(struct work_struct *work);

static bool tbv_path_progress_poll_enabled(const struct tbv_path *path)
{
	if (!path->rail || !path->rail->peer)
		return false;

	/*
	 * Apple FA57 has no transport-level ACK. Early local TX polling can open
	 * the verbs SQ window before macOS has consumed the previous SEND group.
	 * Use normal NHI TX callbacks for Apple and reserve polling for native.
	 */
	if (READ_ONCE(tx_progress_poll) == 0)
		return false;
	if (READ_ONCE(tx_progress_poll) > 0)
		return true;
	return path->rail->peer->backend == TBV_BACKEND_NATIVE;
}

/* RX 보조 폴링 활성 여부. auto(-1) 는 native 한정. */
static bool tbv_path_rx_supp_poll_enabled(const struct tbv_path *path)
{
	int mode = READ_ONCE(rx_supp_poll);

	if (!path->rail || !path->rail->peer)
		return false;
	if (mode == 0)
		return false;
	if (mode > 0)	/* 1/2 는 명시적 opt-in */
		return path->rail->peer->backend == TBV_BACKEND_NATIVE;
	return false;	/* auto = 기존 보수적 동작(off) 유지 */
}

/* RX 를 이 모듈의 작업에서 마무리할지(rx_wq_poll). native 한정 — Apple 경로는 바꾸지 않는다. */
static struct workqueue_struct *tbv_path_rx_wq_select(struct tbv_path *path)
{
	struct tbv_state *state = tbv_path_state(path);
	int mode = READ_ONCE(rx_wq_poll);

	if (!path->rail || !path->rail->peer || mode == 0 ||
	    path->rail->peer->backend != TBV_BACKEND_NATIVE)
		return NULL;
	if (mode == 2 && state && state->workqueue)
		return state->workqueue;
	return system_highpri_wq;
}

/* NHI 인터럽트(하드 IRQ, nhi->lock·ring->lock 잡힘)에서: 링 인터럽트는 이미 가려졌다. 작업만 건다. */
static void tbv_path_rx_start_poll(void *data)
{
	struct tbv_path *path = data;

	if (!READ_ONCE(path->rx_wq_stopping))
		queue_work(path->rx_wq, &path->rx_wq_work);
}

static bool tbv_path_rx_supp_poll_hot(void)
{
	return READ_ONCE(rx_supp_poll) == 2;
}

static bool tbv_path_tx_poll_hot(void)
{
	return READ_ONCE(tx_progress_poll) == 2;
}

static void tbv_path_queue_delayed_work(struct tbv_path *path,
					struct delayed_work *work,
					unsigned long delay)
{
	struct tbv_state *state = tbv_path_state(path);

	if (state && state->workqueue)
		queue_delayed_work(state->workqueue, work, delay);
	else
		schedule_delayed_work(work, delay);
}

static void tbv_path_queue_tx_poll(struct tbv_path *path, unsigned long delay)
{
	if (!path->tx_poll_enabled || !path->tx_ring)
		return;

	tbv_path_queue_delayed_work(path, &path->tx_poll_work, delay);
}

static void tbv_path_queue_rx_supp_poll(struct tbv_path *path,
					unsigned long delay)
{
	if (!path->rx_supp_poll_enabled || !path->rx_ring)
		return;

	WRITE_ONCE(path->rx_supp_poll_until,
		   jiffies + msecs_to_jiffies(TBV_RX_SUPP_POLL_WINDOW_MS));
	tbv_path_queue_delayed_work(path, &path->rx_supp_poll_work,
				    tbv_path_rx_supp_poll_hot() ? 0 : delay);
}

static void tbv_path_atomic64_max_ms(atomic64_t *counter, u64 value)
{
	s64 old;

	if (value > S64_MAX)
		value = S64_MAX;

	for (;;) {
		old = atomic64_read(counter);
		if (old >= (s64)value)
			return;
		if (atomic64_cmpxchg(counter, old, (s64)value) == old)
			return;
	}
}

static u32 tbv_path_data_credit_window(u32 rx_ring_size)
{
	u32 credits;

	if (!rx_ring_size)
		return 0;

	if (rx_ring_size <= TBV_DATA_CREDIT_CONTROL_RESERVE)
		credits = rx_ring_size / 2;
	else
		credits = rx_ring_size - TBV_DATA_CREDIT_CONTROL_RESERVE;

	if (credits > TBV_DATA_CREDIT_WINDOW_MAX)
		credits = TBV_DATA_CREDIT_WINDOW_MAX;
	if (credits > TBV_NATIVE_DATA_CREDIT_BATCH)
		credits -= credits % TBV_NATIVE_DATA_CREDIT_BATCH;
	if (!credits)
		credits = 1;

	return credits;
}

void tbv_path_set_remote_rx_capacity(struct tbv_path *path, u32 rx_ring_size)
{
	unsigned long flags;
	u32 credits;

	if (!path)
		return;

	credits = tbv_path_data_credit_window(rx_ring_size);
	spin_lock_irqsave(&path->tx_lock, flags);
	path->tx_remote_data_credit_max = credits;
	path->tx_remote_data_credits = credits;
	path->rx_data_credit_pending = 0;
	spin_unlock_irqrestore(&path->tx_lock, flags);

	tbv_path_schedule_tx(path);
}

void tbv_path_add_remote_rx_credits(struct tbv_path *path, u32 credits)
{
	struct tbv_state *state;
	unsigned long flags;
	u32 accepted = 0;
	u32 old;
	u32 new;

	if (!path || !credits)
		return;

	state = tbv_path_state(path);
	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->tx_remote_data_credit_max) {
		old = path->tx_remote_data_credits;
		if (old >= path->tx_remote_data_credit_max)
			new = path->tx_remote_data_credit_max;
		else if (credits > path->tx_remote_data_credit_max - old)
			new = path->tx_remote_data_credit_max;
		else
			new = old + credits;
		path->tx_remote_data_credits = new;
		accepted = new - old;
	}
	spin_unlock_irqrestore(&path->tx_lock, flags);

	if (!accepted)
		return;

	if (state)
		atomic64_add(accepted, &state->data_tx_credit_received);
	atomic64_add(accepted, &path->data_tx_credit_received);
	tbv_path_schedule_tx(path);
}

static int tbv_path_send_rx_credit(struct tbv_path *path, u32 credits)
{
	struct tbv_native_data_header hdr = {};
	u8 frame[TBV_NATIVE_DATA_HDR_SIZE];
	int len;

	bool cum = path->rail &&
		   (READ_ONCE(path->rail->remote_caps) &
		    TBV_NATIVE_WIRE_CAP_CREDIT_CUM);
	int ret;

	hdr.opcode = TBV_NATIVE_DATA_OP_PATH_CREDIT;
	hdr.imm_data = credits;
	if (cum) {
		/* Called from RX completion only, so rx_credit_cum_sent is serialized. */
		hdr.flags = TBV_NATIVE_DATA_F_CREDIT_CUM;
		hdr.remote_addr = path->rx_credit_cum_sent + credits;
	}

	len = tbv_native_data_build_header(frame, sizeof(frame), &hdr);
	if (len < 0)
		return len;

	ret = tbv_path_send(path, frame, len, TBV_PATH_SEND_CONTROL, NULL, NULL);
	if (!ret && cum)
		path->rx_credit_cum_sent += credits;
	return ret;
}

static void tbv_path_return_rx_data_credit(struct tbv_path *path, u32 credits)
{
	struct tbv_state *state;
	unsigned long flags;
	u32 threshold;
	u32 pending;
	u32 send = 0;
	int ret;

	if (!path || !credits)
		return;

	state = tbv_path_state(path);
	threshold = tbv_native_data_credit_return_threshold(
		tbv_path_data_credit_window(path->cfg.rx_ring_size));
	spin_lock_irqsave(&path->tx_lock, flags);
	pending = path->rx_data_credit_pending;
	if (credits > U32_MAX - pending)
		pending = U32_MAX;
	else
		pending += credits;
	if (pending >= threshold) {
		send = pending;
		pending = 0;
	}
	path->rx_data_credit_pending = pending;
	spin_unlock_irqrestore(&path->tx_lock, flags);

	if (!send)
		return;

	ret = tbv_path_send_rx_credit(path, send);
	if (ret) {
		spin_lock_irqsave(&path->tx_lock, flags);
		pending = path->rx_data_credit_pending;
		if (send > U32_MAX - pending)
			path->rx_data_credit_pending = U32_MAX;
		else
			path->rx_data_credit_pending = pending + send;
		spin_unlock_irqrestore(&path->tx_lock, flags);
		if (state)
			atomic64_inc(&state->data_rx_credit_send_error);
		atomic64_inc(&path->data_rx_credit_send_error);
		return;
	}

	if (state)
		atomic64_add(send, &state->data_rx_credit_sent);
	atomic64_add(send, &path->data_rx_credit_sent);
}

/*
 * Credits to add for a valid PATH_CREDIT frame. With the cumulative flag the
 * delta from the last cumulative value is used, which includes the credits of
 * any PATH_CREDIT frame lost in between. A delta beyond the window can only
 * mean the peer's path restarted: resync and add nothing. RX completion only.
 */
static u32 tbv_path_credit_from_frame(struct tbv_path *path,
				      const struct tbv_native_data_header *hdr)
{
	u64 cum, delta;

	if (!(hdr->flags & TBV_NATIVE_DATA_F_CREDIT_CUM))
		return hdr->imm_data;

	cum = hdr->remote_addr;
	delta = cum - path->tx_credit_cum_seen;
	path->tx_credit_cum_seen = cum;
	if (!delta)
		return 0;
	if (delta > READ_ONCE(path->tx_remote_data_credit_max)) {
		atomic64_inc(&path->data_tx_credit_resync);
		return 0;
	}
	if (delta > hdr->imm_data)
		atomic64_add(delta - hdr->imm_data,
			     &path->data_tx_credit_recovered);
	return (u32)delta;
}

static bool tbv_native_data_consumes_rx_credit(u8 opcode)
{
	switch (opcode) {
	case TBV_NATIVE_DATA_OP_SEND:
	case TBV_NATIVE_DATA_OP_SEND_IMM:
	case TBV_NATIVE_DATA_OP_RDMA_WRITE:
	case TBV_NATIVE_DATA_OP_RDMA_WRITE_IMM:
	case TBV_NATIVE_DATA_OP_RDMA_READ_REQ:
	case TBV_NATIVE_DATA_OP_RDMA_READ_RESP:
	case TBV_NATIVE_DATA_OP_MAD:
	case TBV_NATIVE_DATA_OP_ETH:
		return true;
	default:
		return false;
	}
}

static bool
tbv_native_data_valid_path_credit(const struct tbv_native_data_header *hdr)
{
	bool cum = hdr->flags == TBV_NATIVE_DATA_F_CREDIT_CUM;

	return hdr->opcode == TBV_NATIVE_DATA_OP_PATH_CREDIT &&
	       hdr->imm_data &&
	       (!hdr->flags || cum) &&
	       !hdr->dest_qp &&
	       !hdr->src_qp &&
	       !hdr->psn &&
	       !hdr->length &&
	       (cum ? hdr->remote_addr >= hdr->imm_data : !hdr->remote_addr) &&
	       !hdr->rkey;
}

static void tbv_path_count_raw_stream_locked(struct tbv_path *path,
					     struct tbv_tx_packet *packet)
{
	if (packet->raw_stream_start) {
		path->tx_raw_stream_active = true;
		path->tx_raw_stream_owner = packet->owner_ctx;
		path->tx_raw_stream_inflight = 0;
		path->tx_raw_stream_end_seen = false;
	}
	if (path->tx_raw_stream_active &&
	    packet->owner_ctx == path->tx_raw_stream_owner) {
		path->tx_raw_stream_inflight++;
		packet->raw_stream_counted = true;
	}
}

static void tbv_path_finish_raw_stream_if_needed(struct tbv_path *path,
						 struct tbv_tx_packet *packet)
{
	unsigned long flags;

	if (!packet || !packet->raw_stream_counted)
		return;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->tx_raw_stream_owner == packet->owner_ctx) {
		if (packet->raw_stream_end)
			path->tx_raw_stream_end_seen = true;
		if (path->tx_raw_stream_inflight)
			path->tx_raw_stream_inflight--;
		if (path->tx_raw_stream_end_seen &&
		    !path->tx_raw_stream_inflight) {
			path->tx_raw_stream_active = false;
			path->tx_raw_stream_owner = NULL;
			path->tx_raw_stream_end_seen = false;
		}
	}
	packet->raw_stream_counted = false;
	if (!path->tx_raw_stream_active) {
		path->tx_raw_stream_active = false;
		path->tx_raw_stream_owner = NULL;
		path->tx_raw_stream_end_seen = false;
		path->tx_raw_stream_inflight = 0;
	}
	spin_unlock_irqrestore(&path->tx_lock, flags);
}

bool tbv_path_apple_tx_raw_mode(void)
{
	return READ_ONCE(apple_tx_raw_mode);
}

bool tbv_path_apple_rx_raw_mode(void)
{
	if (READ_ONCE(apple_rx_raw_mode))
		pr_warn_once("apple_rx_raw_mode is ignored: Apple RAW RX descriptor boundaries are not message-safe\n");
	return false;
}

void tbv_path_default_config(enum tbv_backend_type backend,
			     struct tbv_path_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->tx_hop = -1;
	cfg->rx_hop = -1;
	cfg->transmit_path = -1;
	cfg->receive_path = -1;

	switch (backend) {
	case TBV_BACKEND_APPLE:
		cfg->tx_ring_size = TBV_APPLE_RING_SIZE;
		cfg->rx_ring_size = TBV_APPLE_RING_SIZE;
		cfg->tx_flags = 0;
		if (!tbv_path_apple_tx_raw_mode())
			cfg->tx_flags |= RING_FLAG_FRAME;
		if (READ_ONCE(apple_tx_e2e))
			cfg->tx_flags |= RING_FLAG_E2E;
		cfg->rx_flags = RING_FLAG_E2E;
		if (!tbv_path_apple_rx_raw_mode())
			cfg->rx_flags |= RING_FLAG_FRAME;
		cfg->tx_hop = 2;
		cfg->rx_hop = 2;
		cfg->transmit_path = 9;
		cfg->receive_path = 9;
		if (tbv_path_apple_rx_raw_mode()) {
			cfg->sof_mask = 0xffff;
			cfg->eof_mask = 0xffff;
		} else {
			cfg->sof_mask = BIT(1);
			cfg->eof_mask = BIT(2) | BIT(3);
		}
		cfg->e2e = true;
		break;

	case TBV_BACKEND_NATIVE:
	default:
		cfg->tx_ring_size = TBV_NATIVE_RING_SIZE;
		cfg->rx_ring_size = clamp_t(uint, READ_ONCE(native_rx_ring_size),
					    256, 4096);
		cfg->tx_flags = RING_FLAG_FRAME;
		cfg->rx_flags = RING_FLAG_FRAME;
		cfg->sof_mask = BIT(1);
		cfg->eof_mask = BIT(2) | BIT(3);
		cfg->e2e = false;
		break;
	}
}

void tbv_path_init(struct tbv_path *path,
		   const struct tbv_path_config *cfg, struct tbv_rail *rail)
{
	memset(path, 0, sizeof(*path));
	path->state = TBV_PATH_NEW;
	path->cfg = *cfg;
	path->rail = rail;
	spin_lock_init(&path->tx_lock);
	INIT_LIST_HEAD(&path->tx_free);
	INIT_LIST_HEAD(&path->tx_control_free);
	INIT_LIST_HEAD(&path->tx_data_free);
	INIT_LIST_HEAD(&path->tx_control_queue);
	INIT_LIST_HEAD(&path->tx_data_queue);
	INIT_LIST_HEAD(&path->tx_eth_queue);
	INIT_LIST_HEAD(&path->tx_zcopy_inflight);
	INIT_DELAYED_WORK(&path->tx_poll_work, tbv_path_tx_poll_work);
	INIT_DELAYED_WORK(&path->rx_supp_poll_work,
			  tbv_path_rx_supp_poll_work);
	INIT_WORK(&path->rx_wq_work, tbv_path_rx_wq_work);
	mutex_init(&path->rx_poll_lock);
	atomic_set(&path->tx_inflight, 0);
	path->local_transmit_path = -1;
	path->local_tx_hop = -1;
	path->local_rx_hop = -1;
	path->remote_transmit_path = -1;
}

void tbv_path_reset(struct tbv_path *path)
{
	path->tx_ring = NULL;
	path->rx_ring = NULL;
	memset(path, 0, sizeof(*path));
	path->state = TBV_PATH_STOPPED;
	spin_lock_init(&path->tx_lock);
	INIT_LIST_HEAD(&path->tx_free);
	INIT_LIST_HEAD(&path->tx_control_free);
	INIT_LIST_HEAD(&path->tx_data_free);
	INIT_LIST_HEAD(&path->tx_control_queue);
	INIT_LIST_HEAD(&path->tx_data_queue);
	INIT_LIST_HEAD(&path->tx_eth_queue);
	INIT_LIST_HEAD(&path->tx_zcopy_inflight);
	INIT_DELAYED_WORK(&path->tx_poll_work, tbv_path_tx_poll_work);
	INIT_DELAYED_WORK(&path->rx_supp_poll_work,
			  tbv_path_rx_supp_poll_work);
	INIT_WORK(&path->rx_wq_work, tbv_path_rx_wq_work);
	mutex_init(&path->rx_poll_lock);
	atomic_set(&path->tx_inflight, 0);
	path->local_transmit_path = -1;
	path->local_tx_hop = -1;
	path->local_rx_hop = -1;
	path->remote_transmit_path = -1;
}

static void tbv_path_tx_complete(struct tb_ring *ring, struct ring_frame *frame,
				 bool canceled)
{
	struct tbv_data_frame *f = container_of(frame, struct tbv_data_frame,
						frame);
	struct tbv_path *path = f->path;
	struct tbv_tx_packet *packet;
	struct tbv_state *state = tbv_path_state(path);
	unsigned long flags;

	dma_sync_single_for_cpu(tb_ring_dma_device(ring), f->dma,
				TBV_DATA_FRAME_SIZE, DMA_TO_DEVICE);
	spin_lock_irqsave(&path->tx_lock, flags);
	packet = f->packet;
	f->packet = NULL;
	f->done = NULL;
	f->done_ctx = NULL;
	f->frame.callback = NULL;
	f->frame.size = 0;
	f->frame.flags = 0;
	f->frame.sof = 0;
	f->frame.eof = 0;
	list_add_tail(&f->free_node, &path->tx_free);
	spin_unlock_irqrestore(&path->tx_lock, flags);

		if (state) {
			if (canceled)
				atomic64_inc(&state->data_tx_canceled);
			else
				atomic64_inc(&state->data_tx_completed);
		}
		if (packet && !canceled) {
			if (packet->control) {
				u64 age_ms = packet->queued_jiffies ?
					jiffies_to_msecs(jiffies -
							 packet->queued_jiffies) : 0;

				atomic64_inc(&path->control_tx_completed);
				tbv_path_atomic64_max_ms(
					&path->control_tx_queue_max_ms, age_ms);
			} else {
				atomic64_inc(&path->data_tx_completed);
				packet->enq_counted = false;
			}
		}
	if (packet) {
		tbv_path_finish_raw_stream_if_needed(path, packet);
		tbv_path_tx_packet_release(packet,
					   canceled ? -ECANCELED : 0);
	}

	atomic_dec(&path->tx_inflight);
	tbv_path_schedule_tx(path);
}

static void tbv_path_tx_poll_work(struct work_struct *work)
{
	struct tbv_path *path = container_of(to_delayed_work(work),
					     struct tbv_path, tx_poll_work);
	struct tb_ring *ring = READ_ONCE(path->tx_ring);
	struct ring_frame *frame;
	u64 completed = 0;

	if (!ring)
		return;

	atomic64_inc(&path->tx_poll_calls);
	while ((frame = tb_ring_poll(ring))) {
		if (frame->callback)
			frame->callback(ring, frame, false);
		completed++;
	}
	if (completed)
		atomic64_add(completed, &path->tx_poll_completed);

	if (atomic_read(&path->tx_inflight) > 0 || completed)
		tbv_path_queue_tx_poll(path,
				       tbv_path_tx_poll_hot() ? 0 :
				       msecs_to_jiffies(TBV_TX_POLL_DELAY_MS));
}

static void tbv_path_rx_supp_poll_work(struct work_struct *work)
{
	struct tbv_path *path = container_of(to_delayed_work(work),
					     struct tbv_path,
					     rx_supp_poll_work);
	struct tb_ring *ring = READ_ONCE(path->rx_ring);
	struct ring_frame *frame;
	u64 completed = 0;

	if (!ring)
		return;

	atomic64_inc(&path->rx_supp_poll_calls);
	mutex_lock(&path->rx_poll_lock);
	while ((frame = tb_ring_poll(ring))) {
		if (frame->callback)
			frame->callback(ring, frame, false);
		completed++;
	}
	mutex_unlock(&path->rx_poll_lock);
	if (completed)
		atomic64_add(completed, &path->rx_supp_poll_completed);

	if (completed || time_before(jiffies,
				     READ_ONCE(path->rx_supp_poll_until)))
		tbv_path_queue_delayed_work(
			path, &path->rx_supp_poll_work,
			tbv_path_rx_supp_poll_hot() ? 0 :
				msecs_to_jiffies(TBV_RX_SUPP_POLL_DELAY_MS));
}

static void tbv_path_rx_wq_work(struct work_struct *work)
{
	struct tbv_path *path = container_of(work, struct tbv_path,
					     rx_wq_work);
	struct tb_ring *ring = READ_ONCE(path->rx_ring);
	struct ring_frame *frame;
	u32 spin_ns = READ_ONCE(rx_wq_spin_ns);
	u64 completed = 0;
	u64 spin_hits = 0;
	u64 unmasks = 0;

	if (!ring)
		return;

	atomic64_inc(&path->rx_wq_calls);
	mutex_lock(&path->rx_poll_lock);
	for (;;) {
		while (completed < TBV_RX_WQ_BUDGET &&
		       (frame = tb_ring_poll(ring))) {
			if (frame->callback)
				frame->callback(ring, frame, false);
			completed++;
		}
		if (completed >= TBV_RX_WQ_BUDGET) {
			/* 인터럽트는 가린 채로 두고, 이 CPU 의 다른 일 뒤에 다시 온다. */
			if (!READ_ONCE(path->rx_wq_stopping))
				queue_work(path->rx_wq, &path->rx_wq_work);
			break;
		}
		if (READ_ONCE(path->rx_wq_stopping))
			break;
		/*
		 * 링이 비었다. 이번 작업에서 프레임을 받았으면(스트림 중) 인터럽트를 열기 전에 spin_ns 동안 더 본다.
		 * 가린 상태라면 그사이 끝난 프레임은 인터럽트를 올리지 않는다. 이미 연 뒤(아래 다시 보기에서 이어진 경우)에
		 * 인터럽트가 와도 링을 다시 가리고 이 작업을 한 번 더 걸 뿐이라 프레임을 잃지 않는다.
		 */
		if (spin_ns && completed) {
			u64 until = ktime_get_ns() + spin_ns;

			frame = NULL;
			while (!READ_ONCE(path->rx_wq_stopping) &&
			       !need_resched()) {
				frame = tb_ring_poll(ring);
				if (frame || ktime_get_ns() >= until)
					break;
				cpu_relax();
			}
			if (frame) {
				if (frame->callback)
					frame->callback(ring, frame, false);
				completed++;
				spin_hits++;
				continue;
			}
			if (READ_ONCE(path->rx_wq_stopping))
				break;
		}
		tb_ring_poll_complete(ring);
		unmasks++;
		/*
		 * 마지막 poll 과 인터럽트를 연 사이에 끝난 프레임은 인터럽트를 올리지 않을 수 있어 한 번 더 본다.
		 * 연 뒤에 꺼내도 된다: 그사이 인터럽트가 오면 링을 다시 가리고 이 작업을 한 번 더 걸 뿐이다.
		 */
		frame = tb_ring_poll(ring);
		if (!frame)
			break;
		if (frame->callback)
			frame->callback(ring, frame, false);
		completed++;
	}
	mutex_unlock(&path->rx_poll_lock);
	if (completed)
		atomic64_add(completed, &path->rx_wq_completed);
	if (spin_hits)
		atomic64_add(spin_hits, &path->rx_wq_spin_hits);
	if (unmasks)
		atomic64_add(unmasks, &path->rx_wq_unmasks);
}

static int tbv_path_post_rx_frame(struct tbv_data_frame *f);

static void tbv_path_rx_start_raw(struct tbv_path *path,
				  const struct tbv_native_data_header *hdr)
{
	path->rx_raw_opcode = hdr->opcode;
	path->rx_raw_flags = hdr->flags;
	path->rx_raw_dest_qp = hdr->dest_qp;
	path->rx_raw_src_qp = hdr->src_qp;
	path->rx_raw_psn = hdr->psn;
	path->rx_raw_imm_data = hdr->imm_data;
	path->rx_raw_rkey = hdr->rkey;
	path->rx_raw_base = hdr->remote_addr;
	path->rx_raw_frag_base = hdr->frag_offset;
	path->rx_raw_done = 0;
	path->rx_raw_remaining = hdr->length;
	path->rx_raw_pending = hdr->length != 0;
}

/*
 * raw_resync: inside a raw stream, a frame that parses as a tbv header is
 * not payload; the stream lost a frame. End it, let the receiver drop or
 * fail its message, and return true so the caller handles the frame as a
 * framed one. 2026-12-18 review: the first version only looked at 48 B
 * frames, so a lost page followed by another QP's 4096 B data frame (or a
 * header at remaining == 48) still completed a message with a wrong page.
 */
static bool tbv_path_rx_break_on_header(struct tbv_path *path,
					struct tbv_state *state,
					const void *buf, u32 len)
{
	struct tbv_native_data_header hdr;

	if (tbv_native_data_parse_header(buf, len, &hdr))
		return false;
	atomic64_inc(&state->data_rx_raw_resync);
	pr_warn_ratelimited("native raw stream broken: lane lost a frame (old psn=%u qp=0x%x base=%u done=%u remaining=%u, next frame op=%u psn=%u len=%u)\n",
			    path->rx_raw_psn, path->rx_raw_dest_qp,
			    path->rx_raw_frag_base, path->rx_raw_done,
			    path->rx_raw_remaining, hdr.opcode, hdr.psn, len);
	{
		/* End the stream first, as tbv_path_rx_raw_payload does. */
		const u32 qpn = path->rx_raw_dest_qp;
		const u32 psn = path->rx_raw_psn;

		path->rx_raw_pending = false;
		path->rx_raw_remaining = 0;
		tbv_ibdev_rx_raw_broken(state, path, qpn, psn);
	}
	return true;
}

static void tbv_path_rx_raw_payload(struct tbv_path *path,
				    struct tbv_state *state,
				    const void *payload, u32 len)
{
	struct tbv_native_data_header stream = {};
	struct tbv_native_data_header hdr = {};
	int ret;

	if (!path->rx_raw_pending || !len || len > path->rx_raw_remaining) {
		if (state)
			atomic64_inc(&state->data_rx_bad_frame);
		path->rx_raw_pending = false;
		path->rx_raw_remaining = 0;
		return;
	}

	stream.opcode = path->rx_raw_opcode;
	stream.flags = path->rx_raw_flags;
	stream.dest_qp = path->rx_raw_dest_qp;
	stream.src_qp = path->rx_raw_src_qp;
	stream.psn = path->rx_raw_psn;
	stream.length = path->rx_raw_done + path->rx_raw_remaining;
	stream.imm_data = path->rx_raw_imm_data;
	stream.remote_addr = path->rx_raw_base;
	stream.rkey = path->rx_raw_rkey;
	stream.frag_offset = path->rx_raw_frag_base;

	ret = tbv_native_data_raw_payload_header(&stream, path->rx_raw_done,
						 path->rx_raw_remaining, len,
						 &hdr);
	if (ret) {
		if (state)
			atomic64_inc(&state->data_rx_bad_frame);
		path->rx_raw_pending = false;
		path->rx_raw_remaining = 0;
		return;
	}

	/*
	 * Tell the SEND/WRITE handlers this fragment came from a raw stream:
	 * SEND takes it in order (4096 B frames), and both accept a raw
	 * message up to TBV_NATIVE_DATA_MAX_RAW_MSG_SIZE.
	 */
	if (hdr.opcode == TBV_NATIVE_DATA_OP_SEND ||
	    hdr.opcode == TBV_NATIVE_DATA_OP_SEND_IMM ||
	    hdr.opcode == TBV_NATIVE_DATA_OP_RDMA_WRITE ||
	    hdr.opcode == TBV_NATIVE_DATA_OP_RDMA_WRITE_IMM)
		hdr.flags |= TBV_NATIVE_DATA_F_INT_RAW;

	if (len == path->rx_raw_remaining)
		path->rx_raw_pending = false;
	path->rx_raw_done += len;
	path->rx_raw_remaining -= len;
	if (state)
		tbv_ibdev_rx_native_frame(state, path, &hdr, payload);
}

/*
 * Busy-poll (2026-12-16): a thread waiting in poll_cq on an empty CQ handles
 * the completed RX frames itself, so a frame does not wait for the ring
 * interrupt and an RX work wake-up (25-100 us after an idle gap). Takes the
 * ring only when no RX work holds it; returns the frames handled.
 */
u32 tbv_path_rx_busy_poll(struct tbv_path *path, u32 budget)
{
	struct ring_frame *frame;
	struct tb_ring *ring;
	u32 done = 0;

	if (!mutex_trylock(&path->rx_poll_lock))
		return 0;
	ring = READ_ONCE(path->rx_ring);
	if (ring && !READ_ONCE(path->rx_wq_stopping) &&
	    (path->state == TBV_PATH_RING_STARTED ||
	     path->state == TBV_PATH_TUNNEL_ENABLED)) {
		while (done < budget && (frame = tb_ring_poll(ring))) {
			if (frame->callback)
				frame->callback(ring, frame, false);
			done++;
		}
	}
	mutex_unlock(&path->rx_poll_lock);
	if (done)
		atomic64_add(done, &path->rx_busy_poll_completed);
	return done;
}

static void tbv_path_zcopy_tx_complete(struct tb_ring *ring,
				       struct ring_frame *frame,
				       bool canceled)
{
	struct tbv_tx_packet *packet = container_of(frame,
						   struct tbv_tx_packet,
						   frame);
	struct tbv_path *path = packet->path;
	struct tbv_state *state = tbv_path_state(path);
	unsigned long flags;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (packet->inflight) {
		list_del_init(&packet->node);
		packet->inflight = false;
	}
	spin_unlock_irqrestore(&path->tx_lock, flags);

	if (state) {
		if (canceled)
			atomic64_inc(&state->data_tx_canceled);
		else
			atomic64_inc(&state->data_tx_completed);
	}
	if (!canceled) {
		atomic64_inc(&path->data_tx_completed);
		packet->enq_counted = false;
	}

	tbv_path_finish_raw_stream_if_needed(path, packet);
	tbv_path_tx_packet_release(packet, canceled ? -ECANCELED : 0);
	atomic_dec(&path->tx_inflight);
	tbv_path_schedule_tx(path);
}

/*
 * RX data credit for a frame dropped because of its descriptor flags: the
 * same answer the processing below would have given, without acting on the
 * contents. The sender spent one credit on every frame of an opcode that
 * consumes credit (tbv_native_data_consumes_rx_credit) and on every
 * headerless raw payload frame; PATH_CREDIT and ACK frames cost nothing.
 * Corrupted contents can mislead the parse; the error is at most one credit
 * either way. A dropped PATH_CREDIT frame loses the credits it carried until
 * the peer's next cumulative credit frame (F_CREDIT_CUM) brings them back
 * (tbv_path_credit_from_frame counts the gap as recovered).
 * Call before the raw stream is ended (reads rx_raw_pending).
 */
static u32 tbv_path_rx_flagged_credit(struct tbv_path *path, const void *buf,
				      u32 len)
{
	struct tbv_native_data_header hdr;

	if (len > TBV_DATA_FRAME_SIZE)
		return 0;	/* processing would count it bad, no credit */
	if (!tbv_native_data_parse_header(buf, len, &hdr))
		return tbv_native_data_consumes_rx_credit(hdr.opcode) ? 1 : 0;
	if (path->rx_raw_pending)
		return 1;	/* a raw payload frame */
	if (READ_ONCE(tbv_raw_resync) && len > TBV_NATIVE_DATA_HDR_SIZE)
		return 1;	/* as the bad_header_credit path below */
	return 0;
}

static void tbv_path_rx_complete(struct tb_ring *ring, struct ring_frame *frame,
				 bool canceled)
{
	struct tbv_data_frame *f = container_of(frame, struct tbv_data_frame,
						frame);
	struct tbv_path *path = f->path;
	struct tbv_state *state = tbv_path_state(path);
	u32 len = tbv_frame_len(frame);
	u32 return_rx_credits = 0;
	u32 add_remote_credits = 0;
	bool was_raw_payload;
	bool drop_flagged = false;

	if (canceled) {
		if (state)
			atomic64_inc(&state->data_rx_canceled);
		atomic64_inc(&path->data_rx_canceled);
		return;
	}
	if (state)
		atomic64_inc(&state->data_rx_completed);
	atomic64_inc(&path->data_rx_completed);

	dma_sync_single_for_cpu(tb_ring_dma_device(ring), f->dma,
				TBV_DATA_FRAME_SIZE, DMA_FROM_DEVICE);
	if (frame->flags & (RING_DESC_CRC_ERROR | RING_DESC_BUFFER_OVERRUN)) {
		if (state)
			atomic64_inc(frame->flags & RING_DESC_CRC_ERROR ?
					     &state->data_rx_desc_crc_error :
					     &state->data_rx_desc_overrun);
		/* The Apple backend keeps its own framing: left as before. */
		/*
		 * Only together with raw_resync: the frames after a dropped
		 * raw-stream frame get their credit back only on that path
		 * (review of 602ac3f: with raw_resync=N a drop would leak up
		 * to a sub-stream's worth of credits and stop large streams).
		 */
		drop_flagged = state && READ_ONCE(rx_drop_flagged) &&
			       READ_ONCE(tbv_raw_resync) &&
			       !(path->rail && path->rail->peer &&
				 path->rail->peer->backend ==
				 TBV_BACKEND_APPLE);
		pr_warn_ratelimited("tbv RX descriptor flags 0x%x len=%u ring=%s raw_pending=%u remaining=%u dropped=%d\n",
				    frame->flags, len,
				    dev_name(tb_ring_dma_device(ring)),
				    path->rx_raw_pending,
				    path->rx_raw_remaining, drop_flagged);
	}
	if (drop_flagged) {
		/* Lost frame: credit first (reads rx_raw_pending), then end the stream. */
		return_rx_credits = tbv_path_rx_flagged_credit(path, f->buf, len);
		atomic64_inc(&state->data_rx_desc_flag_dropped);
		if (path->rx_raw_pending) {
			const u32 qpn = path->rx_raw_dest_qp;
			const u32 psn = path->rx_raw_psn;

			pr_warn_ratelimited("native raw stream broken: flagged frame dropped (psn=%u qp=0x%x base=%u done=%u remaining=%u len=%u flags=0x%x)\n",
					    psn, qpn, path->rx_raw_frag_base,
					    path->rx_raw_done,
					    path->rx_raw_remaining, len,
					    frame->flags);
			atomic64_inc(&state->data_rx_raw_resync);
			path->rx_raw_pending = false;
			path->rx_raw_remaining = 0;
			tbv_ibdev_rx_raw_broken(state, path, qpn, psn);
		}
		goto repost;
	}
	was_raw_payload = path->rx_raw_pending;
	if (was_raw_payload && state && READ_ONCE(tbv_raw_resync) &&
	    len <= TBV_DATA_FRAME_SIZE &&
	    tbv_path_rx_break_on_header(path, state, f->buf, len))
		was_raw_payload = false;
	if (len <= TBV_DATA_FRAME_SIZE && state) {
		struct tbv_native_data_header hdr;
		int ret;

		if (path->rail && path->rail->peer &&
		    path->rail->peer->backend == TBV_BACKEND_APPLE) {
			tbv_ibdev_rx_apple_frame(state, path, f->buf, len,
						 frame->sof, frame->eof);
		} else if (was_raw_payload) {
			return_rx_credits = 1;
			tbv_path_rx_raw_payload(path, state, f->buf, len);
		} else {
				ret = tbv_native_data_parse_header(f->buf, len, &hdr);
				if (!ret && hdr.opcode == TBV_NATIVE_DATA_OP_PATH_CREDIT) {
					if (tbv_native_data_valid_path_credit(&hdr)) {
						add_remote_credits =
							tbv_path_credit_from_frame(path, &hdr);
					} else {
						atomic64_inc(&state->data_rx_bad_header);
						atomic64_inc(&state->data_rx_bad_header_path_credit);
						pr_warn_ratelimited("native RX bad header reason=path_credit frame_len=%u flags=0x%x len=%u imm=%u psn=%u peer=%u rail=%u path_id=%u route=0x%llx\n",
								    len, hdr.flags,
								    hdr.length, hdr.imm_data,
								    hdr.psn,
								    path->rail && path->rail->peer ?
								    path->rail->peer->peer_id :
								    U32_MAX,
								    path->rail ?
								    path->rail->rail_id :
								    U32_MAX,
								    path->rail ?
								    path->rail->key.path_id :
								    0,
								    path->rail ?
								    (unsigned long long)path->rail->key.route :
								    0);
					}
				} else if (!ret &&
					   hdr.opcode == TBV_NATIVE_DATA_OP_ETH) {
				/* tbv over ether: one Ethernet frame after the header. */
				return_rx_credits = 1;
				if (hdr.length > len - TBV_NATIVE_DATA_HDR_SIZE ||
				    (hdr.flags & TBV_NATIVE_DATA_F_RAW_STREAM))
					atomic64_inc(&state->data_rx_bad_frame);
				else
					tbv_eth_rx(state, path, &hdr,
						   (const u8 *)f->buf +
						   TBV_NATIVE_DATA_HDR_SIZE);
			} else if (!ret &&
					   (hdr.flags & TBV_NATIVE_DATA_F_RAW_STREAM)) {
				if (len != TBV_NATIVE_DATA_HDR_SIZE ||
				    !hdr.length ||
				    (hdr.flags & ~(TBV_NATIVE_DATA_F_LAST |
						   TBV_NATIVE_DATA_F_SOLICITED |
						   TBV_NATIVE_DATA_F_RAW_STREAM |
						   TBV_NATIVE_DATA_F_RAW_STRIPED))) {
					atomic64_inc(&state->data_rx_bad_frame);
				} else {
					return_rx_credits = 1;
					tbv_path_rx_start_raw(path, &hdr);
				}
			} else {
				if (!ret &&
				    tbv_native_data_consumes_rx_credit(hdr.opcode))
					return_rx_credits = 1;
				else if (ret && READ_ONCE(tbv_raw_resync) &&
					 len > TBV_NATIVE_DATA_HDR_SIZE) {
					/* A payload frame of a broken raw stream. */
					return_rx_credits = 1;
					atomic64_inc(&state->data_rx_bad_header_credit);
				}
				tbv_ibdev_rx_frame(state, path, f->buf, len);
			}
		}
	} else if (state) {
		atomic64_inc(&state->data_rx_bad_frame);
	}

repost:
	if (path->state == TBV_PATH_RING_STARTED ||
	    path->state == TBV_PATH_TUNNEL_ENABLED) {
		int ret = tbv_path_post_rx_frame(f);

		if (ret) {
			pr_warn_ratelimited("RX repost failed ret=%d\n", ret);
			if (state)
				atomic64_inc(&state->data_rx_repost_failed);
			atomic64_inc(&path->data_rx_repost_failed);
		} else {
			if (return_rx_credits)
				tbv_path_return_rx_data_credit(path,
							       return_rx_credits);
			if (add_remote_credits)
				tbv_path_add_remote_rx_credits(path,
							       add_remote_credits);
		}
	}

	/* 수신만 하는 한방향 스트림은 TX post 가 없어 폴러가 무장되지 않는다.
	 * HOT 모드에서는 RX 경로에서도 무장한다(fork 패치와 동일 취지). */
	if (tbv_path_rx_supp_poll_hot())
		tbv_path_queue_rx_supp_poll(path, 0);
}

static int tbv_path_alloc_frames(struct tbv_path *path, bool tx)
{
	struct tbv_data_frame **frames_out = tx ? &path->tx_frames :
						 &path->rx_frames;
	u32 *count_out = tx ? &path->tx_frame_count : &path->rx_frame_count;
	u32 count = tx ? path->cfg.tx_ring_size : path->cfg.rx_ring_size;
	struct tb_ring *ring = tx ? path->tx_ring : path->rx_ring;
	struct device *dma_dev = tb_ring_dma_device(ring);
	struct tbv_data_frame *frames;
	int i;
	int ret = -ENOMEM;

	if (!tbv_dma_device_ready(dma_dev)) {
		pr_warn_ratelimited("%s ring DMA device is not ready for mapping\n",
				    tx ? "TX" : "RX");
		return -EPROBE_DEFER;
	}

	frames = kcalloc(count, sizeof(*frames), GFP_KERNEL);
	if (!frames)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct tbv_data_frame *f = &frames[i];

		f->path = path;
		f->tx = tx;
		INIT_LIST_HEAD(&f->frame.list);
		INIT_LIST_HEAD(&f->free_node);
		f->buf = kmalloc(TBV_DATA_FRAME_SIZE, GFP_KERNEL);
		if (!f->buf)
			goto err;
		f->dma = dma_map_single(dma_dev, f->buf, TBV_DATA_FRAME_SIZE,
					tx ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
		if (dma_mapping_error(dma_dev, f->dma)) {
			kfree(f->buf);
			f->buf = NULL;
			ret = -EIO;
			goto err;
		}
		f->frame.buffer_phy = f->dma;
		f->frame.size = 0;
		if (tx)
			list_add_tail(&f->free_node, &path->tx_free);
	}

	*frames_out = frames;
	*count_out = count;
	return 0;

err:
	while (--i >= 0) {
		struct tbv_data_frame *f = &frames[i];

		if (f->buf) {
			dma_unmap_single(dma_dev, f->dma, TBV_DATA_FRAME_SIZE,
					 tx ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
			kfree(f->buf);
		}
	}
	kfree(frames);
	return ret;
}

static void tbv_path_free_frames(struct tbv_path *path, bool tx)
{
	struct tbv_data_frame *frames = tx ? path->tx_frames : path->rx_frames;
	u32 count = tx ? path->tx_frame_count : path->rx_frame_count;
	struct tb_ring *ring = tx ? path->tx_ring : path->rx_ring;
	struct device *dma_dev;
	u32 i;

	if (!frames || !ring)
		return;

	dma_dev = tb_ring_dma_device(ring);
	if (!tbv_dma_device_ready(dma_dev)) {
		pr_warn_ratelimited("%s ring DMA device is not ready for unmapping\n",
				    tx ? "TX" : "RX");
		dma_dev = NULL;
	}
	for (i = 0; i < count; i++) {
		struct tbv_data_frame *f = &frames[i];

		if (!f->buf)
			continue;
		if (dma_dev)
			dma_unmap_single(dma_dev, f->dma, TBV_DATA_FRAME_SIZE,
					 tx ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
		kfree(f->buf);
	}

	if (tx) {
		path->tx_frames = NULL;
		path->tx_frame_count = 0;
		INIT_LIST_HEAD(&path->tx_free);
	} else {
		path->rx_frames = NULL;
		path->rx_frame_count = 0;
	}
	kfree(frames);
}

static int tbv_path_alloc_control_packets(struct tbv_path *path)
{
	struct tbv_tx_packet *packets;
	u32 count = tbv_path_control_packet_count(path);
	u32 i;

	packets = kcalloc(count, sizeof(*packets), GFP_KERNEL);
	if (!packets)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct tbv_tx_packet *packet = &packets[i];

		INIT_LIST_HEAD(&packet->node);
		packet->path = path;
		packet->buf = packet->control_buf;
		packet->control = true;
		packet->pooled = true;
		list_add_tail(&packet->node, &path->tx_control_free);
	}

	path->tx_control_packets = packets;
	path->tx_control_packet_count = count;
	path->tx_data_queue_limit = path->cfg.tx_ring_size *
				    TBV_DATA_QUEUE_MULTIPLIER;
	return 0;
}

static void tbv_path_free_control_packets(struct tbv_path *path)
{
	kfree(path->tx_control_packets);
	path->tx_control_packets = NULL;
	path->tx_control_packet_count = 0;
	path->tx_control_queued = 0;
	path->tx_data_queued = 0;
	path->tx_data_reserved = 0;
	path->tx_data_queue_limit = 0;
	INIT_LIST_HEAD(&path->tx_control_free);
}

static int tbv_path_alloc_data_packets(struct tbv_path *path)
{
	struct tbv_tx_packet *packets;
	u32 count = tbv_path_data_packet_count(path);
	u32 i;

	if (!path->rail || !path->rail->peer ||
	    path->rail->peer->backend != TBV_BACKEND_APPLE)
		return 0;

	packets = kcalloc(count, sizeof(*packets), GFP_KERNEL);
	if (!packets)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct tbv_tx_packet *packet = &packets[i];

		INIT_LIST_HEAD(&packet->node);
		packet->path = path;
		packet->buf = kmalloc(TBV_DATA_FRAME_SIZE, GFP_KERNEL);
		if (!packet->buf)
			goto err;
		packet->pooled = true;
		list_add_tail(&packet->node, &path->tx_data_free);
	}

	path->tx_data_packets = packets;
	path->tx_data_packet_count = count;
	return 0;

err:
	while (i-- > 0)
		kfree(packets[i].buf);
	kfree(packets);
	INIT_LIST_HEAD(&path->tx_data_free);
	return -ENOMEM;
}

static void tbv_path_free_data_packets(struct tbv_path *path)
{
	u32 i;

	for (i = 0; i < path->tx_data_packet_count; i++)
		kfree(path->tx_data_packets[i].buf);
	kfree(path->tx_data_packets);
	path->tx_data_packets = NULL;
	path->tx_data_packet_count = 0;
	INIT_LIST_HEAD(&path->tx_data_free);
}

static int tbv_path_post_rx_frame(struct tbv_data_frame *f)
{
	struct tbv_path *path = f->path;

	f->frame.callback = tbv_path_rx_complete;
	f->frame.size = 0;
	f->frame.flags = 0;
	f->frame.sof = 0;
	f->frame.eof = 0;
	dma_sync_single_for_device(tb_ring_dma_device(path->rx_ring), f->dma,
				   TBV_DATA_FRAME_SIZE, DMA_FROM_DEVICE);
	return tb_ring_rx(path->rx_ring, &f->frame);
}

const char *tbv_path_state_name(enum tbv_path_state state)
{
	switch (state) {
	case TBV_PATH_NEW:
		return "new";
	case TBV_PATH_RING_ALLOCATED:
		return "ring_allocated";
	case TBV_PATH_RING_STARTED:
		return "ring_started";
	case TBV_PATH_TUNNEL_ENABLED:
		return "tunnel_enabled";
	case TBV_PATH_STOPPED:
		return "stopped";
	default:
		return "unknown";
	}
}

/*
 * 2026-12-14: an NHI ring IRQ left by the kernel on a slow second-CCD core
 * (CPU 31 on both ZBooks) cut host-memory RDMA writes on that cable from
 * ~30 to ~24 Gb/s — TX completion, and with it the staging copy, runs on the
 * IRQ CPU. ring_irq_cpus pins this module's ring IRQs per domain and native lane.
 */
static char *ring_irq_cpus;
module_param(ring_irq_cpus, charp, 0444);
MODULE_PARM_DESC(ring_irq_cpus,
		 "Comma-separated CPUs for this module's ring IRQs: the rings of domain D, native lane L use entry (D + 2*L) mod count (e.g. 12,2,14,6). Empty (default) keeps the kernel's choice");

static int tbv_ring_irq_cpu_for(int slot)
{
	char buf[64];
	char *p = buf;
	char *tok;
	int cpus[8];
	int n = 0;

	if (!ring_irq_cpus || !*ring_irq_cpus || slot < 0)
		return -1;
	strscpy(buf, ring_irq_cpus, sizeof(buf));
	while ((tok = strsep(&p, ",")) && n < ARRAY_SIZE(cpus)) {
		int c;

		if (kstrtoint(tok, 10, &c) || c < 0 || c >= nr_cpu_ids ||
		    !cpu_online(c)) {
			pr_warn("ring_irq_cpus: ignoring '%s'\n", tok);
			continue;
		}
		cpus[n++] = c;
	}
	return n ? cpus[slot % n] : -1;
}

static void tbv_path_place_ring_irqs(struct tbv_path *path,
				     struct tb_xdomain *xd)
{
	int domain = xd && xd->tb ? xd->tb->index : -1;
	u32 lane = path->rail ? path->rail->native_lane : 0;
	int cpu = tbv_ring_irq_cpu_for(domain < 0 ? -1 : domain + 2 * (int)lane);
	struct tb_ring *rings[] = { path->tx_ring, path->rx_ring };
	int i;

	if (cpu < 0)
		return;
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		int ret;

		/* irq is 0 when the NHI shares one interrupt for all rings. */
		if (!rings[i] || rings[i]->irq <= 0)
			continue;
		ret = irq_set_affinity(rings[i]->irq, cpumask_of(cpu));
		pr_info("domain %d lane %u %s ring hop %d irq %d -> cpu %d%s\n",
			domain, lane, i ? "rx" : "tx", rings[i]->hop,
			rings[i]->irq, cpu, ret ? " (failed)" : "");
	}
}

int tbv_path_alloc_rings(struct tbv_path *path, struct tb_xdomain *xd,
			 int requested_transmit_path)
{
	int e2e_tx_hop = 0;
	int transmit_path;
	int tx_hop;
	int rx_hop;
	int ret;

	if (path->state != TBV_PATH_NEW && path->state != TBV_PATH_STOPPED)
		return -EBUSY;

	tx_hop = path->cfg.tx_hop;
	rx_hop = path->cfg.rx_hop;
	if (requested_transmit_path < 0)
		requested_transmit_path = path->cfg.transmit_path;

	if (path->cfg.receive_path >= 0) {
		ret = tb_xdomain_alloc_in_hopid(xd, path->cfg.receive_path);
		if (ret != path->cfg.receive_path) {
			if (ret >= 0)
				tb_xdomain_release_in_hopid(xd, ret);
			return ret < 0 ? ret : -EBUSY;
		}
		path->remote_transmit_path = ret;
	}

	path->tx_ring = tb_ring_alloc_tx(xd->tb->nhi, tx_hop,
					 path->cfg.tx_ring_size,
					 path->cfg.tx_flags);
	if (!path->tx_ring) {
		ret = -ENOMEM;
		goto err_in_hop;
	}

	transmit_path = tb_xdomain_alloc_out_hopid(xd,
						   requested_transmit_path);
	if (transmit_path < 0) {
		ret = transmit_path;
		goto err_tx_ring;
	}
	path->local_transmit_path = transmit_path;
	path->local_tx_hop = path->tx_ring->hop;

	if (path->cfg.e2e)
		e2e_tx_hop = path->tx_ring->hop;

	path->tx_poll_enabled = tbv_path_progress_poll_enabled(path);
	/*
	 * RX frames for the Apple-compatible verbs path carry no per-message
	 * sequence number. Processing the same RX ring from the normal
	 * completion path and a supplemental poller can therefore expose later
	 * frames to the verbs receive queue before earlier frames. Keep RX
	 * completion single-sourced; TX polling is still used for timely send
	 * completions.
	 */
	path->rx_wq = tbv_path_rx_wq_select(path);
	path->rx_wq_enabled = path->rx_wq != NULL;
	path->rx_wq_stopping = false;
	path->rx_supp_poll_enabled = !path->rx_wq_enabled &&
				     tbv_path_rx_supp_poll_enabled(path);
	path->rx_ring = tb_ring_alloc_rx(xd->tb->nhi, rx_hop,
					 path->cfg.rx_ring_size,
					 path->cfg.rx_flags, e2e_tx_hop,
					 path->cfg.sof_mask,
					 path->cfg.eof_mask,
					 path->rx_wq_enabled ?
						 tbv_path_rx_start_poll : NULL,
					 path->rx_wq_enabled ? path : NULL);
	if (!path->rx_ring) {
		ret = -ENOMEM;
		goto err_out_hop;
	}
	path->local_rx_hop = path->rx_ring->hop;
	/* A new ring starts outside any raw stream (2026-12-17). */
	path->rx_raw_pending = false;
	path->rx_raw_remaining = 0;
	path->rx_raw_done = 0;

	ret = tbv_path_configure_ring_throttling(path);
	if (ret)
		goto err_rx_ring;
	ret = tbv_path_alloc_frames(path, true);
	if (ret)
		goto err_rx_ring;
	ret = tbv_path_alloc_frames(path, false);
	if (ret)
		goto err_tx_frames;
	ret = tbv_path_alloc_control_packets(path);
	if (ret)
		goto err_rx_frames;
	ret = tbv_path_alloc_data_packets(path);
	if (ret)
		goto err_control_packets;

	tbv_path_place_ring_irqs(path, xd);
	path->state = TBV_PATH_RING_ALLOCATED;
	return 0;

err_control_packets:
	tbv_path_free_control_packets(path);
err_rx_frames:
	tbv_path_free_frames(path, false);
err_tx_frames:
	tbv_path_free_frames(path, true);
err_rx_ring:
	tb_ring_free(path->rx_ring);
	path->rx_ring = NULL;
	path->local_rx_hop = -1;
err_out_hop:
	tb_xdomain_release_out_hopid(xd, path->local_transmit_path);
	path->local_transmit_path = -1;
err_tx_ring:
	tb_ring_free(path->tx_ring);
	path->tx_ring = NULL;
	path->local_tx_hop = -1;
err_in_hop:
	if (path->remote_transmit_path >= 0) {
		tb_xdomain_release_in_hopid(xd, path->remote_transmit_path);
		path->remote_transmit_path = -1;
	}
	return ret;
}

int tbv_path_start_rings(struct tbv_path *path)
{
	u32 i;
	int ret;

	if (path->state != TBV_PATH_RING_ALLOCATED)
		return -EINVAL;

	tb_ring_start(path->tx_ring);
	tb_ring_start(path->rx_ring);
	path->state = TBV_PATH_RING_STARTED;
	for (i = 0; i < path->rx_frame_count; i++) {
		ret = tbv_path_post_rx_frame(&path->rx_frames[i]);
		if (ret) {
			pr_warn("post RX frame %u/%u failed ret=%d\n", i,
				path->rx_frame_count, ret);
			return ret;
		}
	}
	return 0;
}

int tbv_path_enable_tunnel(struct tbv_path *path, struct tb_xdomain *xd,
			   int remote_transmit_path)
{
	bool in_hop_allocated = false;
	int ret;

	if (path->state != TBV_PATH_RING_STARTED)
		return -EINVAL;

	if (path->remote_transmit_path >= 0) {
		if (path->remote_transmit_path != remote_transmit_path)
			return -EBUSY;
	} else {
		ret = tb_xdomain_alloc_in_hopid(xd, remote_transmit_path);
		if (ret != remote_transmit_path) {
			if (ret >= 0)
				tb_xdomain_release_in_hopid(xd, ret);
			return ret < 0 ? ret : -EBUSY;
		}
		path->remote_transmit_path = ret;
		in_hop_allocated = true;
	}

	ret = tb_xdomain_enable_paths(xd, path->local_transmit_path,
				      path->local_tx_hop,
				      remote_transmit_path,
				      path->local_rx_hop);
	if (ret) {
		tb_xdomain_release_in_hopid(xd, path->remote_transmit_path);
		path->remote_transmit_path = -1;
		return ret;
	}

	if (!in_hop_allocated)
		path->remote_transmit_path = remote_transmit_path;
	path->state = TBV_PATH_TUNNEL_ENABLED;
	tbv_path_schedule_tx(path);
	return 0;
}

int tbv_path_disable_tunnel(struct tbv_path *path, struct tb_xdomain *xd)
{
	int ret;

	if (path->state != TBV_PATH_TUNNEL_ENABLED)
		return 0;

	ret = tb_xdomain_disable_paths(xd, path->local_transmit_path,
				       path->local_tx_hop,
				       path->remote_transmit_path,
				       path->local_rx_hop);
	if (ret)
		return ret;

	tb_xdomain_release_in_hopid(xd, path->remote_transmit_path);
	path->remote_transmit_path = -1;
	path->state = TBV_PATH_RING_STARTED;
	return 0;
}

static struct tbv_tx_packet *
tbv_path_alloc_data_packet_owned(struct tbv_path *path, u8 *buf, u32 len,
				 tbv_path_tx_done_fn done, void *done_ctx)
{
	struct tbv_tx_packet *packet;

	packet = kzalloc(sizeof(*packet), GFP_KERNEL);
	if (!packet)
		return NULL;

	INIT_LIST_HEAD(&packet->node);
	packet->path = path;
	packet->buf = buf;
	packet->len = len;
	packet->done = done;
	packet->done_ctx = done_ctx;
	packet->owner_ctx = done_ctx;
	packet->sof = TBV_DATA_PDF_FRAME_START;
	packet->eof = TBV_DATA_PDF_FRAME_END;
	return packet;
}

static struct tbv_tx_packet *
tbv_path_alloc_data_packet(struct tbv_path *path, const void *data, u32 len,
			   tbv_path_tx_done_fn done, void *done_ctx)
{
	struct tbv_tx_packet *packet;
	u8 *buf;

	buf = kmemdup(data, len, GFP_KERNEL);
	if (!buf)
		return NULL;

	packet = tbv_path_alloc_data_packet_owned(path, buf, len, done,
						  done_ctx);
	if (!packet)
		kfree(buf);
	return packet;
}

static struct tbv_tx_packet *tbv_path_alloc_pooled_data_packet(
	struct tbv_path *path, u32 len, tbv_path_tx_done_fn done, void *done_ctx)
{
	struct tbv_tx_packet *packet;
	unsigned long flags;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (list_empty(&path->tx_data_free)) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return NULL;
	}

	packet = list_first_entry(&path->tx_data_free, struct tbv_tx_packet,
				  node);
	list_del_init(&packet->node);
	spin_unlock_irqrestore(&path->tx_lock, flags);

	packet->len = len;
	packet->done = done;
	packet->done_ctx = done_ctx;
	packet->owner_ctx = done_ctx;
	packet->sof = TBV_DATA_PDF_FRAME_START;
	packet->eof = TBV_DATA_PDF_FRAME_END;
	packet->control = false;
	packet->queued = false;
	packet->zcopy = false;
	packet->unmap_dma = false;
	packet->raw_stream_start = false;
	packet->raw_stream_end = false;
	packet->raw_stream_counted = false;
	packet->start_credit_group_frames = 0;
	packet->raw_group_frames = 0;
	packet->stage = NULL;
	packet->stage_ctx = NULL;
	return packet;
}

static struct tbv_tx_packet *
tbv_path_alloc_zcopy_packet(struct tbv_path *path, dma_addr_t dma, u32 len,
			    bool unmap_dma, tbv_path_tx_done_fn done,
			    void *done_ctx)
{
	struct tbv_tx_packet *packet;

	packet = kzalloc(sizeof(*packet), GFP_KERNEL);
	if (!packet)
		return NULL;

	INIT_LIST_HEAD(&packet->node);
	INIT_LIST_HEAD(&packet->frame.list);
	packet->path = path;
	packet->len = len;
	packet->dma = dma;
	packet->done = done;
	packet->done_ctx = done_ctx;
	packet->owner_ctx = done_ctx;
	packet->sof = TBV_DATA_PDF_FRAME_START;
	packet->eof = TBV_DATA_PDF_FRAME_END;
	packet->zcopy = true;
	packet->unmap_dma = unmap_dma;
	packet->raw_stream_counted = false;
	return packet;
}

static int tbv_path_enqueue_control(struct tbv_path *path, const void *data,
				    u32 len, tbv_path_tx_done_fn done,
				    void *done_ctx)
{
	struct tbv_tx_packet *packet;
	unsigned long flags;
	bool pooled = true;

	if (len > TBV_CONTROL_FRAME_SIZE)
		return -EMSGSIZE;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->state != TBV_PATH_TUNNEL_ENABLED) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOTCONN;
	}
	if (list_empty(&path->tx_control_free)) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		packet = kzalloc(sizeof(*packet), GFP_ATOMIC);
		if (!packet)
			return -ENOMEM;
		INIT_LIST_HEAD(&packet->node);
		packet->path = path;
		packet->buf = packet->control_buf;
		packet->control = true;
		pooled = false;
		spin_lock_irqsave(&path->tx_lock, flags);
		if (path->state != TBV_PATH_TUNNEL_ENABLED) {
			spin_unlock_irqrestore(&path->tx_lock, flags);
			kfree(packet);
			return -ENOTCONN;
		}
	} else {
		packet = list_first_entry(&path->tx_control_free,
					  struct tbv_tx_packet, node);
		list_del_init(&packet->node);
	}

	packet->len = len;
	packet->done = done;
	packet->done_ctx = done_ctx;
	packet->owner_ctx = done_ctx;
	packet->sof = TBV_DATA_PDF_FRAME_START;
	packet->eof = TBV_DATA_PDF_FRAME_END;
	packet->pooled = pooled;
	packet->queued_jiffies = jiffies;
	packet->queued = true;
	memcpy(packet->buf, data, len);
	list_add_tail(&packet->node, &path->tx_control_queue);
	path->tx_control_queued++;
	atomic64_inc(&path->control_tx_enqueued);
	spin_unlock_irqrestore(&path->tx_lock, flags);

	tbv_path_schedule_tx(path);
	return 0;
}

static int tbv_path_enqueue_data(struct tbv_path *path,
				 struct tbv_tx_packet *packet,
				 bool defer_schedule)
{
	unsigned long flags;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->state != TBV_PATH_TUNNEL_ENABLED) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOTCONN;
	}
	if (path->tx_data_reserved) {
		path->tx_data_reserved--;
	} else if (path->tx_data_queued >= path->tx_data_queue_limit) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOMEM;
	}

	packet->start_credit_group_frames = 1;
	packet->queued = true;
	list_add_tail(&packet->node, &path->tx_data_queue);
	path->tx_data_queued++;
	atomic64_inc(&path->data_tx_enqueued);
	packet->enq_counted = true;
	spin_unlock_irqrestore(&path->tx_lock, flags);

	if (!defer_schedule)
		tbv_path_schedule_tx(path);
	return 0;
}

static int tbv_path_enqueue_data_list(struct tbv_path *path,
				      struct list_head *packets, u32 count,
				      bool defer_schedule)
{
	struct tbv_tx_packet *packet;
	unsigned long flags;
	bool first = true;
	u32 used;

	if (!count)
		return 0;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->state != TBV_PATH_TUNNEL_ENABLED) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOTCONN;
	}

	used = path->tx_data_queued + path->tx_data_reserved;
	if (count > path->tx_data_queue_limit ||
	    used > path->tx_data_queue_limit - count) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOMEM;
	}

	list_for_each_entry(packet, packets, node) {
		/* Each raw sub-stream reserves credits for its own frames. */
		if (packet->raw_stream_start && packet->raw_group_frames)
			packet->start_credit_group_frames =
				packet->raw_group_frames;
		else
			packet->start_credit_group_frames = first ? count : 0;
		packet->queued = true;
		path->tx_data_queued++;
		atomic64_inc(&path->data_tx_enqueued);
		packet->enq_counted = true;
		first = false;
	}
	list_splice_tail_init(packets, &path->tx_data_queue);
	spin_unlock_irqrestore(&path->tx_lock, flags);

	if (!defer_schedule)
		tbv_path_schedule_tx(path);
	return 0;
}

static int tbv_path_enqueue_reserved_data_list(struct tbv_path *path,
					       struct list_head *packets,
					       u32 count, bool defer_schedule)
{
	struct tbv_tx_packet *packet;
	unsigned long flags;
	bool first = true;

	if (!count)
		return 0;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->state != TBV_PATH_TUNNEL_ENABLED) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOTCONN;
	}
	if (path->tx_data_reserved < count) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOMEM;
	}

	path->tx_data_reserved -= count;
	list_for_each_entry(packet, packets, node) {
		packet->start_credit_group_frames = first ? count : 0;
		packet->queued = true;
		path->tx_data_queued++;
		atomic64_inc(&path->data_tx_enqueued);
		packet->enq_counted = true;
		first = false;
	}
	list_splice_tail_init(packets, &path->tx_data_queue);
	spin_unlock_irqrestore(&path->tx_lock, flags);

	if (!defer_schedule)
		tbv_path_schedule_tx(path);
	return 0;
}

int tbv_path_reserve_data(struct tbv_path *path, u32 frames)
{
	unsigned long flags;
	u32 used;

	if (!frames)
		return 0;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->state != TBV_PATH_TUNNEL_ENABLED) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOTCONN;
	}

	used = path->tx_data_queued + path->tx_data_reserved;
	if (frames > path->tx_data_queue_limit ||
	    used > path->tx_data_queue_limit - frames) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return -ENOMEM;
	}

	path->tx_data_reserved += frames;
	spin_unlock_irqrestore(&path->tx_lock, flags);
	return 0;
}

void tbv_path_release_data_reservation(struct tbv_path *path, u32 frames)
{
	unsigned long flags;

	if (!frames)
		return;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->tx_data_reserved >= frames)
		path->tx_data_reserved -= frames;
	else
		path->tx_data_reserved = 0;
	spin_unlock_irqrestore(&path->tx_lock, flags);
}

static void tbv_path_schedule_tx(struct tbv_path *path)
{
	struct tbv_state *state = tbv_path_state(path);
	unsigned long flags;

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->tx_scheduling) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return;
	}
	path->tx_scheduling = true;
	spin_unlock_irqrestore(&path->tx_lock, flags);

	for (;;) {
		struct tbv_tx_packet *packet;
		struct tbv_data_frame *f;
		bool needs_staging;
		bool old_raw_stream_active;
		bool old_raw_stream_end_seen;
		void *old_raw_stream_owner;
		u32 old_raw_stream_inflight;
		bool charged_data_credit;
		bool from_control_queue;
		u32 old_start_credit_group_frames;
		int ret;

		spin_lock_irqsave(&path->tx_lock, flags);
		if (path->state != TBV_PATH_TUNNEL_ENABLED ||
		    (list_empty(&path->tx_control_queue) &&
		     list_empty(&path->tx_eth_queue) &&
		     list_empty(&path->tx_data_queue))) {
			path->tx_scheduling = false;
			spin_unlock_irqrestore(&path->tx_lock, flags);
			return;
		}

		if (path->tx_raw_stream_active) {
			if (list_empty(&path->tx_data_queue)) {
				path->tx_scheduling = false;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				return;
			}
			packet = list_first_entry(&path->tx_data_queue,
						  struct tbv_tx_packet, node);
			if (!packet->zcopy || packet->raw_stream_start ||
			    packet->owner_ctx != path->tx_raw_stream_owner) {
				path->tx_scheduling = false;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				return;
			}
			from_control_queue = false;
			needs_staging = false;
		} else if (!list_empty(&path->tx_control_queue)) {
			packet = list_first_entry(&path->tx_control_queue,
						  struct tbv_tx_packet, node);
			from_control_queue = true;
			needs_staging = true;
		} else if (!list_empty(&path->tx_eth_queue)) {
			/*
			 * tbv over ether: a small IP frame goes ahead of queued
			 * RDMA data (which can be ~250 MiB deep). It is still a
			 * data frame: inflight cap, control reserve and remote
			 * credits apply below.
			 */
			packet = list_first_entry(&path->tx_eth_queue,
						  struct tbv_tx_packet, node);
			from_control_queue = false;
			needs_staging = true;
		} else {
			if (list_empty(&path->tx_data_queue)) {
				path->tx_scheduling = false;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				return;
			}
			packet = list_first_entry(&path->tx_data_queue,
						  struct tbv_tx_packet, node);
			from_control_queue = false;
			needs_staging = !packet->zcopy;
		}

		if (!from_control_queue) {
			u32 tx_inflight_limit =
				tbv_path_tx_inflight_limit(path);

			if (tx_inflight_limit &&
			    atomic_read(&path->tx_inflight) >=
				    tx_inflight_limit) {
				path->tx_scheduling = false;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				return;
			}
		}

		if (needs_staging && list_empty(&path->tx_free)) {
			path->tx_scheduling = false;
			spin_unlock_irqrestore(&path->tx_lock, flags);
			return;
		}
		if (needs_staging && !from_control_queue) {
			u32 reserve = tbv_path_tx_control_frame_reserve(path);
			u32 inflight = atomic_read(&path->tx_inflight);
			u32 available = path->tx_frame_count > inflight ?
					path->tx_frame_count - inflight : 0;

			if (available <= reserve) {
				path->tx_scheduling = false;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				return;
			}
		}

		charged_data_credit = false;
		old_start_credit_group_frames = packet->start_credit_group_frames;
		if (!packet->control && path->tx_remote_data_credit_max) {
			u32 start_credit_required =
				tbv_native_data_start_credit_required(
					packet->start_credit_group_frames,
					path->tx_remote_data_credit_max);

			/*
			 * raw stream 이 시작되면 끝날 때까지 이 경로는 그 스트림 프레임만 보내고
			 * 제어 큐(크레딧 반환·ACK)는 막힌다. 32 크레딧만으로 시작하면 스트림 중간에
			 * 크레딧이 바닥날 수 있고, 상대도 자기 raw stream 중이면 서로 크레딧을
			 * 돌려주지 못해 레일이 영구 정지한다(2026-10-25 실측: 양 노드 tx_credits=0/768,
			 * control_tx_queue_max_ms≈7s). 스트림 전체 프레임만큼 미리 확보한 뒤에만 시작한다.
			 */
			if (packet->raw_stream_start) {
				start_credit_required = min_t(u32,
					packet->start_credit_group_frames,
					path->tx_remote_data_credit_max);
				if (packet->start_credit_group_frames >
				    path->tx_remote_data_credit_max)
					pr_warn_ratelimited("raw stream %u frames > credit window %u — can still stall\n",
							    packet->start_credit_group_frames,
							    path->tx_remote_data_credit_max);
			}

			if (path->tx_remote_data_credits <
			    max_t(u32, 1, start_credit_required)) {
				if (state)
					atomic64_inc(&state->data_tx_credit_stalls);
				atomic64_inc(&path->data_tx_credit_stalls);
				path->tx_scheduling = false;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				return;
			}
			path->tx_remote_data_credits--;
			charged_data_credit = true;
		}
		packet->start_credit_group_frames = 0;

		if (from_control_queue)
			path->tx_control_queued--;
		else if (packet->eth)
			path->tx_eth_queued--;
		else
			path->tx_data_queued--;
		list_del_init(&packet->node);
		packet->queued = false;
		old_raw_stream_active = path->tx_raw_stream_active;
		old_raw_stream_owner = path->tx_raw_stream_owner;
		old_raw_stream_end_seen = path->tx_raw_stream_end_seen;
		old_raw_stream_inflight = path->tx_raw_stream_inflight;
		tbv_path_count_raw_stream_locked(path, packet);

		if (needs_staging) {
			f = list_first_entry(&path->tx_free,
					     struct tbv_data_frame, free_node);
			list_del_init(&f->free_node);
		} else {
			f = NULL;
		}
		atomic_inc(&path->tx_inflight);
		spin_unlock_irqrestore(&path->tx_lock, flags);

		if (packet->zcopy) {
			packet->frame.buffer_phy = packet->dma;
			packet->frame.callback = tbv_path_zcopy_tx_complete;
			packet->frame.size = packet->len == TBV_DATA_FRAME_SIZE ?
					     0 : packet->len;
			packet->frame.flags = 0;
			packet->frame.sof = packet->sof;
			packet->frame.eof = packet->eof;

			spin_lock_irqsave(&path->tx_lock, flags);
			list_add_tail(&packet->node, &path->tx_zcopy_inflight);
			packet->inflight = true;
			spin_unlock_irqrestore(&path->tx_lock, flags);

			ret = tb_ring_tx(path->tx_ring, &packet->frame);
			if (!ret) {
				if (state)
					atomic64_inc(&state->data_tx_posted);
				atomic64_inc(&path->data_tx_posted);
				tbv_path_queue_tx_poll(path, 0);
				tbv_path_queue_rx_supp_poll(
					path,
					msecs_to_jiffies(
						TBV_RX_SUPP_POLL_DELAY_MS));
				continue;
			}

			if (state)
				atomic64_inc(&state->data_tx_errors);
			spin_lock_irqsave(&path->tx_lock, flags);
			if (packet->inflight) {
				list_del_init(&packet->node);
				packet->inflight = false;
			}
			path->tx_raw_stream_active = old_raw_stream_active;
			path->tx_raw_stream_owner = old_raw_stream_owner;
			path->tx_raw_stream_end_seen = old_raw_stream_end_seen;
			path->tx_raw_stream_inflight = old_raw_stream_inflight;
			packet->raw_stream_counted = false;
			if (charged_data_credit) {
				if (path->tx_remote_data_credits <
				    path->tx_remote_data_credit_max)
					path->tx_remote_data_credits++;
			}
			if (ret == -ENOMEM &&
			    path->state == TBV_PATH_TUNNEL_ENABLED &&
			    (packet->done || packet->owner_ctx)) {
				if (packet->eth) {
					list_add(&packet->node,
						 &path->tx_eth_queue);
					path->tx_eth_queued++;
				} else {
					list_add(&packet->node,
						 &path->tx_data_queue);
					path->tx_data_queued++;
				}
				packet->queued = true;
				packet->start_credit_group_frames =
					old_start_credit_group_frames;
				path->tx_scheduling = false;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				atomic_dec(&path->tx_inflight);
				return;
			}
			spin_unlock_irqrestore(&path->tx_lock, flags);
			atomic_dec(&path->tx_inflight);
			tbv_path_finish_raw_stream_if_needed(path, packet);
			tbv_path_tx_packet_release(packet, ret);
			spin_lock_irqsave(&path->tx_lock, flags);
			path->tx_scheduling = false;
			spin_unlock_irqrestore(&path->tx_lock, flags);
			return;
		}

		if (packet->stage) {
			/* 머리는 control_buf 에서, 나머지는 보낸 쪽 MR 에서 스테이징 버퍼로 바로(복사 한 번). */
			memcpy(f->buf, packet->control_buf, packet->stage_hdr_len);
			ret = packet->stage(packet->stage_ctx, packet->stage_cookie,
					    f->buf + packet->stage_hdr_len,
					    packet->len - packet->stage_hdr_len);
			if (ret) {
				if (state)
					atomic64_inc(&state->data_tx_errors);
				spin_lock_irqsave(&path->tx_lock, flags);
				list_add_tail(&f->free_node, &path->tx_free);
				path->tx_raw_stream_active = old_raw_stream_active;
				path->tx_raw_stream_owner = old_raw_stream_owner;
				path->tx_raw_stream_end_seen = old_raw_stream_end_seen;
				path->tx_raw_stream_inflight = old_raw_stream_inflight;
				packet->raw_stream_counted = false;
				if (charged_data_credit &&
				    path->tx_remote_data_credits <
					    path->tx_remote_data_credit_max)
					path->tx_remote_data_credits++;
				spin_unlock_irqrestore(&path->tx_lock, flags);
				atomic_dec(&path->tx_inflight);
				/* 이 프레임만 실패로 끝내고(보낸 쪽 WR 이 오류 완료) 다음 패킷을 계속 본다. */
				tbv_path_tx_packet_release(packet, ret);
				continue;
			}
		} else {
			memcpy(f->buf, packet->buf, packet->len);
		}
		f->packet = packet;
		f->done = packet->done;
		f->done_ctx = packet->done_ctx;
		f->frame.callback = tbv_path_tx_complete;
		f->frame.size = packet->len == TBV_DATA_FRAME_SIZE ? 0 :
							       packet->len;
		f->frame.flags = 0;
		f->frame.sof = packet->sof;
		f->frame.eof = packet->eof;
		dma_sync_single_for_device(tb_ring_dma_device(path->tx_ring),
					   f->dma, TBV_DATA_FRAME_SIZE,
					   DMA_TO_DEVICE);

		ret = tb_ring_tx(path->tx_ring, &f->frame);
		if (!ret) {
			if (state)
				atomic64_inc(&state->data_tx_posted);
			if (packet->control)
				atomic64_inc(&path->control_tx_posted);
			else
				atomic64_inc(&path->data_tx_posted);
			tbv_path_queue_tx_poll(path, 0);
			tbv_path_queue_rx_supp_poll(
				path,
				msecs_to_jiffies(TBV_RX_SUPP_POLL_DELAY_MS));
			continue;
		}

		if (state)
			atomic64_inc(&state->data_tx_errors);
		f->packet = NULL;
		f->done = NULL;
		f->done_ctx = NULL;
		f->frame.callback = NULL;
		spin_lock_irqsave(&path->tx_lock, flags);
		list_add_tail(&f->free_node, &path->tx_free);
		path->tx_raw_stream_active = old_raw_stream_active;
		path->tx_raw_stream_owner = old_raw_stream_owner;
		path->tx_raw_stream_end_seen = old_raw_stream_end_seen;
		path->tx_raw_stream_inflight = old_raw_stream_inflight;
		packet->raw_stream_counted = false;
		if (charged_data_credit) {
			if (path->tx_remote_data_credits <
			    path->tx_remote_data_credit_max)
				path->tx_remote_data_credits++;
		}
		if (ret == -ENOMEM &&
		    path->state == TBV_PATH_TUNNEL_ENABLED &&
		    (packet->control || packet->done || packet->owner_ctx)) {
			if (packet->control) {
				list_add(&packet->node, &path->tx_control_queue);
				path->tx_control_queued++;
			} else if (packet->eth) {
				list_add(&packet->node, &path->tx_eth_queue);
				path->tx_eth_queued++;
				packet->start_credit_group_frames =
					old_start_credit_group_frames;
			} else {
				list_add(&packet->node, &path->tx_data_queue);
				path->tx_data_queued++;
				packet->start_credit_group_frames =
					old_start_credit_group_frames;
			}
			packet->queued = true;
			path->tx_scheduling = false;
			spin_unlock_irqrestore(&path->tx_lock, flags);
			atomic_dec(&path->tx_inflight);
			return;
		}
		spin_unlock_irqrestore(&path->tx_lock, flags);
		atomic_dec(&path->tx_inflight);
		tbv_path_tx_packet_release(packet, ret);
		spin_lock_irqsave(&path->tx_lock, flags);
		path->tx_scheduling = false;
		spin_unlock_irqrestore(&path->tx_lock, flags);
		return;
	}
}

void tbv_path_kick_tx(struct tbv_path *path)
{
	if (path)
		tbv_path_schedule_tx(path);
}

/*
 * tbv over ether (2026-12-14): queue one Ethernet packet as ceil(total_len /
 * max_chunk) frames from atomic context (ndo_start_xmit). hdr_fn writes each
 * frame's header into control_buf; stage(ctx, offset, dst, len) copies that
 * frame's payload when the scheduler has a DMA staging buffer. All frames go
 * onto tx_eth_queue in one splice, so they stay contiguous on the wire (the
 * scheduler serves tx_eth_queue ahead of data and never skips its head).
 * Every frame calls done_frag, the last one done_last, each exactly once.
 * The scheduler is not kicked here — the caller kicks it from process
 * context, so ibdev's done callbacks on scheduler error paths never run in
 * softirq context. tx_data_reserved is never touched. On error nothing is
 * queued and no done callback runs.
 */
int tbv_path_send_eth_frames(struct tbv_path *path, u32 total_len,
			     u32 max_chunk, u8 hdr_len,
			     tbv_path_eth_hdr_fn hdr_fn, void *hdr_ctx,
			     tbv_path_tx_stage_fn stage, void *ctx,
			     tbv_path_tx_done_fn done_frag,
			     tbv_path_tx_done_fn done_last)
{
	struct tbv_tx_packet *packet, *tmp;
	unsigned long flags;
	LIST_HEAD(frames);
	u32 n, i, off;
	int ret;

	if (!path || !hdr_fn || !stage || !total_len || !max_chunk ||
	    !hdr_len || hdr_len > TBV_PATH_STAGE_HDR_MAX ||
	    max_chunk > TBV_DATA_FRAME_SIZE - hdr_len)
		return -EINVAL;
	n = DIV_ROUND_UP(total_len, max_chunk);
	if (n > TBV_ETH_QUEUE_LIMIT)
		return -EMSGSIZE;

	for (i = 0, off = 0; i < n; i++, off += max_chunk) {
		u32 len = min(max_chunk, total_len - off);
		bool last = i == n - 1;

		packet = kzalloc(sizeof(*packet), GFP_ATOMIC);
		if (!packet) {
			ret = -ENOMEM;
			goto err;
		}
		INIT_LIST_HEAD(&packet->node);
		packet->path = path;
		packet->len = hdr_len + len;
		packet->done = last ? done_last : done_frag;
		packet->done_ctx = ctx;
		packet->owner_ctx = ctx;
		packet->sof = TBV_DATA_PDF_FRAME_START;
		packet->eof = TBV_DATA_PDF_FRAME_END;
		packet->stage = stage;
		packet->stage_ctx = ctx;
		packet->stage_cookie = off;
		packet->stage_hdr_len = hdr_len;
		packet->eth = true;
		packet->start_credit_group_frames = 1;
		packet->queued = true;
		hdr_fn(hdr_ctx, off, len, last, packet->control_buf);
		list_add_tail(&packet->node, &frames);
	}

	spin_lock_irqsave(&path->tx_lock, flags);
	if (path->state != TBV_PATH_TUNNEL_ENABLED) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		ret = -ENOTCONN;
		goto err;
	}
	if (path->tx_eth_queued + n > TBV_ETH_QUEUE_LIMIT) {
		spin_unlock_irqrestore(&path->tx_lock, flags);
		ret = -ENOBUFS;
		goto err;
	}
	list_for_each_entry(packet, &frames, node)
		packet->enq_counted = true;
	list_splice_tail_init(&frames, &path->tx_eth_queue);
	path->tx_eth_queued += n;
	atomic64_add(n, &path->data_tx_enqueued);
	spin_unlock_irqrestore(&path->tx_lock, flags);
	return 0;

err:
	list_for_each_entry_safe(packet, tmp, &frames, node) {
		list_del(&packet->node);
		kfree(packet);
	}
	return ret;
}

int tbv_path_send(struct tbv_path *path, const void *data, u32 len,
		  unsigned int send_flags,
		  tbv_path_tx_done_fn done, void *done_ctx)
{
	struct tbv_tx_packet *packet;
	int ret;

	if (!len || len > TBV_DATA_FRAME_SIZE)
		return -EINVAL;
	if (send_flags & ~(TBV_PATH_SEND_CONTROL | TBV_PATH_SEND_DEFER))
		return -EINVAL;
	if (send_flags & TBV_PATH_SEND_CONTROL) {
		if (send_flags & TBV_PATH_SEND_DEFER)
			return -EINVAL;
		return tbv_path_enqueue_control(path, data, len, done, done_ctx);
	}

	packet = tbv_path_alloc_data_packet(path, data, len, done, done_ctx);
	if (!packet)
		return -ENOMEM;

	ret = tbv_path_enqueue_data(path, packet,
				    send_flags & TBV_PATH_SEND_DEFER);
	if (ret) {
		kfree(packet->buf);
		kfree(packet);
		return ret;
	}
	return 0;
}

int tbv_path_send_owned(struct tbv_path *path, void *data, u32 len,
			unsigned int send_flags,
			tbv_path_tx_done_fn done, void *done_ctx)
{
	return tbv_path_send_marked_owned(path, data, len,
					  TBV_DATA_PDF_FRAME_START,
					  TBV_DATA_PDF_FRAME_END,
					  send_flags, done, done_ctx);
}

int tbv_path_send_marked_owned(struct tbv_path *path, void *data, u32 len,
			       u8 sof, u8 eof, unsigned int send_flags,
			       tbv_path_tx_done_fn done, void *done_ctx)
{
	struct tbv_tx_packet *packet;
	int ret;

	if (!data)
		return -EINVAL;
	if (!len || len > TBV_DATA_FRAME_SIZE ||
	    (send_flags & ~(TBV_PATH_SEND_CONTROL | TBV_PATH_SEND_DEFER)) ||
	    (send_flags & TBV_PATH_SEND_CONTROL)) {
		kfree(data);
		return -EINVAL;
	}

	packet = tbv_path_alloc_data_packet_owned(path, data, len, done,
						  done_ctx);
	if (!packet) {
		kfree(data);
		return -ENOMEM;
	}
	packet->sof = sof;
	packet->eof = eof;

	ret = tbv_path_enqueue_data(path, packet,
				    send_flags & TBV_PATH_SEND_DEFER);
	if (ret) {
		kfree(packet->buf);
		kfree(packet);
		return ret;
	}
	return 0;
}

int tbv_path_send_marked_fill(struct tbv_path *path, u32 len,
			      u8 sof, u8 eof, unsigned int send_flags,
			      tbv_path_tx_fill_fn fill, void *fill_ctx,
			      tbv_path_tx_done_fn done, void *done_ctx)
{
	struct tbv_tx_packet *packet;
	u8 *buf;
	int ret;

	if (!fill)
		return -EINVAL;
	if (!len || len > TBV_DATA_FRAME_SIZE ||
	    (send_flags & ~(TBV_PATH_SEND_CONTROL | TBV_PATH_SEND_DEFER)) ||
	    (send_flags & TBV_PATH_SEND_CONTROL))
		return -EINVAL;

	packet = tbv_path_alloc_pooled_data_packet(path, len, done, done_ctx);
	if (packet) {
		ret = fill(fill_ctx, packet->buf, len);
		if (ret) {
			packet->done = NULL;
			packet->done_ctx = NULL;
			tbv_path_tx_packet_release(packet, ret);
			return ret;
		}
	} else {
		buf = kmalloc(len, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		ret = fill(fill_ctx, buf, len);
		if (ret) {
			kfree(buf);
			return ret;
		}
		packet = tbv_path_alloc_data_packet_owned(path, buf, len,
							  done, done_ctx);
		if (!packet) {
			kfree(buf);
			return -ENOMEM;
		}
	}

	packet->sof = sof;
	packet->eof = eof;
	ret = tbv_path_enqueue_data(path, packet,
				    send_flags & TBV_PATH_SEND_DEFER);
	if (ret) {
		packet->done = NULL;
		packet->done_ctx = NULL;
		tbv_path_tx_packet_release(packet, ret);
		return ret;
	}
	return 0;
}

static void tbv_path_release_packet_list(struct list_head *packets, int status)
{
	while (!list_empty(packets)) {
		struct tbv_tx_packet *packet =
			list_first_entry(packets, struct tbv_tx_packet, node);

		list_del_init(&packet->node);
		tbv_path_tx_packet_release(packet, status);
	}
}

static void tbv_path_release_packet_list_silent(struct list_head *packets,
						int status)
{
	while (!list_empty(packets)) {
		struct tbv_tx_packet *packet =
			list_first_entry(packets, struct tbv_tx_packet, node);

		list_del_init(&packet->node);
		packet->done = NULL;
		packet->done_ctx = NULL;
		tbv_path_tx_packet_release(packet, status);
	}
}

void tbv_path_release_prepared_list_silent(struct list_head *packets,
					   int status)
{
	tbv_path_release_packet_list_silent(packets, status);
}

struct tbv_path_cancel_done {
	tbv_path_tx_done_fn done;
	void *ctx;
};

static void tbv_path_cancel_record_done(struct tbv_path_cancel_done *done,
					u32 *done_count, u32 done_max,
					struct tbv_tx_packet *packet)
{
	if (!packet || !packet->done)
		return;
	if (*done_count >= done_max)
		return;

	done[*done_count].done = packet->done;
	done[*done_count].ctx = packet->done_ctx;
	(*done_count)++;
	packet->done = NULL;
	packet->done_ctx = NULL;
	packet->owner_ctx = NULL;
}

static void tbv_path_release_owned_frame_list(struct list_head *frames)
{
	while (!list_empty(frames)) {
		struct tbv_path_owned_frame *frame =
			list_first_entry(frames, struct tbv_path_owned_frame,
					 node);

		list_del_init(&frame->node);
		kfree(frame->data);
		kfree(frame);
	}
}

int tbv_path_prepare_owned_list(struct tbv_path *path,
				struct list_head *frames,
				struct list_head *packets,
				u32 *packet_count_out,
				unsigned int send_flags,
				tbv_path_tx_done_fn done,
				void *done_ctx)
{
	struct tbv_path_owned_frame *owned;
	struct tbv_tx_packet *packet;
	LIST_HEAD(prepared);
	u32 packet_count = 0;
	int ret;

	BUILD_BUG_ON(TBV_PATH_STAGE_HDR_MAX > TBV_CONTROL_FRAME_SIZE);
	if (!path || !frames || !packets || !packet_count_out)
		return -EINVAL;
	*packet_count_out = 0;
	if (send_flags & ~(TBV_PATH_SEND_DEFER)) {
		tbv_path_release_owned_frame_list(frames);
		return -EINVAL;
	}

	while (!list_empty(frames)) {
		owned = list_first_entry(frames, struct tbv_path_owned_frame,
					 node);
		list_del_init(&owned->node);

		if ((!owned->data && !owned->stage) ||
		    (owned->data && owned->stage) || !owned->len ||
		    owned->len > TBV_DATA_FRAME_SIZE ||
		    (owned->stage &&
		     (owned->stage_hdr_len > TBV_PATH_STAGE_HDR_MAX ||
		      owned->stage_hdr_len >= owned->len))) {
			kfree(owned->data);
			kfree(owned);
			ret = -EINVAL;
			goto err_release;
		}

		packet = tbv_path_alloc_data_packet_owned(path, owned->data,
							  owned->len, done,
							  done_ctx);
		if (!packet) {
			kfree(owned->data);
			kfree(owned);
			ret = -ENOMEM;
			goto err_release;
		}
		owned->data = NULL;
		if (owned->stage) {
			packet->stage = owned->stage;
			packet->stage_ctx = owned->stage_ctx;
			packet->stage_cookie = owned->stage_cookie;
			packet->stage_hdr_len = owned->stage_hdr_len;
			memcpy(packet->control_buf, owned->stage_hdr,
			       owned->stage_hdr_len);
		}
		packet->sof = owned->sof;
		packet->eof = owned->eof;
		list_add_tail(&packet->node, &prepared);
		packet_count++;
		kfree(owned);
	}

	list_splice_tail_init(&prepared, packets);
	*packet_count_out = packet_count;
	return 0;

err_release:
	tbv_path_release_packet_list_silent(&prepared, ret);
	tbv_path_release_owned_frame_list(frames);
	return ret;
}

int tbv_path_enqueue_prepared_reserved(struct tbv_path *path,
				       struct list_head *packets,
				       u32 packet_count,
				       unsigned int send_flags)
{
	int ret;

	if (!path || !packets)
		return -EINVAL;
	if (send_flags & ~(TBV_PATH_SEND_DEFER)) {
		tbv_path_release_packet_list_silent(packets, -EINVAL);
		return -EINVAL;
	}

	ret = tbv_path_enqueue_reserved_data_list(
		path, packets, packet_count, send_flags & TBV_PATH_SEND_DEFER);
	if (ret)
		tbv_path_release_packet_list_silent(packets, ret);
	return ret;
}

int tbv_path_send_owned_list_reserved(struct tbv_path *path,
				      struct list_head *frames,
				      unsigned int send_flags,
				      tbv_path_tx_done_fn done,
				      void *done_ctx)
{
	LIST_HEAD(packets);
	u32 packet_count;
	int ret;

	ret = tbv_path_prepare_owned_list(path, frames, &packets,
					  &packet_count, send_flags, done,
					  done_ctx);
	if (ret)
		return ret;

	return tbv_path_enqueue_prepared_reserved(path, &packets,
						  packet_count, send_flags);
}

/*
 * Sends one message as raw (sub-)streams. With more than one path (lanes to
 * the same peer, 2026-12-16), sub-stream j goes to paths[j % npaths], every
 * header carries TBV_NATIVE_DATA_F_RAW_STRIPED and the receiver places the
 * fragments wherever they arrive: one ring is one CPU's frame handling on
 * each end, so a large dma-buf SEND is CPU-bound on one ring when the GPU
 * holds the SoC's power (Gufo TP prefill, 12-16: 3.7 vs 4.9 GHz, 20 MiB in
 * 7.8 instead of 5.6 ms). Striping needs sub-streams and a peer with
 * TBV_NATIVE_WIRE_CAP_RAW_STRIPE on every path; otherwise paths[0] alone.
 */
int tbv_path_send_page_stream_multi(struct tbv_path **paths, u32 npaths,
				    const struct tbv_native_data_header *hdr,
				    u32 total_length, unsigned int send_flags,
				    tbv_path_tx_done_fn meta_done,
				    void *meta_done_ctx,
				    tbv_path_next_page_fn next, void *next_ctx)
{
	struct tbv_path *path = npaths ? paths[0] : NULL;
	struct device *dma_dev;
	LIST_HEAD(packets);
	u32 prepared = 0;
	u32 packet_count = 0;
	struct tbv_tx_packet *packet;
	u32 max_raw_payload;
	struct tbv_native_data_header stream_hdr;
	u8 *hdr_buf;
	u32 sub_max;
	u32 enqueued = 0;
	u32 sub_index = 0;
	bool striped = false;
	int ret;

	if (!path || !hdr || !next || !total_length) {
		ret = -EINVAL;
		goto err_meta_done;
	}
	if (send_flags & ~(TBV_PATH_SEND_DEFER)) {
		ret = -EINVAL;
		goto err_meta_done;
	}
	if (total_length > TBV_NATIVE_DATA_MAX_RAW_MSG_SIZE) {
		ret = -EMSGSIZE;
		goto err_meta_done;
	}
	if (!path->tx_ring) {
		ret = -ENOTCONN;
		goto err_meta_done;
	}
	/* WRITE and (dma-buf) SEND raw frames carry a full 4096 B page each. */
	if (hdr->opcode == TBV_NATIVE_DATA_OP_RDMA_WRITE ||
	    hdr->opcode == TBV_NATIVE_DATA_OP_RDMA_WRITE_IMM ||
	    hdr->opcode == TBV_NATIVE_DATA_OP_SEND ||
	    hdr->opcode == TBV_NATIVE_DATA_OP_SEND_IMM)
		max_raw_payload = TBV_DATA_FRAME_SIZE;
	else
		max_raw_payload = TBV_NATIVE_DATA_MAX_PAYLOAD;

	dma_dev = tb_ring_dma_device(path->tx_ring);
	if (!tbv_dma_device_ready(dma_dev)) {
		ret = -EPROBE_DEFER;
		goto err_meta_done;
	}

	/*
	 * A raw stream holds the path's control frames (credit returns, ACKs)
	 * until it ends, so it starts only once the credits for all its frames
	 * are here (see tbv_path_tx_schedule). A stream of more frames than the
	 * peer's credit window can never start, and one near the window may not
	 * either, because the receiver returns credits in batches: a 4 MiB
	 * dma-buf SEND (1026 frames, window 768) stalled on 12-16. With a peer
	 * that places sub-streams (TBV_NATIVE_WIRE_CAP_RAW_SUB), cut the message
	 * into raw sub-streams of at most half the window, each with its own
	 * header (frag_offset = its first byte, LAST only on the final one);
	 * control frames pass between them. Without that peer, one stream.
	 */
	sub_max = U32_MAX;
	if (meta_done_ctx && path->rail &&
	    (READ_ONCE(path->rail->remote_caps) & TBV_NATIVE_WIRE_CAP_RAW_SUB)) {
		u32 window = READ_ONCE(path->tx_remote_data_credit_max);

		sub_max = window ? clamp_t(u32, window / 2, 16,
					   TBV_PATH_RAW_SUB_FRAMES) :
				   TBV_PATH_RAW_SUB_FRAMES;
	}
	if (sub_max != U32_MAX && npaths > 1) {
		const u32 need = TBV_NATIVE_WIRE_CAP_RAW_SUB |
				 TBV_NATIVE_WIRE_CAP_RAW_STRIPE;
		u32 i;

		striped = true;
		for (i = 0; i < npaths; i++) {
			struct tbv_path *p = paths[i];
			u32 window;

			if (!p || !p->tx_ring || !p->rail ||
			    (READ_ONCE(p->rail->remote_caps) & need) != need) {
				striped = false;
				break;
			}
			window = READ_ONCE(p->tx_remote_data_credit_max);
			if (window)
				sub_max = min_t(u32, sub_max,
						clamp_t(u32, window / 2, 16,
							TBV_PATH_RAW_SUB_FRAMES));
		}
	}
	if (!striped)
		npaths = 1;
	if (striped && READ_ONCE(raw_stripe_equal)) {
		/*
		 * 2026-12-17: equal sub-streams, a multiple of npaths of them, and
		 * the first one on a path that turns with the PSN. With up to
		 * sub_max frames each, a 32 MiB message (8192 frames, sub_max 384)
		 * was 22 sub-streams, 6/6/5/5 over four paths, always starting on
		 * paths[0]. Suspected (not measured): the lighter lanes run ahead
		 * into the next message, whose fragments the receiver buffers and
		 * copies twice (12-17 bulk 512 MiB: 6.4 or 2.8-3.9 GB/s, two
		 * modes). A 1 MiB message, one sub-stream before, now goes over
		 * all paths as well.
		 */
		u32 frames = DIV_ROUND_UP(total_length, max_raw_payload);
		u32 nsub = roundup(DIV_ROUND_UP(frames, sub_max), npaths);

		sub_max = DIV_ROUND_UP(frames, nsub);
		sub_index = hdr->psn % npaths;
	}
	/* Only sub-streams to a RAW_SUB peer may exceed MAX_MSG_SIZE. */
	if (sub_max == U32_MAX && total_length > TBV_NATIVE_DATA_MAX_MSG_SIZE) {
		ret = -EMSGSIZE;
		goto err_meta_done;
	}

	while (prepared < total_length) {
		struct tbv_tx_packet *head;
		u32 sub_start = prepared;
		u32 sub_frames = 0;

		/* This sub-stream's lane. */
		path = paths[sub_index++ % npaths];
		dma_dev = tb_ring_dma_device(path->tx_ring);

		hdr_buf = kzalloc(TBV_NATIVE_DATA_HDR_SIZE, GFP_KERNEL);
		if (!hdr_buf) {
			ret = -ENOMEM;
			goto err_release;
		}
		/* The first header carries the completion; all name the owner. */
		head = tbv_path_alloc_data_packet_owned(path, hdr_buf,
						TBV_NATIVE_DATA_HDR_SIZE,
						packet_count ? NULL : meta_done,
						packet_count ? NULL :
							       meta_done_ctx);
		if (!head) {
			kfree(hdr_buf);
			ret = -ENOMEM;
			goto err_release;
		}
		if (meta_done_ctx)
			head->owner_ctx = meta_done_ctx;
		head->raw_stream_start = true;
		list_add_tail(&head->node, &packets);
		packet_count++;

		while (prepared < total_length && sub_frames < sub_max) {
			tbv_path_tx_done_fn done = NULL;
			struct page *page = NULL;
			void *done_ctx = NULL;
			bool last;
			bool premapped = false;
			dma_addr_t dma = 0;
			u32 page_off = 0;
			u32 len = 0;

			ret = next(next_ctx, dma_dev, &page, &page_off, &len,
				   &dma, &premapped, &done, &done_ctx);
			if (ret)
				goto err_release;
			/* premapped(dma-buf/GPU): dma 는 이미 NHI-매핑, page 없음. */
			if (!len || len > max_raw_payload ||
			    len > total_length - prepared ||
			    (!premapped && (!page || page_off > PAGE_SIZE ||
					    len > PAGE_SIZE - page_off))) {
				if (done)
					done(done_ctx, -EINVAL);
				ret = -EINVAL;
				goto err_release;
			}

			last = prepared + len == total_length;
			if (striped && len < max_raw_payload && !last) {
				atomic64_inc(&tbv_path_state(path)->data_wr_raw_short_mid);
				pr_warn_ratelimited("native raw striped frame shorter than a page mid-message psn=%u sub_start=%u prepared=%u len=%u total=%u dev=%s premapped=%d\n",
						    hdr->psn, sub_start, prepared, len,
						    total_length, dev_name(dma_dev),
						    premapped);
			}

			if (!premapped) {
				dma = dma_map_page(dma_dev, page, page_off, len,
						   DMA_TO_DEVICE);
				if (dma_mapping_error(dma_dev, dma)) {
					if (done)
						done(done_ctx, -EIO);
					ret = -EIO;
					goto err_release;
				}
			}

			/* unmap_dma=!premapped: dma-buf 매핑은 pin 이 소유(완료시 unmap 금지). */
			packet = tbv_path_alloc_zcopy_packet(path, dma, len,
							     !premapped, done,
							     done_ctx);
			if (!packet) {
				if (!premapped)
					dma_unmap_page(dma_dev, dma, len,
						       DMA_TO_DEVICE);
				if (done)
					done(done_ctx, -ENOMEM);
				ret = -ENOMEM;
				goto err_release;
			}
			sub_frames++;
			packet->owner_ctx = meta_done_ctx ? meta_done_ctx :
							    done_ctx;
			packet->raw_stream_end = last || sub_frames == sub_max;
			list_add_tail(&packet->node, &packets);
			packet_count++;
			prepared += len;
		}

		stream_hdr = *hdr;
		stream_hdr.length = prepared - sub_start;
		stream_hdr.frag_offset = hdr->frag_offset + sub_start;
		if (prepared == total_length)
			stream_hdr.flags |= TBV_NATIVE_DATA_F_LAST;
		else
			stream_hdr.flags &= ~(TBV_NATIVE_DATA_F_LAST |
					      TBV_NATIVE_DATA_F_SOLICITED);
		stream_hdr.flags |= TBV_NATIVE_DATA_F_RAW_STREAM;
		if (striped)
			stream_hdr.flags |= TBV_NATIVE_DATA_F_RAW_STRIPED;
		ret = tbv_native_data_build_header(hdr_buf,
						   TBV_NATIVE_DATA_HDR_SIZE,
						   &stream_hdr);
		if (ret < 0)
			goto err_release;	/* the list frees hdr_buf */
		/* One stream keeps the whole-list credit group (as before). */
		head->raw_group_frames = sub_max == U32_MAX ? 0 : 1 + sub_frames;
		/*
		 * Sub-streams go out as soon as each is built (2026-12-16): a
		 * 20 MiB message used to spend ~400 us building all its 5,000+
		 * packets before its first frame left. Each sub-stream is
		 * self-contained (header + frames), so another sender's packets
		 * between two of them are harmless.
		 */
		if (sub_max != U32_MAX) {
			ret = tbv_path_enqueue_data_list(
				path, &packets, 1 + sub_frames,
				send_flags & TBV_PATH_SEND_DEFER);
			if (ret)
				goto err_release;
			enqueued += 1 + sub_frames;
		}
	}

	if (sub_max == U32_MAX) {
		ret = tbv_path_enqueue_data_list(path, &packets, packet_count,
						 send_flags & TBV_PATH_SEND_DEFER);
		if (ret)
			goto err_release;
	}
	return 0;

err_release:
	/*
	 * Part of the message is already queued: drop the rest and report
	 * success. The WR stays queued, so its ACK timeout resends the whole
	 * message (the receiver keeps what it already placed). Failing the WR
	 * here would leave the peer waiting for this PSN forever.
	 */
	if (enqueued) {
		tbv_path_release_packet_list(&packets, -ECANCELED);
		return 0;
	}
	if (!packet_count && meta_done)
		meta_done(meta_done_ctx, ret);
	tbv_path_release_packet_list(&packets, ret);
	return ret;

err_meta_done:
	if (meta_done)
		meta_done(meta_done_ctx, ret);
	return ret;
}

int tbv_path_send_page_stream(struct tbv_path *path,
			      const struct tbv_native_data_header *hdr,
			      u32 total_length, unsigned int send_flags,
			      tbv_path_tx_done_fn meta_done,
			      void *meta_done_ctx,
			      tbv_path_next_page_fn next, void *next_ctx)
{
	return tbv_path_send_page_stream_multi(&path, 1, hdr, total_length,
					       send_flags, meta_done,
					       meta_done_ctx, next, next_ctx);
}

static bool tbv_path_packet_matches(const struct tbv_tx_packet *packet,
				    tbv_path_tx_done_fn done, void *done_ctx,
				    void *owner_ctx)
{
	if (owner_ctx && packet->owner_ctx == owner_ctx)
		return true;
	return done && done_ctx && packet->done == done &&
	       packet->done_ctx == done_ctx;
}

static void tbv_path_cancel_data_match(struct tbv_path *path,
				       tbv_path_tx_done_fn done, void *done_ctx,
				       void *owner_ctx)
{
	struct tbv_tx_packet *packet;
	struct tbv_tx_packet *tmp;
	struct tbv_path_cancel_done *done_list;
	LIST_HEAD(cancel);
	unsigned long flags;
	u32 i;
	u32 done_count = 0;
	u32 done_max;
	bool raw_stream_canceled = false;
	bool keep_raw;
	u32 kept = 0;

	if ((!done || !done_ctx) && !owner_ctx)
		return;

	done_max = max_t(u32, path->tx_frame_count, 1);
	done_list = kvcalloc(done_max, sizeof(*done_list), GFP_KERNEL);
	if (!done_list)
		return;

	spin_lock_irqsave(&path->tx_lock, flags);
	/*
	 * 2026-12-17: the rest of a raw (sub-)stream whose header is already on
	 * the ring is not canceled. The receiving path takes the next frames as
	 * that stream's payload whatever they are, so dropping them made it eat
	 * the control frames (PATH_CREDIT, ACKs) and tbe0 frames that followed:
	 * once the eaten credit returns were missing, the path's TX stopped for
	 * good (c85718f, 12-17 17:06, after a striped SEND failed and its QP was
	 * flushed). Those frames go out as queued and their done callbacks run
	 * as they complete; the stream's later sub-streams, not started, are
	 * canceled. The receiver drops the payload of a finished or failed
	 * message.
	 */
	keep_raw = owner_ctx && path->tx_raw_stream_active &&
		   path->tx_raw_stream_owner == owner_ctx;
	list_for_each_entry_safe(packet, tmp, &path->tx_data_queue, node) {
		if (!tbv_path_packet_matches(packet, done, done_ctx,
					     owner_ctx))
			continue;
		if (keep_raw) {
			if (!packet->raw_stream_start) {
				kept++;
				continue;
			}
			/* The owner's next (sub-)stream: not started. */
			keep_raw = false;
		}
		list_del_init(&packet->node);
		packet->queued = false;
			if (path->tx_data_queued)
				path->tx_data_queued--;
			packet->owner_ctx = NULL;
			list_add_tail(&packet->node, &cancel);
	}

	if (owner_ctx && !kept && path->tx_raw_stream_active &&
	    path->tx_raw_stream_owner == owner_ctx) {
		/* Nothing of it left to queue: frames on the ring keep order. */
		path->tx_raw_stream_active = false;
		path->tx_raw_stream_owner = NULL;
		path->tx_raw_stream_end_seen = false;
		path->tx_raw_stream_inflight = 0;
		raw_stream_canceled = true;
	}
	if (kept)
		atomic64_add(kept, &path->tx_raw_cancel_kept);

	for (i = 0; i < path->tx_frame_count; i++) {
		struct tbv_data_frame *f = &path->tx_frames[i];

		packet = f->packet;
		if (!packet || packet->control ||
		    !tbv_path_packet_matches(packet, done, done_ctx,
					     owner_ctx))
			continue;
		tbv_path_cancel_record_done(done_list, &done_count, done_max,
					    packet);
		/*
		 * A frame of the kept stream still counts down the stream when it
		 * completes (tbv_path_finish_raw_stream_if_needed matches on the
		 * owner); without it the stream never ended and the path's TX
		 * stopped behind it (12-17 20:11, dc5a5a6, gate=N test).
		 */
		if (kept && packet->raw_stream_counted)
			packet->owner_ctx = owner_ctx;
		f->done = NULL;
		f->done_ctx = NULL;
	}

	list_for_each_entry_safe(packet, tmp, &path->tx_zcopy_inflight, node) {
		if (!tbv_path_packet_matches(packet, done, done_ctx,
					     owner_ctx))
			continue;
		list_del_init(&packet->node);
		packet->inflight = false;
		tbv_path_cancel_record_done(done_list, &done_count, done_max,
					    packet);
		if (kept && packet->raw_stream_counted)
			packet->owner_ctx = owner_ctx;	/* as above */
	}
	spin_unlock_irqrestore(&path->tx_lock, flags);

	while (!list_empty(&cancel)) {
		packet = list_first_entry(&cancel, struct tbv_tx_packet, node);
		list_del_init(&packet->node);
		tbv_path_tx_packet_release(packet, -ECANCELED);
	}

	for (i = 0; i < done_count; i++)
		done_list[i].done(done_list[i].ctx, -ECANCELED);

	kvfree(done_list);

	if (raw_stream_canceled)
		tbv_path_schedule_tx(path);
}

void tbv_path_cancel_data_done_ctx(struct tbv_path *path,
				   tbv_path_tx_done_fn done, void *done_ctx)
{
	tbv_path_cancel_data_match(path, done, done_ctx, NULL);
}

void tbv_path_cancel_data_owner_ctx(struct tbv_path *path, void *owner_ctx)
{
	tbv_path_cancel_data_match(path, NULL, NULL, owner_ctx);
}

static void tbv_path_flush_tx_queue(struct tbv_path *path, int status)
{
	LIST_HEAD(control);
	LIST_HEAD(data);
	unsigned long flags;

	spin_lock_irqsave(&path->tx_lock, flags);
	list_splice_init(&path->tx_control_queue, &control);
	list_splice_init(&path->tx_data_queue, &data);
	list_splice_init(&path->tx_eth_queue, &data);
	path->tx_control_queued = 0;
	path->tx_data_queued = 0;
	path->tx_eth_queued = 0;
	path->tx_data_reserved = 0;
	path->tx_scheduling = false;
	path->tx_raw_stream_active = false;
	path->tx_raw_stream_owner = NULL;
	path->tx_raw_stream_end_seen = false;
	path->tx_raw_stream_inflight = 0;
	spin_unlock_irqrestore(&path->tx_lock, flags);

	while (!list_empty(&control)) {
		struct tbv_tx_packet *packet =
			list_first_entry(&control, struct tbv_tx_packet, node);

		list_del_init(&packet->node);
		tbv_path_tx_packet_release(packet, status);
	}

	while (!list_empty(&data)) {
		struct tbv_tx_packet *packet =
			list_first_entry(&data, struct tbv_tx_packet, node);

		list_del_init(&packet->node);
		tbv_path_tx_packet_release(packet, status);
	}
}

void tbv_path_destroy(struct tbv_path *path, struct tb_xdomain *xd)
{
	bool tunnel_enabled = path->state == TBV_PATH_TUNNEL_ENABLED;
	bool rings_started = tunnel_enabled ||
			     path->state == TBV_PATH_RING_STARTED;

	cancel_delayed_work_sync(&path->tx_poll_work);
	cancel_delayed_work_sync(&path->rx_supp_poll_work);

	if (tunnel_enabled) {
		int ret = tbv_path_disable_tunnel(path, xd);

		if (ret)
			pr_warn("disable tunnel route path tx=%d rx=%d failed: %d\n",
				path->local_transmit_path,
				path->remote_transmit_path, ret);
		if (ret && path->remote_transmit_path >= 0) {
			tb_xdomain_release_in_hopid(xd, path->remote_transmit_path);
			path->remote_transmit_path = -1;
		}
	}
	/*
	 * RX 작업을 링보다 먼저 멈춘다: 멈춘 뒤에는 인터럽트가 와도 작업을 걸지 않고 링을 다시 열지 않는다.
	 * 남은 프레임은 tb_ring_stop 이 ring_work 로 취소한다.
	 */
	WRITE_ONCE(path->rx_wq_stopping, true);
	cancel_work_sync(&path->rx_wq_work);
	/* A busy poller checks rx_wq_stopping under the lock: let it finish. */
	mutex_lock(&path->rx_poll_lock);
	mutex_unlock(&path->rx_poll_lock);
	if (rings_started) {
		if (path->rx_ring)
			tb_ring_stop(path->rx_ring);
		if (path->tx_ring)
			tb_ring_stop(path->tx_ring);
		path->state = TBV_PATH_RING_ALLOCATED;
	}
	if (!tunnel_enabled && path->remote_transmit_path >= 0) {
		tb_xdomain_release_in_hopid(xd, path->remote_transmit_path);
		path->remote_transmit_path = -1;
	}

	tbv_path_flush_tx_queue(path, -ECANCELED);
	/* RX is stopped: drop a half-reassembled tbv over ether packet. */
	if (path->rx_eth_skb) {
		kfree_skb(path->rx_eth_skb);
		path->rx_eth_skb = NULL;
	}

	if (path->rx_ring) {
		tbv_path_free_frames(path, false);
		tb_ring_free(path->rx_ring);
		path->rx_ring = NULL;
		path->local_rx_hop = -1;
	}

	if (path->local_transmit_path >= 0) {
		tb_xdomain_release_out_hopid(xd, path->local_transmit_path);
		path->local_transmit_path = -1;
	}

	if (path->tx_ring) {
		tbv_path_free_frames(path, true);
		tb_ring_free(path->tx_ring);
		path->tx_ring = NULL;
		path->local_tx_hop = -1;
	}
	tbv_path_free_data_packets(path);
	tbv_path_free_control_packets(path);

	path->state = TBV_PATH_STOPPED;
}
