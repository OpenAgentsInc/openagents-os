# OpenAgents OS — Execution Roadmap & Issue Order

This document defines the exact dependency-ordered build sequence for `OpenAgentsInc/openagents-os` across two parallelizable tracks (**Profile A: Bare-Metal UEFI** and **Profile B: Multi-Domain Linux/NixOS**) sharing one freestanding Coax core.

---

## Dependency Graph

```mermaid
flowchart TD
    I1["#1 M0: coax --freestanding + OVMF UEFI boot"]
    I2["#2 M1: host.coax compiler + Nix build-host & dual-boot specialisation"]
    I3["#3 M1: Coax power & atomic update daemons"]
    I4["#4 M1: oa-signer (TPM2 Nostr/wallet custody)"]
    I5["#5 M2: Coax GA10x/AD10x bare-metal GPU driver + R610 oracle"]
    I6["#6 M2: Offline .coaxgpu packer + #authority SASS verifier"]
    I7["#7 M3: Bare-metal full Qwen4 + 3-tier VRAM/RAM/NVMe expert streaming"]
    I8["#8 M3: Self-evolving #script VM + split-pane GOP WM + Ring-0 HTTP/SSE"]
    I9["#9 M4: KVM microVM workrooms + Flue durable settlement"]
    I10["#10 M5: Zero-copy oa-compositor (#lease, multi-card, virtio-gpu) + media daemons"]
    I11["#11 M5: Immutable A/B NixOS image (image.repart + TPM2 /home + sysupdate)"]
    I12["#12 M6: coax --bpf + oa-sched-ext + oa-lsm"]
    I13["#13 M7: seL4 microkernel convergence study"]

    I1 --> I5
    I1 --> I8
    I5 --> I7
    I6 --> I7
    I7 --> I8

    I2 --> I3
    I2 --> I4
    I4 --> I9
    I3 --> I11
    I9 --> I10
    I2 --> I10
    I10 --> I11
    I2 --> I12
    I9 --> I12

    I1 --> I13
    I4 --> I13
    I5 --> I13
```

---

## Ordered Milestones & Issues

### Wave 1 — Foundations (Run `#1` and `#2–#4` in Parallel Immediately)

| Order | Issue | Milestone | Cross-Repo Prereq | Track |
|---:|---|---|---|---|
| 1 | **#1** `coax c --freestanding` + QEMU/OVMF `BOOTX64.EFI` first light | M0 | `OpenAgentsInc/coax` | Core / Bare |
| 2 | **#2** `host.coax` compiler (`openagents.os.host.v1`) + frozen Nix `build-host` & dual-boot `specialisation` | M1 | — | Linux |
| 3 | **#3** Compiled Coax power & update daemons (`oa-cpu-limits`, `oa-gpu-limits`, `oa-update`) | M1 | — | Linux |
| 4 | **#4** `oa-signer`: TPM2-sealed Nostr & wallet custody daemon + `signer-policy.coax` | M1 | — | Linux / Security |

### Wave 2 — Bare-Metal GPU & MicroVM Isolation

| Order | Issue | Milestone | Cross-Repo Prereq | Track |
|---:|---|---|---|---|
| 5 | **#5** Freestanding Coax NVIDIA `GA10x`/`AD10x` bare-metal driver + Clang R610 oracle + VFIO smoke test | M2 | #1 | Bare |
| 6 | **#6** Offline `.coaxgpu` kernel packer (`psionic/lib/qwen4`) + `#authority` SASS verifier | M2 | `OpenAgentsInc/psionic` | Bare |
| 7 | **#9** Linux KVM/Firecracker microVM workrooms (`AF_VSOCK` RPC + SSRF egress proxy + `VirtioFS`) + Flue durable settlement | M4 | #4 | Linux / Security |

### Wave 3 — Bare-Metal Self-Evolving OS & Linux Workstation Dual-Boot

| Order | Issue | Milestone | Cross-Repo Prereq | Track |
|---:|---|---|---|---|
| 8 | **#7** Bare-metal full `Qwen4-35B-A3B` (`Q4_K_M`) over `gpu_ops` + 3-tier VRAM/RAM/NVMe expert streaming (`ch096`/`ch191`) + `>4 GiB` BlockIO GGUF | M3 | #5, #6 | Bare |
| 9 | **#8** Self-evolving live OS loop: freestanding `#script` VM + split-pane GOP WM/HUD + Ring-0 HTTP/SSE | M3 | #1, #7 | Bare / Shared |
| 10 | **#10** Revived zero-copy `oa-compositor` (`#lease` Vulkan/DMABUF, per-head multi-card rotation, `virtio-gpu`, `desk-control-v2`) + media daemons | M5 | `OpenAgentsInc/coax` (`#lease`), #2, #9 | Linux / Display |
| 11 | **#11** Immutable A/B NixOS appliance (`image.repart` + TPM2 LUKS `/home` + `systemd-sysupdate` rollback) | M5 | #3, #10 | Linux / Nix |

### Wave 4 — Kernel-Level Coax BPF & Microkernel Horizon

| Order | Issue | Milestone | Cross-Repo Prereq | Track |
|---:|---|---|---|---|
| 12 | **#12** `coax c --bpf` + `oa-sched-ext` frame-deadline scheduler + `oa-lsm` hooks | M6 | `OpenAgentsInc/coax` (`--bpf`), #2, #9 | Linux / Kernel |
| 13 | **#13** Microkernel convergence study: native freestanding `oa-signer` & `virtio-vsock` on `seL4` | M7 | #1, #4, #5 | Research / Security |

---

## Current Epic Status — 13 / 13 Complete

All 13 epic issues (`#1`–`#13`) and all upstream `OpenAgentsInc/coax` compiler extensions (`--freestanding`, `--no-float`, scoped `#lease`, `coax c --bpf`) are implemented, verified end-to-end on real hardware/kernels, and **closed (`13 / 13`)**:

- **19 `#authority` units on `main`:** `4,068` total mutants — `4,026` killed, **`0` survived**, `42` marked equivalent.
- **Bare-Metal UEFI Track (`#1`, `#5`, `#6`, `#7`, `#8`):** Verified live on physical NVIDIA GeForce RTX 4080 (`AD103`, `10de:2704`) with zero Linux, zero CUDA, and zero libc — running full `Qwen4-35B-A3B-UD-Q4_K_M` (`35.18 GB`) at `38.46 tok/s` prefill / `33.62 tok/s` decode with **0-ULP IEEE-754 bit-exact parity** against Linux `psionic/platform/qwen4-cuda.c`, plus live Ring-0 `1280×800` GOP `#script` hot-reload & `e1000` HTTP/SSE server.
- **Linux Multi-Domain Track (`#2`, `#3`, `#4`, `#9`, `#10`, `#11`, `#12`, `#13`):** Verified end-to-end across dual-card physical HDMI (`3640×1920`, `cpu_readbacks == 0`, `tty2 ↔ tty1` VT switch), 3 concurrent KVM microVMs (`485–489 ms`), immutable A/B `image.repart` + TPM2 `/home` + `TriesLeft=3` automatic rollback (`6.56 s` boot, `20/20` hardening), real Linux `6.18.49` BPF verifier (`oa-sched-ext` 0 dropped frames under 28-thread load + `oa-lsm` `-EPERM`), and live QEMU `aarch64` **seL4 Microkit 2.4.0** native Coax `oa-signer`.
