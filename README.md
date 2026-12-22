# thunderbolt-ibverbs-zbook

An RDMA (InfiniBand verbs) driver for USB4/Thunderbolt host-to-host links: a Linux kernel module that registers ibverbs devices on top of the Thunderbolt NHI DMA rings, plus its rdma-core userspace provider.

This is a fork of [hellas-ai/thunderbolt-ibverbs](https://github.com/hellas-ai/thunderbolt-ibverbs), changed for two HP ZBook Ultra G1a (AMD Strix Halo) joined by two USB4 cables and running tensor-parallel LLM inference. The node configuration and the full measurement logs are in a separate, private repository; the results quoted here come from it.

**Related driver.** [neuhaus/donnerkeule](https://github.com/neuhaus/donnerkeule) is another fork of the same upstream, developed independently (the two trees share upstream commit `d9c099b`; this fork also carries two donnerkeule commits). Its fork [gufo-org/donnerkeule](https://github.com/gufo-org/donnerkeule) is the driver that [Gufo](https://github.com/gufo-org/gufo) tests its two-host (TP=2) pairs with. On the boards Gufo lists, use that driver. This fork targets the ZBooks on Ubuntu's 7.0 OEM kernel, and adds IP over the same rings (`tbe0`) and recovery from lost or corrupt raw-stream frames by retransmission.

| | |
|---|---|
| Branch | `zbook-tbv-ether` (default). Both ZBooks have run its `a093166` since 2026-12-18 (srcversion `D9D11613F3740165C6AB5D6`), a build from before the module carried a version. |
| Version | `PACKAGE_VERSION` in `dkms.conf`, raised automatically ([Versions](#versions)). `modinfo -F version thunderbolt_ibverbs` shows the installed one. |
| Kernel module | `thunderbolt_ibverbs.ko` (GPL-2.0) |
| Userspace provider | `usb4_rdma` for rdma-core (`userspace/usb4_rdma/`) |
| Devices it creates | `usb4_rdma0`, `usb4_rdma1`, … (one per rail), and optionally the Ethernet device `tbe0` |

## How it works

```
application (perftest, NCCL/RCCL, libtbvcoll, an inference engine)
  -> libibverbs + usb4_rdma provider       thin ibv_cmd_* passthrough; poll_cq skips the syscall when nothing completed
  -> ib_uverbs
  -> thunderbolt_ibverbs.ko                QPs, CQs, MRs, PSNs, ACKs, retransmit, credits, reorder buffer
  -> rails: one per (cable, lane)          each rail = one TX + one RX NHI DMA ring and its HopIDs
  -> Linux thunderbolt driver (XDomain)    service discovery, HELLO/READY control messages, DMA tunnel setup
  -> USB4 cable
```

**Discovery and setup.**
- The module registers Thunderbolt XDomain services, one per lane (`tbverbs`, `tbverb1`, …).
- When the peer's matching service appears, the module allocates a TX/RX ring pair and HopIDs for that lane.
- The two hosts then run a HELLO → HELLO_ACK → enable tunnel → READY → READY_ACK handshake over XDomain control messages.
- A rail is data-ready when its tunnel is enabled and both sides have sent READY.
- One `ib_device` is registered per data-ready rail.

**Data frames.**
- Everything on the wire is a 4096-byte ring frame. A framed message carries a 48-byte header (magic `TVD1`, opcode, flags, QPs, 24-bit PSN, length, immediate, remote address, rkey, fragment offset) and up to 4048 payload bytes.
- A *raw page stream* sends one header-only frame and then headerless 4096-byte payload frames. This version uses it for RDMA WRITE, SEND and SEND_WITH_IMM from dma-buf (GPU) memory. Large messages are cut into raw sub-streams of at most 2 MiB, up to 64 MiB per message.

**Reliability.**
- The receiver ACKs every message PSN (OK, RNR or ERROR). OK ACKs are duplicated on every live rail of the peer.
- The sender completes work requests in PSN order. On an ACK timeout or RNR it retransmits the whole message and logs `native retransmit`.
- Out-of-order fragments wait in a per-QP reorder buffer (1024 messages, 64 MiB).
- Send completions are delivered in send-queue order, also when ACKs arrive on two lanes at once.
- A lost raw-stream frame (`raw_resync`): the next frame that carries a tbv header ends the stream. A striped message is invalidated and comes again by retransmission; an in-order message fails its QP. The credits of the unusable frames are returned.
- A frame whose RX descriptor the NHI marks CRC error or buffer overrun (`rx_drop_flagged`) is dropped and treated as lost, as above. Before this, such a full-length frame could be placed as data.

**Flow control.**
- Each path has a data-credit window from the peer's RX ring size (at most 768 frames). Credits return in batches of 32, as cumulative counts, so a lost credit frame is covered by the next one.
- A raw stream reserves credits for all its frames before it starts.
- The TX scheduler serves control frames first, then Ethernet frames, then RDMA data.

**Rails.**
- A QP is bound to the peer rail with the fewest QPs.
- With `native_fragment_striping=1`, SEND fragments are spread over all data-ready rails of the same peer.
- dma-buf SENDs of at least `raw_stripe_min_bytes` (1 MiB) are striped as equal sub-streams over the peer's lanes. With `raw_stripe_links=Y` they also use the lanes of the other cables to the same host, which the peer names in native HELLO (wire version 2, from donnerkeule). That is off by default.

**Memory registration.**
- `ibv_reg_mr` registers host memory.
- `ibv_reg_dmabuf_mr` registers a dma-buf (for example ROCm GPU memory) against the NHI's DMA device:
  - Outgoing data from a dma-buf goes as a raw zero-copy stream (RDMA WRITE, SEND, SEND_WITH_IMM). Other opcodes from a dma-buf return `EOPNOTSUPP`.
  - Each NHI is its own IOMMU domain, so the dma-buf is also mapped for the other NHIs at registration; a cable whose NHI has no mapping is left out of striping.
  - Incoming WRITEs to a dma-buf are copied into its kernel mapping (`dma_buf_vmap`), followed by `wmb()`.

## Supported verbs

| | |
|---|---|
| QP types | RC and UC (GSI for kernel MADs). No SRQ. |
| Opcodes | SEND, SEND_WITH_IMM, RDMA_WRITE, RDMA_WRITE_WITH_IMM, RDMA_READ (up to 128 outstanding per QP). No atomics, no invalidate, no fast-register; these return `EOPNOTSUPP`. |
| Inline data | Not supported (`max_inline_data` = 0; `IB_SEND_INLINE` returns `EOPNOTSUPP`). |
| SGEs | 4 per send WR, 1 per receive WR |
| Limits | 1024 WRs per queue, 256 QPs, 256 CQs of up to 4096 CQEs, 1024 MRs, 16 MiB per message (64 MiB for dma-buf SEND/WRITE; the port still reports 16 MiB), MTU 4096 |
| Addressing | One port; link layer Ethernet, RoCEv2 capability. The driver's own GID query returns `fe80::<node GUID>`. When `roce_netdev` names a netdev (e.g. `tbe0`), the RDMA core adds IP-based GIDs from it; the ZBook tools use GID index 1 (IPv4). |
| Not implemented | SRQ, memory windows, multicast, `resize_cq`, `rereg_mr` |

Host-memory zero-copy (`zcopy_min_bytes`) is not reachable in this version, because every native SEND/WRITE is marked retryable. Host-memory data always takes the framed copy path.

## Rails, lanes and device names

- A **peer** is one remote host on one cable (one XDomain).
- A **lane** is one native XDomain service on that cable; each lane is its own **rail** with its own TX/RX ring pair. `lanes=auto` advertises 2 lanes; the maximum is 4.
- Device names are deterministic: `usb4_rdma(5 × domain + lane)`, where *domain* is the Thunderbolt domain (NHI) index. Slot 4 is reserved for an Apple rail.

On the ZBooks (two NHIs, `lanes=2`):

| Cable | Domain | Lane 0 | Lane 1 |
|---|---|---|---|
| 1 | 0 | `usb4_rdma0` | `usb4_rdma1` |
| 2 | 1 | `usb4_rdma5` | `usb4_rdma6` |

- Each NHI on these laptops has two data ring pairs. With `lanes=2`, tbv takes both, so `thunderbolt_net` can no longer get a ring on that domain. That is why IP runs inside tbv here (`tbe0`, below).
- `extra_lane_domains` limits lanes ≥ 1 to selected domains, if `thunderbolt_net` must keep a ring.
- Several cables to the same remote host need the source-aware XDomain protocol handler (`callback_xd`, kernel patch 0007 below). Without it the module falls back to the legacy handler, which allows one cable per remote host.

## tbv over ether (`tbe0`)

With `eth_enable=1` the module creates an Ethernet device (`eth_ifname`, default `tbe%d`). Its packets travel on the native rails as `ETH` data frames, sharing the rings RDMA already owns.
- Up to 17 frames per packet (64 KiB). MTU 4034 by default, up to 65520. SG, checksum pass-through (`CHECKSUM_PARTIAL`), TSO/TSO6.
- One TX rail at a time, with failover. Carrier follows rail availability.
- Ethernet frames are scheduled ahead of RDMA data, so ping stays low under full RDMA load.
- It only uses peers that advertise the ETH capability in HELLO.
- Naming it in `roce_netdev` (`roce_netdev=tbe0`) gives the RDMA devices IP-based GIDs on it.

## Requirements

- Linux 6.14 or newer (the DKMS package text). Source compatibility covers up to 7.2 (`ib_umem_get_va`) and the 7.3 `tb_service` probe signature.
- Kernel config: `CONFIGFS_FS`, `INFINIBAND`, `THUNDERBOLT`. Modules `ib_core` and `ib_uverbs`.
- Optional patched Thunderbolt core (`kernel-workflow/patches/`). The module picks features at compile time from macros in `<linux/thunderbolt.h>`:
  - `TB_PROTOCOL_HANDLER_HAS_XDOMAIN` (patch 0007): source-aware control, needed for more than one cable to the same host.
  - `TB_PROTOCOL_HANDLER_HAS_OWNER` (0008) and `TB_PROTOCOL_HANDLER_UNREGISTER_DRAINS` (0010): handler lifetime. The second is needed for the Apple minimal-packet identity.
  - `tb_ring_throttling`, if exported, enables `nhi_interrupt_throttle_ns` and `tx_irq_throttle_ns`.
- A module built against patched headers must be loaded with the matching patched `thunderbolt.ko`. Build it against that tree's headers and `Module.symvers`; do not force symbol CRCs.
- Userspace: rdma-core with the `usb4_rdma` provider.

## Build and install

Kernel module:

```sh
make                       # out-of-tree build for the running kernel (KVER/KDIR to override)
sudo make modules_install  # or: make dkms-add dkms-build dkms-install
```

Other packaging:
- DKMS source packages for Debian, RPM and Arch: `packaging/`.
- A NixOS module and flake: `flake.nix`, `module.nix`, `nix/`. The flake builds a 7.2 kernel with the patch stack, the module, rdma-core with the provider, and perftest.

Userspace provider:
- The provider builds inside rdma-core (`rdma_provider(usb4_rdma …)` in `userspace/usb4_rdma/CMakeLists.txt`).
- It installs `libusb4_rdma-rdmav*.so` into the libibverbs directory and `usb4_rdma.driver` into `/etc/libibverbs.d/`.
- `packaging/rdma-core-patches/` adds it to an rdma-core tree. Note that patch 0001 there is older than `userspace/usb4_rdma/`: it lacks the shared-page `poll_cq` fast path.

## Versions

`.github/workflows/version.yml` numbers the default branch. After a push it builds the module and its DKMS package against Ubuntu 26.04's kernel headers and runs the smoke tests. If they pass and something that ships changed (`kernel/`, `proto/`, `userspace/usb4_rdma/`, `packaging/`, `Makefile`, `dkms.conf`), it commits the new version to `dkms.conf`, tags it and publishes a GitHub release.

- The patch number goes up by default. A `Release: minor` or `Release: major` line among the trailers of any commit since the last tag raises that number instead.
- Documentation and benchmark changes do not make a version.
- After a release the branch has one more commit, so pull before the next push.
- CI has no USB4 link. A version number says that the module builds, not that it ran on hardware.
- Nothing is installed on a machine automatically.

## Configuration

Loading the module with no parameters does nothing on the wire: `bind_services` and `register_verbs` both default to 0. A Linux-to-Linux setup needs at least:

```
profile=linux_perf bind_services=1 allocate_rings=1 start_rings=1 negotiate_native=1 enable_tunnels=1 register_verbs=1
```

The ZBook nodes use (`host/etc/thunderbolt_ibverbs.conf` in the private node repository):

```
options thunderbolt_ibverbs profile=linux_perf bind_services=1 allocate_rings=1 start_rings=1 negotiate_native=1
  enable_tunnels=1 register_verbs=1 tbnet=prefer_rdma roce_netdev=tbe0 native_tx_max_inflight=64
  native_fragment_striping=1 lanes=2 rx_supp_poll=-1 tx_progress_poll=-1 rx_wq_poll=2 eth_enable=1
  ring_irq_cpus=12,2,14,6 ack_timeout_min_ms=1000 native_rx_ring_size=4096
```

Both nodes must use the same lane settings.

## Module parameters

Defaults are in parentheses. Parameters marked *rw* can be changed at run time under `/sys/module/thunderbolt_ibverbs/parameters/`.

**Bring-up**
- `profile` (`auto`): `linux_perf` (native Linux peers, RC+UC), `mac_compat` (Apple peers, UC), `mixed` (both).
- `compat` (`auto`): another way to choose the profile.
- `bind_services`, `allocate_rings`, `start_rings`, `negotiate_native`, `enable_tunnels`, `register_verbs` (all 0): the bring-up stages. Each needs the one before it.
- `native_data` (1), `apple_data` (0): allow data paths for each backend.

**Lanes and rails**
- `lanes` (`auto` = 2): lanes per cable, at most 4. A `MIN-MAX` value is accepted, but only MAX is used.
- `extra_lane_domains` (all): bitmask of domains where lanes ≥ 1 may bind.
- `native_fragment_striping` (0): spread SEND fragments over the peer's rails.
- `native_write_striping` (0, rw): also stripe RC WRITE without immediate, from host memory.

**Data path**
- `native_tx_max_inflight` (32, rw): TX descriptors posted per path before waiting.
- `native_rx_ring_size` (1024): RX ring frames, 256–4096. The data window stays ≤ 768; the rest is control-frame reserve.
- `tx_stage_copy` (1, rw): copy framed payload from the MR straight into the TX DMA staging buffer (one copy instead of two).
- `zcopy_min_bytes` (0, rw): raw zero-copy threshold. See the note under Supported verbs.

**Reliability**
- `ack_timeout_min_ms` (0, rw): floor for the RC ACK timeout. Verbs timeouts below it are raised.
- `qp_timeout_ms` (5000, rw): fallback timeout for QPs without a verbs ACK timeout.

**Large dma-buf messages and recovery** (all *rw*, read per post or per frame)
- `raw_stripe_min_bytes` (1 MiB): dma-buf SENDs at least this large go over all lanes of the peer. 0 = one lane.
- `raw_stripe_links` (N): such SENDs also use the other cables to the same host. Y was clean in our tests on 2026-12-18 but gave our inference workload no speed-up; see Known gaps.
- `raw_stripe_links_gate` (Y): use the other cables only when nothing earlier on the QP is unacknowledged.
- `raw_stripe_equal` (Y): equal sub-streams over all paths. N = the older split (test only).
- `raw_resync` (Y): recover from a lost raw-stream frame (see Reliability).
- `rx_drop_flagged` (Y): drop CRC-error / overrun-flagged RX frames as lost. Acts only while `raw_resync=Y`.
- `busy_poll_cq` (Y): `poll_cq` on an empty CQ polls the native RX rings itself.
- `path_select_nolock` (N): small sends and ACKs pick their path without the global state lock (test).

**Completion handling and IRQs**
- `rx_wq_poll` (−1 = 1 for native, rw): where received frames are finished.
  - 0: the stock NHI path (system `events` kworker)
  - 1: `system_highpri_wq`
  - 2: the module's own `WQ_UNBOUND | WQ_HIGHPRI` workqueue, using the ring's `start_poll` hook
- `rx_wq_spin_ns` (10000, rw): how long the RX work keeps polling an empty ring before re-enabling its interrupt.
- `rx_supp_poll`, `tx_progress_poll` (−1, rw): supplemental 1 ms polling. 2 = continuous polling on a high-priority workqueue, which keeps one core busy.
- `ring_irq_cpus` (empty): CPUs for ring IRQs. Domain *D*, lane *L* uses entry `(D + 2L) mod count`.
- `nhi_interrupt_throttle_ns`, `tx_irq_throttle_ns` (0, rw): interrupt moderation. Needs `tb_ring_throttling`.
- `native_e2e` (−1): hardware end-to-end flow control on native rings. Auto turns it off on AMD NHIs; the comment cites TX completion wedges on Strix Halo with several E2E rings.

**Ethernet**
- `eth_enable` (0), `eth_ifname` (`tbe%d`), `eth_tx_max` (448, rw): see `tbe0` above.
- `roce_netdev`: netdev that supplies the RoCE GIDs.
- `tbnet` (`auto`): coexistence policy with `thunderbolt_net`. It is checked against the configuration; it does not load or unload `thunderbolt_net`.

**Apple interop (from upstream)**
- `tbnet_identity*`, `native_prtcstns`, `apple_prtcstns`, `apple_tx_*`, `apple_rx_*`: Apple FA57 / ThunderboltIP identity, UC SEND only. Not used on the ZBooks.

## Debugging

- debugfs, `/sys/kernel/debug/thunderbolt_ibverbs/`:
  - `summary`: profile, control mode, verbs object counts, and about 130 data-path counters (retransmits, RNR, timeouts, credit stalls, bad headers, reorder, CQ overflow).
  - `peers`: per rail — route, HopIDs, link speed/width, readiness, QP binds, TX/RX/control counters, credits, ring and polling statistics.
- RDMA hw_counters, `/sys/class/infiniband/usb4_rdmaN/hw_counters/`: the same data-path counters, readable without root. `data_rx_desc_flag_dropped` counts CRC/overrun-flagged frames.
- configfs, `/sys/kernel/config/thunderbolt_ibverbs/`: link metadata (backend, IPv4, GID selection) that validates the GID rules used by llama.cpp RPC and NCCL. It does not change the data path.
- Kernel log prefix `thunderbolt_ibverbs:`. Key lines:
  - `registered … ib_device usb4_rdmaN`
  - `native retransmit …`
  - `native SEND active timeout`
  - `native raw stream broken: …` (a lost frame, or `flagged frame dropped`), followed by a retransmit
  - `domain D lane L tx|rx ring … irq … -> cpu …`

## Changes in this fork

Dated comments in the code mark the ZBook work (2026-10 to 12-18):

| Date | Change | Why (from the code comment) |
|---|---|---|
| 10-20, 10-24 | dma-buf MR fixes: registration offset, write-combine ordering before completion | silent data loss at nonzero offsets; stale data seen by the GPU |
| 10-21 | Userspace `poll_cq` fast path (shared read-only completion counter page) | `poll_cq` syscalls were 100 % of the module's kernel time, 99.9 % of them empty |
| 10-21 | Hot polling mode (`rx_supp_poll` / `tx_progress_poll` = 2), hand-ported from an upstream fork | per-frame kworker hops dominated the profile |
| 11-07 | `rx_wq_poll`: finish RX frames on the module's own high-priority workqueue | messages waited behind other work in the shared `events` pool |
| 11-14 | `tx_irq_throttle_ns`, `rx_wq_spin_ns` | one TX completion IRQ per frame (336k/s at 11 Gb/s); RX work capped at ~9.2 Gb/s per cable and direction |
| 11-14 | `tx_stage_copy`, `native_write_striping`, `extra_lane_domains` | one copy instead of two; WRITE over both lanes; keep a ring for `thunderbolt_net` |
| 12-14 | `ring_irq_cpus` | a ring IRQ left on a slow second-CCD core (CPU 31) cut a cable from ~30 to ~24 Gb/s |
| 12-14 | `ack_timeout_min_ms` | under 4-ring saturation ACKs came 70–1100 ms late, beyond the 67 ms verbs timeout, causing spurious retransmits |
| 12-14 | tbv over ether (`tbe0`) | IP over `thunderbolt_net` needed its own NHI ring |
| 12-15 | `native_rx_ring_size`, cumulative PATH_CREDIT | RX rings dropped frames under 4-ring saturation and credits leaked |
| 12-16 | dma-buf SEND/SEND_IMM as raw streams, 2 MiB sub-streams, 64 MiB messages, lane striping, `busy_poll_cq` | a TP=2 engine exchanges activations from GPU memory with SEND |
| 12-17 | Send completions in send-queue order | two CPUs draining ACKs could push CQEs out of order; Gufo's TP exchange stopped on it |
| 12-17 | Two-cable striping (`raw_stripe_links`), HELLO v2 and per-host link identity (two commits from donnerkeule) | one QP used one cable |
| 12-18 | `raw_resync`, `rx_drop_flagged`, `data_rx_desc_flag_dropped`, hw_counters | under GPU load with both cables, the NHI flagged full-length RX frames as CRC error; they were placed as data and changed one model output |

## Measured on the ZBooks

From the node repository's report `tbthroughput/REPORT_20261214_F.md` (2026-12-14/15, v1.0.0 configuration):

| Test | Result |
|---|---|
| `ib_write_bw` 1 MiB, two cables, 4 rings, bidirectional | 143.7 / 132.7 Gb/s |
| One cable, one direction | 37.4 Gb/s |
| RDMA write latency, 64 KiB, half round trip | 23.6 µs |
| `tbe0` TCP, one flow | 30.8 Gb/s, 0 retransmits |
| 3 h stress (RDMA + TCP + integrity checks) | 0 retransmits, 0 errors, all integrity checks passed |

This version (2026-12-18), with Gufo's `distributed_tp_exchange_bench` on `usb4_rdma5`, `raw_stripe_links=Y`, two default runs each. Gufo's documented numbers for its own pair are 21 µs at 10 KiB and 6.8 GB/s bulk, so this fork is behind on both.

| Test | Result |
|---|---|
| Exchange p50, 10 KiB / 1 MiB / 4 MiB / 16 MiB | 26.4–27.9 µs / 197–212 µs / 759–785 µs / 4.12–4.67 ms |
| Bulk device-to-device, 512 MiB | 3.36–3.99 GB/s per direction |
| DeepSeek V4.1 Flash on Gufo TP=2, 432-prompt eval | identical outputs to the run before the fix; 11 flagged frames dropped and retransmitted; no restart |

## Known gaps

- Three 48 MiB SENDs in flight at once can fill the 64 MiB reorder buffer: `reorder store failed`, then a QP error. Seen once in about 21 test-suite runs.
- WRITE_WITH_IMM receive completions report `byte_len` 0. The same bug is open in donnerkeule ([neuhaus/donnerkeule#5](https://github.com/neuhaus/donnerkeule/pull/5)).
- CRC-flagged frames appeared only on one NHI (`c5:00.5`) under GPU load with both cables in use. The cause is unknown.
- With `raw_stripe_links=Y`, 512 MiB bulk is about half of donnerkeule's figure, and our inference prefill did not get faster.
- The provider's GUID-based device match never fires for real peers, because the kernel adds the peer ID to the GUID. Matching by name (`usb4_rdma*`) does the work.
- HELLO advertises UC, RC and multi-rail capability bits that the receiver does not read.
- `rx_supp_poll`'s description says "auto = native only", but the code treats auto as off.
- Kernel patches 0010-trace and 0011–0013 are present but not referenced by any `.nix` patch list.

## Repository layout

| Path | Contents |
|---|---|
| `kernel/` | The module: control plane (`native_control*.c`, `service.c`, `peer.c`, `rail.c`), rings and scheduling (`path.c`), verbs (`ibdev.c`), Ethernet (`eth.c`), Apple and ThunderboltIP interop (`apple.c`, `tbnet_*.c`), debugfs and configfs |
| `proto/` | Wire formats (`native_wire.h`, `native_data.h`, `apple_tx.h`) and shared logic used by the module and the smoke tests |
| `userspace/usb4_rdma/` | rdma-core provider |
| `userspace/bench/` | Verbs test programs (ping-pong, WRITE verify, GPU polling, GID probe, UC stress) and Python sweep runners |
| `kernel-workflow/patches/` | Thunderbolt core patches and nix patch stacks |
| `packaging/`, `tools/ci/` | DKMS and provider packages for Debian, Fedora, Arch and Ubuntu; CI build, install and VM smoke tests |
| `flake.nix`, `module.nix`, `nix/`, `lib/` | Nix packages, NixOS module, perftest plans |
| `bench/`, `docs/img/` | Upstream benchmark results and figures |

## Credits and license

- Upstream: [hellas-ai/thunderbolt-ibverbs](https://github.com/hellas-ai/thunderbolt-ibverbs), by George Whewell and contributors. That includes the driver design, Apple interop, nix, packaging and CI.
- Kernel patches 0011–0013 are upstream Linux Thunderbolt fixes by Sven Peter.
- Licenses:
  - Kernel module: GPL-2.0 ([LICENSE](LICENSE)).
  - `proto/` and the provider: mostly GPL-2.0 OR BSD-3-Clause.
  - `userspace/bench/*.c`: MIT.
