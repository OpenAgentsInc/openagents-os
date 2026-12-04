# OpenAgents OS — Architecture & Implementation Specification

**Date:** 2026-12-04  
**Status:** Design Specification (v1)  
**Repository:** `OpenAgentsInc/openagents-os` (public; consumes `OpenAgentsInc/coax` & `OpenAgentsInc/psionic` via `vendor/` + `coax.toml`)

---

## Executive Thesis

Until recently, two walls blocked building a truly sovereign Coax operating system (documented in `OpenAgentsInc/openagents` `docs/os/2026-11-05-verse-os-isolation.md`):

1. **Coax had no freestanding C emitter profile** (`emit_c.cpp` assumed `libc`), keeping Coax out of Ring 0, UEFI, eBPF, and microkernels.
2. **NVIDIA's GPU stack appeared locked to Linux** (`nvidia.ko` + closed userspace), forcing the display and inference domain to inherit a ~30M-LOC C kernel with ~1,000 automated LPEs.

Both walls are now solvable directly:

- **Wall 1 is small:** Coax 0.53.0's emitted C11 runtime (`vendor/coax/coax/src/emit_c.cpp`) has minimal `libc` dependence (`<stddef.h>`/`<stdint.h>` are ISO freestanding; `strict-math.inc` already provides pure-C `sin`/`cos`/`exp`/`log`; only `coax_trap`, `memcmp`, and `#transaction`'s `malloc` touch `libc`). Adding `--freestanding` to `coax c` is a bounded emitter profile, not a compiler rewrite. Meanwhile Coax **0.53.0** already ships `#authority` mutation gates, transitive `#effects(...)` enforcement, `#script` / `#script_api` bounded sandboxed app modules, `Handle(T)`/`Store(T)`, `#persisted`, `#transaction`, `coax cuda`, and `coax/platform/{screen,wayland,camera,socket,process}-native.c`.
- **Wall 2 is broken:** Bare-metal GPU boot research (e.g., `alesha-pro/llm.asm` `00-engine`) demonstrated that NVIDIA Ampere (`SM86`, RTX 3090) and Ada Lovelace (`SM89`, RTX 4080) cold-boot directly from UEFI with **zero Linux, zero `nvidia.ko`, zero `libcuda.so`, and zero `libc`** via VBIOS `FWSEC-FRTS` → SEC2 `BooterLoad` → NVIDIA's open R610 `gsp_ga10x.bin` → Ampere/Ada GMMU v2 → `0xC56F` GPFIFO → `0xC7C0`/`0xC9C0` Compute + `0xC7B5` DMA Copy → QMD v03_00. Meanwhile `OpenAgentsInc/psionic` (`psionic/lib/qwen4/`) already implements Qwen4-35B-A3B in pure Coax.

**The architectural decision:** Do not write 30,000 lines of raw assembly, and do not throw away real Linux coding toolchains (`git`, `clang`, `nix`, `docker`, Chromium, Android). Build **OpenAgents OS** around **one freestanding Coax OS core** targeting **two first-class boot profiles** (plus a direct convergence path to a microkernel):

1. **Profile A — `openagents-os-bare` (Zero-Linux UEFI Bare-Metal AI Appliance):** Boots straight from UEFI (`BOOTX64.EFI`) into Ring-0 Coax + bare-metal NVIDIA `GA10x`/`AD10x` GPU driver + Psionic Qwen4 + live self-evolving `#script` apps + Ring-0 LAN OpenAI/Nostr server. Sub-3-second boot, zero Linux TCB, runs local inference and live generated apps cooperatively at 60 fps.
2. **Profile B — `openagents-os-linux` (`workstation` & `build-host`):** Immutable A/B NixOS-built appliance image (users never touch Nix), configured by a **Coax host-description compiler**, running a small trusted host (Coax Wayland/Vulkan compositor + `oa-signer` TPM custody + KVM/Firecracker VMM + Coax `sched_ext`/BPF-LSM) with **one ephemeral microVM per untrusted agent or Pylon job**.

Both profiles share the same `#authority` policies, agent harness, durable log semantics, `#script` live-app runtime, protocol codecs, telemetry HUD, and Psionic model orchestration.

---

## 1. Historical Lineage & Non-Negotiable Invariants

OpenAgents OS builds directly on lessons from four prior eras:

- **CoderOS (Aug–Oct 2026):** Daily-driven NixOS RTX 4080 workstation with public modules / private host split, `coder-desk` CLI control plane, single-owner camera daemon, and RAPL 125 W / 88% thermal fix. Proved that shell scripts metastasize (5,400+ lines of bash) and that builds need hard `TasksMax`, `MemoryMax`, and disk floors.
- **Coax Rewrite & Verse OS (Oct–Nov 2026):** Rewrote ~10,800 LOC into pure Coax (Wayland + Xwayland + DMABUF + multi-card rotated KMS compositor, 12 `#authority` policies at 0 surviving mutants, pure-Coax ONNX hand tracking, immutable A/B NixOS `image.repart` + TPM2 LUKS `/home` + `systemd-sysupdate` verified booting in QEMU in 10.5–16s). Exposed the single-user trust domain problem (`docs/os/2026-11-05-verse-os-isolation.md`).
- **Standalone Coax 0.53.0, Psionic & Live Cowork MicroVMs (Dec 2026):** Decoupled `OpenAgentsInc/coax` and `OpenAgentsInc/psionic`; shipped `#effects`, `#script`, `#transaction`, `Handle(T)`, `#persisted`, `coax compat`, pure-Coax Qwen4 CUDA/Metal, and 1.31s arm64 Alpine Linux microVMs with dual `AF_VSOCK` RPC + SSRF egress proxy + `VirtioFS` secret masking.
- **Bare-Metal UEFI GPU Boot (`llm.asm/00-engine`, Dec 2026):** Proved zero-Linux NVIDIA `GA10x`/`AD10x` GSP-RM bring-up, clean 8-function `gpu_ops` & `llm_ops` HALs, and split-pane cooperative chat + live hot-reloaded apps.

See [INVARIANTS.md](../INVARIANTS.md) for the 16 non-negotiable engineering invariants carried forward from this history.

---

## 2. Coax 0.53.0 Prerequisites (Targeted Compiler Additions)

OpenAgents OS does not require a compiler rewrite. Five bounded slices unlock the full architecture:

1. **`coax c --freestanding` (`OpenAgentsInc/coax`):** Emit ISO C11 using only freestanding headers (`<stddef.h>`, `<stdint.h>`, `<stdbool.h>`), routing traps to caller-provided `coax_os_trap`, inline `memcmp`/`memcpy`/`memset`, optional `--no-float`, and refusing `print`/`#transaction` unless wired to host hooks. Compiles via Clang directly to UEFI PE32+ (`BOOTX64.EFI`), Ring-0 ELF, libc-free Wasm32, and seL4 native components.
2. **`coax c --bpf` (`OpenAgentsInc/coax`):** Restricted-C profile enforcing BPF verifier constraints (no recursion, bounded loops, no float, no heap, `<= 512 B` stack, whitelisted BPF helpers) emitting Clang `-target bpf -O2` for `sched_ext` and BPF-LSM.
3. **Scoped `#lease` Host-Buffer Regions (`coax/memory-safety.md` S3a):** Statically prevents views into Vulkan/DMABUF, `virtio-gpu`, V4L2, or coherent GPU DMA rings from escaping their synchronized acquisition block.
4. **Reviewed `#boundary` MMIO/DMA Primitives:** Keep raw `*T` pointers out of safe Coax; isolate volatile MMIO/DMA/EFI/port I/O inside narrow `#boundary` modules carrying `#effects(foreign, unsafe)`.
5. **Offline Audited `.coaxgpu` Kernel Packing (`OpenAgentsInc/psionic` + `bare/tools/`):** Keep all ML kernels in pure Coax (`psionic/lib/qwen4/kernels-cuda.coax`). Compile offline at image-build time (`coax cuda` → `ptxas -cubin -arch=sm_86`/`sm_89`), extract raw SASS `.text` + QMD metadata, audit with a `#authority` Coax SASS scoreboard/hazard verifier, and load directly onto bare metal with zero CUDA runtime.

---

## 3. Unified Architecture

```mermaid
flowchart TD
    subgraph SharedCore["Shared Freestanding OpenAgents OS Core (Safe + #authority, 0-Survivor Mutants)"]
        CorePolicies["#authority Policies: power, updates, grants, isolation, signer, pylon, desk-control"]
        AgentCore["Agent Harness + Flue Durable Log + Tool Parser (JSON & Qwen XML)"]
        LiveApps["Self-Evolving Live App Engine (#script + #script_api + RAM-FS + Hot-Reload)"]
        UIWM["Split-Pane WM / Tiling / 3D World Panel Policy + Telemetry HUD"]
        PsionicCore["Psionic Orchestrator (GGUF v3, Auto-VRAM Context Sizer, Qwen4/Parakeet Graphs)"]
        ProtoNet["Protocols: HTTP/SSE OpenAI API, MCP, Nostr, Bitcoin/Lightning, Coax Wire"]
    end

    subgraph HAL["Narrow Typed Substrate HAL (#boundary, #effects(foreign, unsafe))"]
        GpuHal["gpu_ops (8 fns: probe, init, alloc, dma, submit, wait, fill_launch, telemetry)"]
        DispHal["display_ops (framebuffer / KMS / Vulkan + input events + VT)"]
        NetHal["net_ops (NIC ring or POSIX/vsock socket)"]
        IsoHal["isolation_ops (KVM microVM / AF_VSOCK / virtiofs / TPM signer)"]
    end

    subgraph ProfileA["Profile A: openagents-os-bare (Zero-Linux UEFI Appliance)"]
        UEFI["UEFI BOOTX64.EFI -> ExitBootServices -> GDT/IDT/CR3 + GOP 1280x800"]
        BareGPU["Coax GA10x / AD10x Driver (FWSEC -> R610 GSP -> GMMU v2 -> C7C0/C9C0 + C7B5)"]
        BareNet["Ring-0 Coax TCP/IPv4/DHCP + e1000 / virtio-net"]
        BareVM["In-RAM Wasm32 / Bytecode Runner for #script Apps"]
    end

    subgraph ProfileB["Profile B: openagents-os-linux (workstation + build-host)"]
        NixImg["Coax host.coax -> JSON -> Frozen Nix A/B Image (repart + TPM2 /home + sysupdate)"]
        LinuxHost["Trusted Host: Coax Wayland/Vulkan Compositor + oa-signer + Coax sched_ext & BPF-LSM"]
        MicroVMs["Ephemeral KVM/Firecracker MicroVMs (Agents, Pylon Jobs, Untrusted Apps)"]
        LinuxGPU["Psionic CUDA/Vulkan + Zero-Copy virtio-gpu / DMABUF (#lease)"]
    end

    SharedCore --> HAL
    HAL --> ProfileA
    HAL --> ProfileB
```

### 3.1 Profile A: `openagents-os-bare` (Zero-Linux UEFI Appliance)

- **UEFI Boot (`bare/boot/`):** `BOOTX64.EFI` built with `clang -target x86_64-unknown-windows -ffreestanding` + `lld-link /subsystem:efi_application`. Captures GOP framebuffer, ACPI/MCFG ECAM PCIe tree, loads GSP firmware, `.coaxgpu` kernel packs, and `>4 GiB` GGUF models over `EFI_BLOCK_IO_PROTOCOL` (raw GPT partition), exits boot services, sets up private GDT/TSS/IDT/4-level identity page tables (2 MiB huge pages, PAT UC for PCI BARs, WC for GOP, WB for RAM), and calls `coax_bare_main()`.
- **Bare-Metal NVIDIA `GA10x`/`AD10x` Driver (`bare/drivers/nvidia_gsp/`):** Safe `#authority` Coax implementations of `vbios_fwsec.coax`, `radix3.coax`, `r610_rpc.coax` (63-slot SPSC queues + XOR checksums + fragmentation, verified byte-for-byte against Clang R610 headers), `gmmu_v2.coax`, and `ga10x_ad10x.coax` runtime-selecting Ampere (`0xC7C0` / `0x86`) vs Ada (`0xC9C0` / `0x89`) while sharing `0xC56F` GPFIFO, `0xC7B5` DMA Copy, QMD v03_00, and `gsp_ga10x.bin`.
- **Cooperative Inference + Live Apps + Ring-0 Net:** Between every Qwen4 decode step, services PS/2 + USB/COM1 input, ticks the active right-pane `#script` app at 60 Hz, updates GPU telemetry HUD, and polls the Ring-0 `e1000`/`virtio-net` OpenAI HTTP/1.1 SSE + Web UI server on `:8080`.

### 3.2 Profile B: `openagents-os-linux` (`workstation` & `build-host`)

- **Coax Host-Description Compiler → Frozen Nix A/B Image:** Typed `host.coax` (checked by `#authority` policies) emits `openagents.os.host.v1` JSON read by a small frozen NixOS flake (`linux/nix/`). Public appliance builds ship `nix.enable = false`, `tmpfs` `/`, read-only `/nix/store`, first-boot `systemd-repart` slot B + TPM2-encrypted LUKS `/home`, and `systemd-sysupdate` boot-counted rollback (`TriesLeft=3`).
- **Multi-Domain Isolation:**
  - **Domain 0 (Trusted Host):** Minimal read-only Linux + `oa-compositor` + GPU driver + KVM VMM + `oa-signer` + Coax `sched_ext` & BPF-LSM.
  - **`oa-signer`:** Dedicated-UID daemon holding TPM2-sealed Nostr keys, wallet vault, and scoped tokens behind `#authority` signing/spending policies and human HUD approval.
  - **Ephemeral MicroVMs (`KVM`/`Firecracker`):** One microVM per coding agent, Pylon job, or untrusted GUI app (<1.5s boot): secret-masked `VirtioFS` workspace mount (never `$HOME` or keys), dual `AF_VSOCK` channels (port `10420` tool/MCP RPC + port `10421` SSRF/RFC1918-hardened egress proxy), and `virtio-gpu` cross-domain window import.
- **Coax Compositor & Daemons:** Revives the Coax Wayland + Xwayland + dwindle 9-desk WM + multi-card rotated screen compositor + `desk-control-v2` leased input, upgraded with `#lease` zero-copy Vulkan/DMABUF composition, per-head framebuffers, runtime hotplug, and `logind` seat takeover. Flat CoderOS tiling (`Super + Escape`) is the default; optional 3D world mode stays composable.

---

## 4. Self-Evolving Live Apps via Coax `#script`

Apps authored live by the model during a session use Coax's `#script` + `#script_api` profile (already shipped in Coax 0.53.0):

- Statically enforces **zero recursion** (`E0983`), effects within `reads, writes, traps` (`E0981`), host calls strictly through `<os.coax>` `#script_api` (`E0982`), and one fixed-size `#persisted` state struct (`E0985`).
- `coax compat` checks whether an updated app's `#persisted` state layout is compatible with the running instance so hot-reloads preserve live state seamlessly while you interact with the app; compile errors leave the running app untouched and return exact `Line N: E0xxx` diagnostics for single-turn self-repair.
- Runtime traps or instruction-gas exhaustion fault only that app slot.

---

## 5. Narrow Substrate HAL Contracts

| HAL | Operations | Profile A (`bare`) | Profile B (`linux`) |
|---|---|---|---|
| `gpu_ops` | `probe`, `init`, `alloc`, `dma_copy`, `submit_compute`, `wait_u64`, `fill_launch`, `query_telemetry` | Coax `GA10x`/`AD10x` GSP-RM + GMMU v2 | Psionic CUDA / Vulkan / Metal |
| `llm_ops` | `reset`, `encode`, `decode_piece`, `prefill`, `greedy_head`, `decode_step`, `commit_last`, `get_info` | Psionic Qwen4 over bare `gpu_ops` | Psionic Qwen4 / Parakeet |
| `display_ops` | `open_heads`, `head_info`, `present_rect`, `import_dmabuf`, `poll_input`, `vt_poll`, `vt_switch` | UEFI GOP + PS/2 + USB HID + COM1 | `screen-native.c` + Vulkan + `logind` + `libinput` |
| `net_ops` | `poll`, `tcp_listen`, `tcp_accept`, `tcp_recv`, `tcp_send`, `tcp_close`, `now_ms` | Coax TCP/IPv4/DHCP + `e1000`/`virtio-net` | `socket-native.c` + `socket-server-native.c` |
| `signer_ops` | `pubkey`, `sign_nostr`, `wallet_balance`, `wallet_pay`, `mint_scoped_token` | In-OS TPM2 `#authority` vault | `oa-signer` daemon over `AF_UNIX`/`AF_VSOCK` |
| `vm_ops` | `spawn_workroom`, `vsock_rpc`, `teardown`, `capacity_budget` | Typed `UnsupportedOnBareMetal` | KVM/Firecracker or `Virtualization.framework` |

---

## 6. Staged Implementation Roadmap & Verification Gates

| Milestone | Track | Deliverable | Hard Verification Gate |
|---|---|---|---|
| **M0** | Compiler (`coax`) | `coax c --freestanding` in `emit_c.cpp` + `profiles.coax` | Compiles with `clang -ffreestanding -nostdlib` (0 libc symbols) to x86-64 ELF and `BOOTX64.EFI`; boots in QEMU/OVMF with COM1 output + GOP draw |
| **M1** | Profile B | `host.coax` → JSON → frozen Nix `build-host`; `oa-cpu-limits`, `oa-gpu-limits`, `oa-update`, `oa-signer` | QEMU NixOS boot; unprivileged user cannot read keys; `oa-signer` enforces caps; 0 surviving mutants across all `#authority` policies |
| **M2** | Profile A | Bare-metal Coax `GA10x`/`AD10x` driver + Clang R610 oracle + `.coaxgpu` packer & SASS verifier | 100% byte-exact Clang R610 oracle match; live UEFI boot on RTX 3090 or RTX 4080 (`0xC9C0`/`0x89`) passes 256-thread smoke kernel + DMA readback |
| **M3** | Profile A | Bare-metal Psionic Qwen4 + freestanding `#script` live app runner + split-pane GOP WM + Ring-0 HTTP/SSE | Boots from UEFI ISO (`>4 GiB` BlockIO GGUF) to live Qwen4 chat + HUD; `app_write` hot-reloads 60 fps `#script` app without freezing generation; LAN SSE works |
| **M4** | Profile B | Linux KVM microVMs (`AF_VSOCK` RPC + SSRF egress proxy + `VirtioFS` secret masking) + Flue durable settlement | 3 concurrent agent VMs run cleanly; guest cannot read `$HOME`, keys, or RFC1918; hard kill mid-tool settles as `unknown-outcome` |
| **M5** | Profile B | `#lease` in Coax; revived `oa-compositor` + zero-copy Vulkan/DMABUF + `virtio-gpu` guest panels + A/B `image.repart` | Boots immutable A/B image on dual rotated monitors; guest VM window renders at native rate; failed-boot rollback preserves encrypted `/home` |
| **M6** | Compiler + B | `coax c --bpf` + `oa-sched-ext.coax` + `oa-lsm.coax` | Linux BPF verifier accepts both; 16.6 ms frame pacing holds under 28-thread build load; BPF-LSM blocks denied agent open |
| **M7** | Horizon | Microkernel (`seL4`) convergence study | Prototype booting `oa-signer` + one Coax virtio device natively on seL4 |

---

## 7. Non-Goals

- **Do not replace `nixpkgs` or build a custom package manager.**
- **Do not hand-write 30,000 lines of raw x86-64 assembly or raw SASS.**
- **Do not write Linux kernel modules (`.ko`) in Coax** (use `coax c --bpf` on Linux, bare-metal UEFI / seL4 where Linux is absent).
- **Do not emulate POSIX in Wasm for coding agents** (`#script`/Wasm is for live OS applets; KVM microVMs are for coding repos and Pylon jobs).
- **Do not add raw `*T` pointers to safe Coax.**
