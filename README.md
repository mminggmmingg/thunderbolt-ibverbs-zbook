# thunderbolt-ibverbs-zbook

ZBook fork of [hellas-ai/thunderbolt-ibverbs](https://github.com/hellas-ai/thunderbolt-ibverbs): an InfiniBand verbs (RDMA) device emulated over
USB4/Thunderbolt NHI DMA rings, fixed and tuned for **two HP ZBook Ultra G1a running a tensor-parallel LLM across two cables**.

← Part of [zbook-thunderbolt-RDMA](https://github.com/mminggmmingg/zbook-thunderbolt-RDMA) (submodule `tbv/`). That repo has the host setup,
the measurement tools and reports, and the model pages.

> **Upstream's warning still applies.** This is a research driver: it is buggy, it is insecure, and it is not for production.

## At a glance (2026-12-16)

| | |
|---|---|
| Version | **v1.0.0** (2026-12-16), the first named release of this ZBook fork. The DKMS package version stays upstream's `0.3.4` |
| Branch | **`zbook-tbv-ether`** (this branch, repo default since 2026-12-16; code at `bd6a905`) is installed on both nodes. `zbook-gpu-direct-fixes` (the default until then) stops at the 2026-10-29 fixes |
| Upstream base | hellas-ai/thunderbolt-ibverbs v0.3.4 and later commits up to `d9c099b` (2026-10-16). Upstream's README is kept at the end of this page |
| Hardware | Two HP ZBook Ultra G1a 14 (Ryzen AI MAX+ PRO 395, Radeon 8060S `gfx1151`, 128 GB). Each has two USB4 host interfaces (NHI), and two cables join them directly |
| Kernel | Ubuntu 26.04.1, `7.0.0-1018-oem`, with a patched `thunderbolt.ko` ([`kernel-workflow/patches/`](kernel-workflow/patches/)) |
| Rings and devices | Two NHI ring pairs per cable (`lanes=2`): `usb4_rdma0`·`1` on cable 1, `usb4_rdma5`·`6` on cable 2 |
| IP link | **`tbe0`**, an Ethernet device inside this module ("tbv over ether"), 10.99.0.1 / 10.99.0.2. `thunderbolt_net` is not used |
| Users | [libtbvcoll](https://github.com/mminggmmingg/libtbvcoll) (vLLM TP all-reduce from GPU dma-buf memory, GLM-5.3-Flash in service), RCCL/NCCL through the userspace provider, and [llm-engine-for-libtbvcoll](https://github.com/mminggmmingg/llm-engine-for-libtbvcoll) (llama.cpp TP over RDMA SEND) |

## Results

All numbers come from `perftest` on host memory unless a row says otherwise. Rates are Gb/s summed over the listed rails.

**Bandwidth**

| Test | 10-29 (send path fixed) | 12-13 start | 12-13 + H2H | **12-15 (installed)** |
|---|---:|---:|---:|---:|
| 2 cables, both ways, 1 MiB | 45.15 | 43.6–45.9 | 80.08 | **143.73 / 132.68** (4 rings) |
| 2 cables, one way, 1 MiB | 21.45 | — | — | **74.61** (4 rings) |
| 1 cable, both ways, 1 MiB | — | 20.3 / 21.9 | — | **72.5** (2 rings; one way 37.4 = 96 % of the ≈38.8 line rate) |
| 1 path, RDMA READ, 1 MiB | — | 9.47–9.62 | 19.67 / 23.51 | 22.8 |

- **H2H** is the AMD USB4 host-to-host enhancement. It roughly doubles the link rate.
  - It is a host-side setting, not part of this module. The root repo's [`host/`](https://github.com/mminggmmingg/zbook-thunderbolt-RDMA/tree/main/host) has it.
  - It is volatile: a boot/connect service re-applies it, but only for an enrolled peer.
- **The rest of the gain since 12-13 comes from this branch:**
  - IRQ pinning lifted the slow cable from about 24 to 30 Gb/s one way.
  - Two rings per cable add 19–37 %.

**Latency** (`ib_write_lat`, one way = RTT/2, typical):

| Size | 12-13 start | 12-13 + H2H | 12-15, 2 rings per cable | 12-15, 1 ring per cable |
|---:|---:|---:|---:|---:|
| 4 KiB | 8.94 µs | 6.37 µs | 6.41 µs | 5.89 µs |
| 24 KiB | — | — | 10.81 µs | 10.78 µs |
| 48 KiB | — | — | 17.41 µs | 17.31 µs |
| 64 KiB | 70.09 µs | 23.55 µs | — | — |

**`tbe0` (tbv over ether)**

| Test | `thunderbolt_net` (before) | `tbe0` |
|---|---|---|
| TCP, one flow (iperf3) | 30.4 Gb/s, 6,000–10,000+ retransmits | **30.8 Gb/s, 0 retransmits** |
| ping p50 while 2 cables run RDMA both ways (2 rings) | 0.28 ms | **0.038 ms** |
| ping p99 / max under 4-ring saturation | — | 3.6 ms / 5.8 ms (27.5 / 95 ms before the RX ring fix) |

**Integrity and endurance**

- **`rdma_verify`** (root repo `tbthroughput/verify/`) checks:
  - random lengths 1 B–4 MiB at unaligned offsets, with PRNG patterns;
  - several QPs sharing one MR, with 64-byte guards around each WRITE target;
  - RDMA READ, compared too.
- **Every build in this table passed `rdma_verify`** on both cables with 1 and 4 QPs.
- **3-hour stress of the installed configuration (12-15):**
  - Load: mixed RDMA on 4 rings, bulk TCP over `tbe0`, and GLM runs.
  - Result: 0 retransmits, 0 errors, RDMA and TCP integrity all passed.
- **The RX ring fix (`bd6a905`) was checked under 4-ring saturation:**
  - Load: deep queue for 5 min, then deep queue plus TCP for 5 min.
  - Result: no failures. debugfs shows 0 lost frames, 0 reorder drops, 0 ACK errors and 0 missing credits.

**In applications** (details in the linked repositories):

| Workload | Result |
|---|---|
| vLLM GLM-5.3-Flash TP=2 with libtbvcoll, MTP k=3 (12-15) | 28.8–29.5 t/s with the root repo's `hgkeep` (28.1–28.2 without); 131k-token prefill 279.7 s (291 s on 12-13) |
| vLLM GLM-5.3-Flash TP=2, libtbvcoll over tbv vs RCCL over TCP (10-27) | 20.9–21.3 vs 17.3–17.4 t/s (+21 %) |
| llama.cpp 2-node TP, Qwen3.8-Flash-Next (11-18) | decode 46.7 t/s, MTP 68.1 t/s; two all-reduces per layer as RDMA SENDs |

## Installed load options

`/etc/modprobe.d/thunderbolt_ibverbs.conf` on both nodes (installed by the root repo's `host/install/f_mode.sh`):
```
options thunderbolt_ibverbs profile=linux_perf bind_services=1 allocate_rings=1 start_rings=1 negotiate_native=1
  enable_tunnels=1 register_verbs=1 tbnet=prefer_rdma roce_netdev=tbe0 native_tx_max_inflight=64
  native_fragment_striping=1 lanes=2 rx_supp_poll=-1 tx_progress_poll=-1 rx_wq_poll=2
  eth_enable=1 ring_irq_cpus=12,2,14,6 ack_timeout_min_ms=1000 native_rx_ring_size=4096
```
`/etc/modprobe.d/zbook-netmode.conf` blacklists `thunderbolt_net`. Defaults that stay on: `rx_wq_spin_ns=10000`, `tx_stage_copy=Y`.

## Switches added in this fork

| Parameter | Default | What it does | On the ZBooks |
|---|---|---|---|
| `eth_enable` | 0 | Creates the `tbe%d` Ethernet device ("tbv over ether") and advertises it to the peer in HELLO (`CAP_ETH`). Packets up to 64 KiB travel as up to 17 back-to-back data frames, ahead of queued RDMA data and behind control frames. TSO and unfinished checksums pass through; the peer's TCP receives GSO packets | **1**. Replaces `thunderbolt_net`: no ring conflict with `lanes=2`, 0 retransmits |
| `eth_ifname`, `eth_tx_max` | `tbe%d`, 448 | Device name; frames queued or in flight before the netdev queue stops | defaults |
| `ring_irq_cpus` | empty | Pins this module's ring IRQs: the rings of domain D, lane L use entry (D + 2·L) mod count. Empty keeps the kernel's choice | **12,2,14,6**. The kernel had put one cable's IRQ on CPU 31 (second CCD); the TX staging copy runs on the IRQ CPU, so that cable lost 20–25 % |
| `ack_timeout_min_ms` | 0 | Raises RC ACK timeouts below this floor (the IB local ACK timeout is a minimum wait) | **1000**. Under saturation ACKs came back after 70 ms–1.1 s, past the 67 ms verbs timeout of perftest and libtbvcoll, and the spurious retransmits broke WRITE reassembly |
| `native_rx_ring_size` | 1024 | RX ring frames (256–4096). The data credit window stays ≤ 768; the rest is reserve for ACK and credit frames, which credits do not bound | **4096**. With 1024, 4-ring saturation overflowed the reserve and lost credit frames for good |
| `rx_wq_poll` | −1 (auto → 1) | Finish received frames in a high-priority work (1 = `system_highpri_wq`, 2 = this module's unbound high-priority queue, 0 = stock NHI path) | **2**. Link delays over 1 ms went to 0 |
| `rx_wq_spin_ns` | 10000 | Keep polling the RX ring this long after it runs empty before re-arming its interrupt | default. RX interrupts 277–303k/s → 1.5k/s, both rails even |
| `tx_stage_copy` | Y | Copy framed send payloads once, straight into the TX staging buffer | default |
| `tx_irq_throttle_ns` | 0 | NHI interrupt throttling for the TX data ring alone | off (−1.6 to −2.7 % on one cable) |
| `extra_lane_domains` | all | Domains where lanes ≥ 1 may bind | all. It existed to keep `lanes=2` off the `thunderbolt0` domain; with `tbe0` there is no conflict |
| `native_write_striping` | N | Stripe RC WRITE over the peer's lanes | **broken**: a `ib_write_bw` stream never completes. Keep N |

**Wire protocol additions** (both peers must run this branch to use them; an older peer simply does not advertise them):

- `TBV_NATIVE_DATA_OP_ETH` (12) with HELLO capability `CAP_ETH` (bit 3).
- Cumulative `PATH_CREDIT` with capability `CAP_CREDIT_CUM` (bit 4).
  - Each credit frame also carries the running total, so a lost credit frame is made good by the next one.
  - A jump beyond the window resyncs the count (the peer's path restarted).

## What changed in this fork

| Date | Commit | Change | Effect |
|---|---|---|---|
| 10-25 | `0269836` | dma-buf (GPU) MRs: TX streams from the NHI-mapped dma-buf (zero-copy), RX writes through a `dma_buf_vmap` mapping; userspace CQ fast path (shared completion counter, no `poll_cq` syscall when idle) | GPU-direct all-reduce for libtbvcoll |
| 10-25 | `8ee9b96` | Reserve credits for a whole raw stream before starting it | Fixed a permanent rail deadlock at vLLM batch 128 |
| 10-25 | `b9a5032` | Upstream DPRX fixes (v7.3) as `kernel-workflow` patches 0011–0013 | Reboot no longer hangs after a dock was plugged and unplugged |
| 10-29 | `4110684`, `4c5512b`, `c3429d7` | Skip needless send cancel scans; walk the umem scatterlist from the last position | 2 cables both ways, 1 MiB: 12.0 → 45.2 Gb/s |
| 10-29 | `9a35117` | Wait for queued frames before retrying an RNR-NAKed SEND | llama.cpp RPC over RDMA no longer fails with `RNR_RETRY_EXC_ERR` |
| 11-07 – 11-14 | `22e32aa`, `696f78e`, `51f8a01`, `946961a`, `b3a85e7`, `b169814` | `rx_wq_poll`, `rx_wq_spin_ns`, `tx_stage_copy`, `tx_irq_throttle_ns`, `extra_lane_domains`, `native_write_striping` | See switches |
| 12-14 – 12-15 | `d58577d`, `b66be56`, `b3af359`, `40eea24`, `4dcabc3` | tbv over ether (`tbe0`): net device, rail-event race fixes, ETH queue ahead of RDMA data, 64 KiB TSO packets, GSO delivery | ping under RDMA load 89 ms → 0.04 ms; TCP 13.5 → 30.8 Gb/s, 0 retransmits |
| 12-15 | `dafab94`, `85d96c9` | `ring_irq_cpus` per domain and lane | 2 cables both ways (2 rings, H2H) 89.7/81.5 → 119/97 Gb/s |
| 12-15 | `00e4416` | `ack_timeout_min_ms`; `tbe0` kick on its own unbound queue, only when the ring is idle | Fixed QP failures under 4-ring + TCP saturation |
| 12-15 | `bd6a905` | `native_rx_ring_size` with the data window capped at 768; cumulative `PATH_CREDIT` | Fixed lost frames and missing credits under 4-ring saturation |

Every commit message carries its own measurements. Further write-ups in the root repo:

- `tbthroughput/NOTES.md`: dated throughput log (Korean).
- `tbthroughput/F_tbv_ether_journal.md`: design and test journal of tbv over ether.
- `tbthroughput/REPORT_20261214_F.md`: the 12-13 – 12-15 report.

## Build and load on the ZBooks

1. **Patched `thunderbolt.ko`.** Apply [`kernel-workflow/patches/`](kernel-workflow/patches/) to the `drivers/thunderbolt` sources of the
   running Ubuntu OEM kernel and install the result. The DPRX patches 0011–0013 apply with GNU patch (offsets, fuzz ≤ 2); `git apply`
   rejects them.
2. **Build tbv against that exact tree**, using its headers and its `Module.symvers`, not the stock `/usr/src/linux-headers`.
   - The root repo's `tbthroughput/tp2/build-ether.sh` does this.
   - A "disagrees about version of symbol" error means wrong headers. Do not work around it: a module built against a hand-made symvers
     once oopsed both nodes (2026-10-28).
   - Test a new module on one node first.
3. **Install the F-mode host files** with the root repo's [`host/install/f_mode.sh install`](https://github.com/mminggmmingg/zbook-thunderbolt-RDMA/tree/main/host) (needs root).
   - It writes the options above and blacklists `thunderbolt_net`.
   - It adds the udev rule and service that bring up `tbe0` and the rails, and turns IPv6 off on `tbe0`.
   - IPv6 must be off because an IPv6 link-local address races IPv4 for GID 1, and perftest then fails with "Incompatibility issue with GID types".
   - `f_mode.sh uninstall` restores the backed-up files. Reboot both nodes after either.
4. **Check:**
   - `ibv_devices` lists `usb4_rdma0`, `1`, `5`, `6`, and `ip addr show tbe0` has the IPv4 address.
   - Run `rdma_verify` on both cables with 1 and 4 QPs.
   - Run `ib_write_bw` on each device against the peer.
   - Watch the kernel log for `native retransmit`, `active timeout` or `WRITE discarded`.

Device order from `ibv_devices` can differ between the nodes after a module reload. Pick devices by name, so both ends of a link use the same cable.

## Limitations (on these machines)

- **Only Linux ↔ Linux** (native transport) was used. The Apple-compatible transport was not tested on this fork. `tbe0` needs both peers to run this branch.
- **Late ACKs are hidden, not fixed.** Under full saturation ACKs can still arrive 70 ms–1.1 s late; `ack_timeout_min_ms` only keeps that
  from tearing down QPs.
- **Per-path send queue limit** is `tx_ring_size × 64` = 65,536 frames (≈253 MiB). Larger postings fail with `Couldn't post send`.
  Real workloads stay far below it.
- **`native_write_striping=Y` is broken** (see switches).
- **Small transfers pay a fixed cost.** A 24 KiB one-way write takes about 10.8 µs. In GLM decode the all-reduce segments are about 5 % of
  a step, and most of their time is software outside this module (libtbvcoll).
- **Temperatures.** Both nodes reach Tctl ≈ 100 °C (Tjmax) under combined GPU and link load.
- **IOMMU translation stays on** for the NHIs (Thunderbolt DMA protection). Passthrough did not explain any remaining gap and is not recommended.

## License

The kernel module is GPL-2.0-only, as upstream (see the upstream License section below).

---

## Upstream README (hellas-ai/thunderbolt-ibverbs)

Everything below is upstream's README, unchanged except that the photo shows the ZBook pair. Commands and links point at upstream.

[![Hydra module](https://img.shields.io/endpoint?label=hydra%20module&url=https%3A%2F%2Fhydra.hellas.ai%2Fjob%2Fhellas%2Fthunderbolt-ibverbs%2Fx86_64-linux.thunderbolt-ibverbs%2Fshield&cacheSeconds=60)](https://hydra.hellas.ai/job/hellas/thunderbolt-ibverbs/x86_64-linux.thunderbolt-ibverbs)

*** WARNING ***

this is a research driver. It is buggy, it is insecure, it is not for production.
for context, narrative, notes and benchmarks see the Hellas blog post:
https://blog.hellas.ai/blog/thunderbolt-ibverbs/

### what is it?
a linux kernel module + userspace shim to emulate an InfiniBand RDMA verb device across generic usb4/thunderbolt4 DMA rings

![Two HP ZBook Ultra G1a (Ryzen AI MAX+ PRO 395) connected directly over two USB4 cables](docs/img/zbook-zbook.jpeg)

### does it work?
yes! obviously not as well as real hardware, but better than onboard ethernet and lower latency than RXE-over-`thunderbolt-net`

![Per-rail bandwidth by verb (read / write / send), strix-1 ↔ strix-2: native usb4_rdma vs RXE over thunderbolt-net vs RXE over 2.5G LAN](docs/img/bw_vs_size.svg)

![One-way latency by verb (read / write / send), 1 QP, 64 B → 1 MiB, native usb4_rdma vs RXE over thunderbolt-net vs RXE over 2.5G LAN](docs/img/lat_vs_size.svg)

### does it do anything useful?
with my two 128GB devices, i can:

 - perform inference at ~20 tok/s on a 230B-param MoE model that doesn't fit on a single device — ~30% faster than running the same TP=2 split over TCP-over-Thunderbolt ([MiniMax-M2.7 TP=2 on 2× Strix Halo](https://blog.hellas.ai/blog/thunderbolt-ibverbs/5-closing/))
 - make batch=1 inference go faster with TP=2 than single node ([Llama-3.1-8B solo vs TP=2 4-HCA RDMA](https://blog.hellas.ai/blog/thunderbolt-ibverbs/4-thunderbolt-ibverbs/#vllm-benchmarks))
 - full finetune a 12b param model 11x faster than ethernet ([Gemma 3 12B full FSDP train wall time](https://blog.hellas.ai/blog/thunderbolt-ibverbs/4-thunderbolt-ibverbs/#finetune))

### i can do that better by doing xyz..
okay

### is it slop?
i guess

### how do i use it?
tell your agent- check out github.com/hellas-ai/thunderbolt-ibverbs and find out how we can use it

### no, really, how do i use it?
at a high level:

1. load the kernel module on the host (instructions per OS in [Install From GitHub Releases](#install-from-github-releases) below) — creates an IB device in `/sys/class/infiniband` per visible HCA
2. connect usb4 cables between hosts
3. run your workload against the device

### run inside a stock pytorch / vllm / llama.cpp container

the kernel module stays on the host. inside the container you just need our libibverbs provider so the stock `libibverbs.so` enumerates the device. drop the .deb in for your container's ubuntu codename:

```sh
docker run --rm -it \
    --device=/dev/infiniband \
    --cap-add=IPC_LOCK --ulimit memlock=-1 \
    pytorch/pytorch:latest bash

# inside the container — pick .jammy for ubuntu 22.04, .noble for 24.04:
apt install -y ibverbs-utils \
    https://github.com/hellas-ai/thunderbolt-ibverbs/releases/latest/download/usb4-rdma-provider_0.3.0.jammy_amd64.deb

ibv_devices
# device          	   node GUID
# ------          	----------------
# usb4_rdma0      	...
```

NCCL / UCX / perftest inside the container then see `usb4_rdma*` as a normal IB device.

if you want a batteries-included image with vllm / llama.cpp / rdma-core-usb4 / perftest already baked in (heavier — a few GB), use the ibverbs-enabled docker images from [github.com/hellas-ai/nix-strix-halo](https://github.com/hellas-ai/nix-strix-halo).

### that sounds complicated, is there any easier way?
sure, download and write the usb-bootable image from here, insert it into your machines, hit f11 while its booting to select the usb stick

For a repeatable two-node vLLM transport smoke, use the packaged bench helper.
It starts Ray, runs a tiny TP=2 vLLM workload, captures
`/sys/kernel/debug/thunderbolt_ibverbs/summary` before/after, and fails if the
TP run completes without moving RDMA counters:

```sh
tbv_vllm_smoke.sh \
  --hosts 192.168.23.136,192.168.23.192 \
  --iface eno1 \
  --transport native \
  --hca usb4_rdma5 \
  --wrapper /path/to/vllm-env \
  --require-rdma auto
```

### Status

- Native Linux-to-Linux verbs transport is the main path.
- Apple-compatible transport exists, but is still experimental.
- The module builds against stock kernels, but needs Linux 6.14 or newer
  (or this flake's `linux-thunderbolt` kernel) for the maintainer-tree
  Thunderbolt/USB4 subsystem changes it relies on.
- `nhi_interrupt_throttle_ns` is active only on kernels that export
  `tb_ring_throttling()`.
- The Nix flake targets stock Linux 7.2 and provides a patched Linux 7.2
  kernel with the remaining local Thunderbolt fixes and ring diagnostics.
- Debian, Fedora, Arch, and Nix builds are exercised in CI.

### License

The kernel module is licensed under GPL-2.0-only, matching the SPDX tags in the
kernel sources and `MODULE_LICENSE("GPL")`.

Small userspace-facing test and protocol helper files that say
`GPL-2.0 OR BSD-3-Clause` may be used under either license.

### Install From GitHub Releases

Pre-built DKMS source packages are attached to GitHub Releases:

  https://github.com/hellas-ai/thunderbolt-ibverbs/releases

Each release ships two packages per distro: the DKMS source package for the
kernel module, and a userspace libibverbs provider so `ibv_devices` and
downstream RDMA tools (NCCL, perftest, vllm) enumerate the device.

```sh
# Debian or Ubuntu (needs Linux 6.14+)
sudo apt install \
    ./thunderbolt-ibverbs-dkms_<ver>_all.deb \
    ./usb4-rdma-provider_<ver>_amd64.deb

# Fedora
sudo dnf install \
    ./thunderbolt-ibverbs-dkms-<ver>-1.noarch.rpm \
    ./usb4-rdma-provider-<ver>-1.x86_64.rpm

# Arch
sudo pacman -U \
    ./thunderbolt-ibverbs-dkms-<ver>-1-any.pkg.tar.zst \
    ./usb4-rdma-provider-<ver>-1-x86_64.pkg.tar.zst
```

DKMS builds the kernel module against your running kernel on install and
rebuilds it after every kernel upgrade. Older kernels need the
`linux-thunderbolt` build from this flake — see "Nix Thunderbolt Kernel" below.

### Requirements

Install matching kernel headers and the basic module build tools.

Debian or Ubuntu:

```sh
sudo apt install build-essential dkms git kmod "linux-headers-$(uname -r)" rdma-core perftest
```

Fedora:

```sh
sudo dnf install dkms gcc git kernel-devel kernel-headers kmod make rdma-core perftest
```

Arch Linux:

```sh
sudo pacman -S --needed base-devel dkms git kmod linux-headers rdma-core perftest
```

### Install With DKMS

```sh
git clone https://github.com/hellas-ai/thunderbolt-ibverbs.git
cd thunderbolt-ibverbs

sudo make dkms-add
sudo make dkms-build
sudo make dkms-install
```

These targets read the module name and version from `dkms.conf`. Build and
install default to the running kernel; use `KVER=<kernel-release>` on both
commands to target another installed kernel with matching headers.

After a kernel upgrade, DKMS should rebuild the module for the new kernel.

To remove it:

```sh
sudo make dkms-remove
```

This removes the version declared in the current checkout from all kernels.

CI runs this add/build/install/remove sequence on Debian, Fedora, and Arch,
and separately verifies the release packages. These container checks verify
installation on disk; loading the driver and transferring data require the
VM and hardware tests.

### Build Without DKMS

For a one-off build against the running kernel:

```sh
make KVER="$(uname -r)"
sudo make KVER="$(uname -r)" modules_install
sudo depmod -a
```

### Nix

Build the module package:

```sh
nix build github:hellas-ai/thunderbolt-ibverbs#thunderbolt-ibverbs
```

Other flake outputs:

```sh
nix build github:hellas-ai/thunderbolt-ibverbs#rdma-core-usb4   # libibverbs + usb4_rdma provider
nix build github:hellas-ai/thunderbolt-ibverbs#perftest         # ib_write_bw/ib_send_bw/... linked against rdma-core-usb4
nix build github:hellas-ai/thunderbolt-ibverbs#bench-tools      # u4_pingpong, uc_oneway, rc_write_*, tbv_perftest_runner, etc.
```

`nix develop` drops you in a shell with the module headers, `rdma-core-usb4`,
`perftest`, and the bench tools on PATH.

For benchmark hosts that need SSH aliases or a jump host, pass an SSH config to
the generated runner:

```sh
nix run .#tbv-perftest -- \
  --ssh-config /tmp/tbv_ssh_config \
  --hosts goblin,mbp-tb \
  --data-addrs goblin=192.168.0.1,mbp-tb=192.168.0.2
```

On NixOS, add the flake input and import the module:

```nix
{
  inputs.thunderbolt-ibverbs.url = "github:hellas-ai/thunderbolt-ibverbs";

  outputs = { nixpkgs, thunderbolt-ibverbs, ... }: {
    nixosConfigurations.host = nixpkgs.lib.nixosSystem {
      system = "x86_64-linux";
      modules = [
        thunderbolt-ibverbs.nixosModules.default
        {
          hardware.thunderbolt-ibverbs.enable = true;
        }
      ];
    };
  };
}
```

Downstream flakes can compose the package set through the default overlay:

```nix
{
  nixpkgs.overlays = [
    thunderbolt-ibverbs.overlays.default
  ];
}
```

The overlay provides `rdma-core-usb4`, `thunderbolt-ibverbs`,
`thunderbolt-ibverbs-perftest`, and `thunderbolt-ibverbs-bench-tools` on Linux.

### Load And Use

Connect the Thunderbolt/USB4 hosts first. On both Linux peers, load the module
with the native Linux transport enabled:

```sh
sudo modprobe thunderbolt_ibverbs \
  profile=linux_perf \
  bind_services=1 \
  allocate_rings=1 \
  start_rings=1 \
  negotiate_native=1 \
  enable_tunnels=1 \
  register_verbs=1
```

If userspace needs a RoCE netdev for GID metadata, pass one explicitly:

```sh
sudo modprobe thunderbolt_ibverbs \
  profile=linux_perf \
  bind_services=1 allocate_rings=1 start_rings=1 \
  negotiate_native=1 enable_tunnels=1 register_verbs=1 \
  roce_netdev=thunderbolt0
```

Check that the device registered:

```sh
dmesg | grep thunderbolt_ibverbs
ibv_devices
rdma link
```

With `perftest` installed, select the reported RDMA device explicitly:

```sh
# peer A
ib_write_bw -d usb4_rdma0

# peer B
ib_write_bw -d usb4_rdma0 <peer-a-address>
```

Unload the module before changing static load parameters:

```sh
sudo modprobe -r thunderbolt_ibverbs
```

To make a known-good configuration persistent, put the options in
`/etc/modprobe.d/thunderbolt-ibverbs.conf`.

### Useful Parameters

```text
profile=linux_perf|mac_compat|mixed
tbnet=auto|allow|prefer_rdma|block
lanes=auto|N|MIN-MAX
register_verbs=0|1
native_wr_striping=0|1
native_fragment_striping=0|1
zcopy_min_bytes=<bytes>
qp_timeout_ms=<ms>
nhi_interrupt_throttle_ns=<ns>
```

Run `make -C kernel help` for the full parameter list.

### Nix Thunderbolt Kernel

The default Nix module package targets stock Linux 7.2. The flake also exposes
`linux-thunderbolt`: nixpkgs' `linuxPackages_7_2.kernel` with the remaining local
Thunderbolt fixes and ring diagnostics. Both use nixpkgs' kernel configuration.
The upstream USB4STREAM/XDomain changes are included in Linux 7.2, so the flake
no longer carries their backports or a separate maintainer-tree source input.

```sh
nix build .#linux-thunderbolt
nix build .#thunderbolt-ibverbs-linux-thunderbolt
```

On NixOS, use that kernel package set and enable the module:

```nix
{ pkgs, inputs, ... }:
let
  system = pkgs.stdenv.hostPlatform.system;
  tbv = inputs.thunderbolt-ibverbs.packages.${system};
in {
  boot.kernelPackages = pkgs.linuxPackagesFor tbv.linux-thunderbolt;
  hardware.thunderbolt-ibverbs.enable = true;
}
```

Hydra evaluates the same path through
`hydraJobs.x86_64-linux.linux-thunderbolt` and
`hydraJobs.x86_64-linux.thunderbolt-ibverbs-linux-thunderbolt`.
VM smoke tests boot both stock and patched Linux 7.2, load the corresponding
module, and verify legacy versus source-aware native control respectively.
