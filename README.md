# thunderbolt-ibverbs-zbook

ZBook fork of [hellas-ai/thunderbolt-ibverbs](https://github.com/hellas-ai/thunderbolt-ibverbs): an InfiniBand verbs (RDMA) device emulated over
USB4/Thunderbolt NHI DMA rings, fixed and tuned for **two HP ZBook Ultra G1a running a tensor-parallel LLM across two cables**.

← Part of [zbook-thunderbolt-RDMA](https://github.com/mminggmmingg/zbook-thunderbolt-RDMA) (submodule `tbv/`): host bring-up, throughput notes, models.

> **Upstream warning still applies:** this is a research driver. It is buggy, it is insecure, it is not for production.

- **Upstream base:** hellas-ai/thunderbolt-ibverbs v0.3.4 and later commits up to `d9c099b` (2026-10-16). Upstream's README is kept unchanged
  at the end of this page ([Upstream README](#upstream-readme-hellas-aithunderbolt-ibverbs)).
- **Hardware:** two HP ZBook Ultra G1a 14 (Ryzen AI MAX+ PRO 395, Radeon 8060S `gfx1151`, 128 GB), each with two USB4 host interfaces (NHI),
  joined directly by two cables → RDMA devices `usb4_rdma0` (domain 0) and `usb4_rdma5` (domain 1). The IP link `thunderbolt0` runs on domain 1.
- **Kernel:** Ubuntu 26.04.1, `7.0.0-1018-oem` (since 2026-11-14; `7.0.0-1015-oem` before) with a patched `thunderbolt.ko`
  ([`kernel-workflow/patches/`](kernel-workflow/patches/)).
- **Users on these machines:**
  - [libtbvcoll](https://github.com/mminggmmingg/libtbvcoll): vLLM tensor-parallel all-reduce, with dma-buf GPU memory regions.
  - RCCL/NCCL through the userspace provider.
  - [llm-engine-for-libtbvcoll](https://github.com/mminggmmingg/llm-engine-for-libtbvcoll): llama.cpp RPC with all-reduce over RDMA SEND.

| Branch / path | Contents |
|---|---|
| `zbook-gpu-direct-fixes` (this branch, default) | ZBook fixes up to 2026-10-29 (`9a35117`): GPU-direct dma-buf MRs, credit deadlock, send path, RNR |
| `rx-highpri-poll` → `rx-wq-spin` → `tx-stage-copy` → `tx-irq-throttle` → `lane-domains` → `write-striping` | Stacked feature branches (2026-11-07 – 11-14), each on top of the previous one. **The nodes run the top of this stack** (see below) |
| [`kernel/`](kernel/) | the module (`ibdev.c` verbs, `path.c` rings and scheduling, `service.c` lanes and domains, …) |
| [`userspace/usb4_rdma/`](userspace/usb4_rdma/) | libibverbs provider |
| [`kernel-workflow/patches/`](kernel-workflow/patches/) | `thunderbolt` core patches (XDomain protocol handlers, ring debugfs, upstream DPRX fixes 0011–0013) |
| `bench/`, `userspace/bench/`, `tools/` | upstream benchmark and test tools |
| root repo `tbthroughput/` | our perftest scripts, `verify/rdma_verify.c` (data integrity) and `verify/send_rnr.c` (RNR repro), throughput notes |

## Current results (2026-11-15)

**Running build:** module srcversion `CBBA15DB…`, built from the `write-striping` head (`b169814`) against the patched `thunderbolt` tree of
`7.0.0-1018-oem`, installed on both nodes on 2026-11-15. The switches added in that stack keep their default (off) values unless listed here.

Load options (`/etc/modprobe.d/thunderbolt_ibverbs.conf`; the root repo's `host/etc/` has the 2026-10-25 version without `rx_wq_poll`):
```
options thunderbolt_ibverbs profile=linux_perf bind_services=1 allocate_rings=1 start_rings=1 negotiate_native=1
  enable_tunnels=1 register_verbs=1 tbnet=prefer_rdma roce_netdev=thunderbolt0 native_tx_max_inflight=64
  native_fragment_striping=1 lanes=1 rx_supp_poll=-1 tx_progress_poll=-1 rx_wq_poll=2
```
Our switches that are on: `rx_wq_poll=2`, `rx_wq_spin_ns=10000` (default), `tx_stage_copy=Y` (default).

**Bandwidth** — `ib_write_bw`, host memory, Gb/s, sum over the listed rails:

| Test | 2026-10-28 baseline (10-25 fixes) | 2026-10-29 (3 send-path fixes) | 2026-11-15 (current build) |
|---|---:|---:|---:|
| 1 cable, one way, 64 KiB / 1 MiB | 8.0–8.3 / 5.7–5.9 | 10.7 (64 KiB, 4 QPs) | **10.83 / 11.04** |
| 2 cables, one way, 1 MiB | 7.0–7.8 | **21.45** | — |
| 2 cables, both ways, 64 KiB / 1 MiB | 37.3 / 11.8 | 44.69 / 45.15 | **45.29 / 46.35** |
| 3 rings (`lanes=2` on cable 1) + cable 2, both ways, 64 KiB / 1 MiB | — | — | 64.60 / 64.92 (opt-in, see switches) |

- Since 2026-10-29 every size, QP count and direction reaches ≈10.7–11.3 Gb/s per cable and direction.
- That is the cap of **one NHI ring pair**, not of the cable: two rings on one cable (`lanes=2`) give 22.2 Gb/s one way.
- With `rx_wq_spin_ns` (2026-11-14) two cables both ways reached 46.6 / 47.1 Gb/s, and the two rails became even.
- The 1-cable one-way stream sometimes runs at ≈9 Gb/s instead of ≈11. The cause is an environment state, not found yet. The overnight
  monitor of 2026-11-15 (previous build, 18 samples) saw only the ≈11 state.

**Latency:**
- `ib_write_lat` one way (RTT/2), 2026-10-28: ≈9 µs + size / ≈6.3 Gb/s. 2 B 8.9 µs, 4 KiB 12.8 µs, 10 KiB 19.8 µs (rail 0, typical).
- `ib_send_lat` 10 KB median, current build: 14.4 / 14.2 µs (2026-11-15).

**Integrity** — `rdma_verify` (root repo `tbthroughput/verify/`): random lengths 1 B–4 MiB, unaligned offsets, PRNG patterns, several QPs
sharing one MR, 64-byte guards around each WRITE target, RDMA READ compared too.
- 2026-10-29: 726 MiB written and 715 MiB read on both cables with 1 and 4 QPs, 0 mismatched bytes.
- The 2026-11-14/15 builds passed 4/4 (both cables, 1 and 4 QPs). An overnight monitor on 2026-11-15 (previous build `49717AAA…`,
  18 samples) passed 12/12 with no tbv errors.

**In applications** (details in the linked repositories):

| Workload | Result |
|---|---|
| vLLM GLM-5.3-Flash TP=2, libtbvcoll over tbv vs RCCL over TCP (2026-10-27) | 20.9–21.3 vs 17.3–17.4 tok/s (+21 %) |
| libtbvcoll 4 MiB all-reduce (2026-10-29) | 1,590–1,617 µs ≈ 21 Gb/s, at the ring cap |
| llama.cpp 2-node TP, Qwen3.8-Flash-Next (2026-11-18) | decode 46.7 t/s, MTP 68.1 t/s; 2 all-reduces per layer as RDMA SENDs |

**Switches added in this fork**

| Parameter | Default | What it does | Result on the ZBooks |
|---|---|---|---|
| `rx_wq_poll` | −1 (auto → 1) | finish received frames in a high-priority work (1 = per-CPU `system_highpri_wq`, 2 = our unbound high-priority workqueue, 0 = stock NHI path) | most >1 ms all-reduce delays came from the stock path. With `=2`, >1 ms link delays went to 0 and llama.cpp decode +1.2 %. **We use 2** |
| `rx_wq_spin_ns` | 10000 | keep polling the RX ring this long after it runs empty, before re-arming its interrupt (runtime-changeable) | RX interrupts 277–303k/s → 1.5k/s; 2 cables both ways 42.1 / 43.4 → 46.6 / 47.1 Gb/s; 10 KB latency median −0.7 to −1.1 µs |
| `tx_stage_copy` | Y | copy framed send payloads once, straight into the TX staging buffer | bandwidth unchanged (the sender was not the bottleneck); 10 KB latency median 15.9 → 15.3 µs |
| `tx_irq_throttle_ns` | 0 | NHI interrupt throttling for the TX data ring alone | 16000: TX interrupts −82 %, sender CPU 1.57 → 1.49 cores, but 1 cable −1.6 / −2.7 % → **off** |
| `extra_lane_domains` (+ `lanes=2`) | all domains | bitmask of domains where lanes ≥ 1 may bind, so `lanes=2` can leave the `thunderbolt0` domain alone | `lanes=2 extra_lane_domains=1`: two rings on cable 1, 22.2 Gb/s one way, 64.6–64.9 Gb/s both ways on three rails. llama.cpp decode none −0.5 %, MTP −1.1 % (small all-reduces lose to striping) → **off** |
| `native_write_striping` | N | stripe RC WRITE over the peer's lanes | **broken**: an `ib_write_bw` stream never completes (the receiver parks early fragments of the active WRITE and never merges them). Keep N; the engine uses SEND only |

## What changed in this fork

| Date | Commit | Change | Effect |
|---|---|---|---|
| 10-25 | `0269836` | dma-buf (GPU) MRs: TX streams from the NHI-mapped dma-buf (zero-copy), RX writes through a `dma_buf_vmap` mapping; userspace CQ fast path (shared completion counter, no `poll_cq` syscall when idle); optional RX supplemental polling | GPU-direct all-reduce for libtbvcoll |
| 10-25 | `ab18638` | `wmb()` after the RX payload copy into a dma-buf vmap | needed for write-combining mappings. It did not fix the corruption it was written for, which was on the sender's GPU L2 (fixed in libtbvcoll, `TBV_UNCACHED=1`) |
| 10-25 | `8ee9b96` | reserve credits for a whole raw stream before starting it | fixed a permanent rail deadlock at vLLM batch 128 (both nodes at `tx_credits=0/768`) |
| 10-25 | `b9a5032` | kernel-workflow: upstream DPRX fixes (v7.3, Cc: stable) as patches 0011–0013 | reboot no longer hangs after a Thunderbolt dock was plugged and unplugged |
| 10-29 | `4110684` | skip the send cancel scan when nothing is left to cancel | 2 cables both ways 1 MiB 12.03 → 28.07 Gb/s; 2 cables one way 1 MiB 7.79 → 19.01 |
| 10-29 | `4c5512b` | also skip it for never-retransmitted sends | second NHI 1 QP 8.6 → 10.0, 4 QPs 4.7 → 10.0 Gb/s |
| 10-29 | `c3429d7` | walk the umem scatterlist by entry from the last position (copy was quadratic in WR size) | both ways 1 MiB with 1/2/4 QPs 28.7/21.0/13.6 → 45.2/45.0/45.0 Gb/s |
| 10-29 | `9a35117` | wait for queued frames before retrying an RNR-NAKed multi-frame SEND | llama.cpp RPC over RDMA no longer fails with `RNR_RETRY_EXC_ERR` when the server is busy (`send_rnr` repro passes) |
| 11-07 | `22e32aa` | `rx_wq_poll` (branch `rx-highpri-poll`) | see switches |
| 11-14 | `696f78e` | `rx_wq_spin_ns` (branch `rx-wq-spin`) | see switches |
| 11-14 | `51f8a01` | `tx_stage_copy` (branch `tx-stage-copy`) | see switches |
| 11-14 | `946961a`, `b3a85e7`, `b169814` | `tx_irq_throttle_ns`, `extra_lane_domains`, `native_write_striping` | opt-in or broken, see switches |

Every commit message carries its own measurements. The dated throughput log is the root repo's `tbthroughput/NOTES.md` (Korean).

## Build and load on the ZBooks

1. **Patched `thunderbolt.ko`.** Apply [`kernel-workflow/patches/`](kernel-workflow/patches/) to the `drivers/thunderbolt` sources of the
   running Ubuntu OEM kernel and install the result. On `7.0.0-1015-oem` the DPRX patches 0011–0013 apply with GNU patch (offsets, fuzz ≤ 2);
   `git apply` rejects them.
2. **Build tbv against that exact tree**, using its headers and its `Module.symvers`, not the stock `/usr/src/linux-headers`.
   - The stock `thunderbolt.h` lacks the patched struct fields.
   - A "disagrees about version of symbol" error means wrong headers. Do not work around it: a module built against a hand-made
     symvers once oopsed both nodes (2026-10-28).
   - Test a new module on one node first.
3. **Load** with the options above. The root repo's [`host/`](https://github.com/mminggmmingg/zbook-thunderbolt-RDMA/tree/main/host)
   has the bring-up script, systemd units and udev rules: `thunderbolt_net` first, then tbv, then the `thunderbolt0` IP.
4. **Check:**
   - `ibv_devices` lists `usb4_rdma0` and `usb4_rdma5`.
   - Run `rdma_verify` on both cables with 1 and 4 QPs.
   - Run `ib_write_bw -d usb4_rdma0` / `-d usb4_rdma5` against the peer.
   - Watch the kernel log for `native retransmit` or `active timeout`.

Device order from `ibv_devices` can differ between the nodes after a module reload. Pick devices by name, so both ends of a link use the same cable.

## Limitations (on these machines)

- About 11 Gb/s per cable and direction with one ring pair. Two rings per cable need `lanes=2`, which only works on the domain
  without the `thunderbolt0` IP link, and did not help small all-reduces.
- Per-path send queue limit `tx_ring_size × 64` = 65,536 frames (≈253 MiB). Larger postings fail with `Couldn't post send`
  (for example 2 QPs × 128 × 1 MiB). Real workloads stay far below it.
- `native_write_striping=Y` is broken (see switches).
- The ≈9 Gb/s state of a 1-cable stream is not explained.
- Seen once each, causes unknown:
  - An RDMA connection was flushed during a 260k-token prompt (2026-11-12).
  - One cable dropped on both nodes for 7 s and came back by itself (2026-11-12).
- IOMMU translation stays on for the NHIs (Thunderbolt DMA protection). Switching it to passthrough did not explain the remaining
  all-reduce gap and is not recommended (libtbvcoll `reports/10` §23).
- Only Linux ↔ Linux (native transport) was used here. The Apple-compatible transport was not tested on this fork.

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
