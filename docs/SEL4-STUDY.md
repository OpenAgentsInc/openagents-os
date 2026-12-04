# M7 Architecture Decision Record: Native Freestanding Coax `oa-signer` & `oa-virtio` on seL4

**Date:** 2026-12-04  
**Milestone:** M7 (Horizon — Microkernel Convergence Study)  
**Status:** Prototype Verified End-to-End in QEMU on Real seL4 Microkit 2.4.0 (`qemu_virt_aarch64`)  
**Decision:** **Phased GO** for seL4-isolated `oa-signer` + bounded VirtIO control plane on IOMMU/SMMU-capable hardware; **NO-GO** for wholesale replacement of Linux Domain 0 prior to M5/M6 delivery.

---

## 1. Executive Summary

OpenAgents OS Profile B (`openagents-os-linux`) isolates untrusted coding agents and Pylon jobs inside KVM microVMs, while placing `oa-signer` (key/wallet custody and `#authority` policy enforcement) on Linux Domain 0 under a dedicated UID (`docs/ISOLATION-AND-SIGNER.md`). That design stops prompt-injected agents inside microVMs from reading host keys, **but leaves the ~30M-LOC Linux kernel + NixOS userspace inside `oa-signer`'s Trusted Computing Base (TCB)**: any Domain 0 kernel LPE compromises the signer's memory.

To test whether OpenAgents OS's freestanding Coax stack can eliminate Linux from `oa-signer`'s TCB without rewriting policies, cryptography, or device models, we built and booted a real **seL4 Microkit 2.4.0** prototype (`research/sel4/`) running **three hardware-isolated seL4 Protection Domains (PDs)** in QEMU `aarch64` (`cortex-a53`, EL2 hypervisor mode):

1. **`oa_signer` PD (priority 100, passive):** Native freestanding Coax (`research/sel4/oa_signer_core.coax`) directly importing our audited `#authority` policy (`core/policy/signer-policy.coax`, 112 mutants / 0 survived), `core/hal/signer_ops.coax`, and pure Coax constant-time cryptography (`@coax/crypto/{sha256,schnorr_sign,schnorr,hmac}.coax`). Compiled with `coax c --freestanding --no-float` -> `aarch64-none-elf` with **0 libc symbols**, **0 dynamic heap**, and **0 Linux**.
2. **`oa_virtio` PD (priority 95, passive):** Native freestanding Coax (`research/sel4/oa_virtio_pd.coax`) directly wrapping our Wave 2 pure-Coax bounded VirtIO 1.2 split-virtqueue device model (`linux/vmm/oa-virtio-console.coax`, 24 procedures strictly within `#effects(reads, writes, traps)`, 0 foreign/unsafe/io effects). Mediates guest frames to `oa_signer` over a separate IPC page without ever sharing signer key memory.
3. **`guest_client` PD (priority 90, active):** Isolated untrusted client domain with **zero capabilities** and **zero page-table mappings** to `oa_signer` or `virtio_signer_ipc`. Drives real 2-descriptor scatter-gather VirtIO TX/RX RPCs, negative security & malicious-ring probes, and ARMv8 `CNTPCT_EL0` latency benchmarks.

**Bottom line:** Real seL4 booted cleanly in QEMU (`Booting all finished, dropped to user space`), completed live constant-time BIP-340 Schnorr signing RPCs across `guest_client -> oa_virtio -> oa_signer` verified independently on the host, rejected every negative policy / spoofing / revocation / malicious-VirtIO attack fail-closed, reduced the signer TCB by **>1,000x**, and added only **~4.0% relative latency overhead** (`55.6 µs` QEMU TCG IPC+VirtIO+policy vs `1,386 µs` full constant-time BIP-340 signing).

---

## 2. Prototype Architecture & Static Capability Isolation

```mermaid
flowchart LR
    subgraph Guest["guest_client PD (prio 90, untrusted)"]
        GC["guest_client_pd.c<br/>28.0 KiB ELF"]
    end

    subgraph MR1["Shared MR: guest_virtio_ring (64 KiB)"]
        RING["VirtIO 1.2 Split-Virtqueue<br/>TX/RX Descriptors + 8 KiB Guest RAM"]
    end

    subgraph Virtio["oa_virtio PD (prio 95, passive)"]
        VP["virtio_pd.c + oa_virtio_pd.coax<br/>+ oa-virtio-console.coax<br/>18.6 KiB ELF · #effects(reads,writes,traps)"]
    end

    subgraph MR2["Shared MR: virtio_signer_ipc (16 KiB)"]
        IPC["Validated RPC Frame Buffer<br/>(NEVER mapped in guest_client)"]
    end

    subgraph Signer["oa_signer PD (prio 100, passive)"]
        SP["signer_pd.c + oa_signer_core.coax<br/>+ signer-policy.coax (#authority)<br/>+ BIP-340 / SHA-256 / HMAC<br/>301.2 KiB ELF · 0 libc"]
        KEY["Private .bss Vault (192 B @ 0x24a010)<br/>secp256k1 sk + HMAC token key<br/>(UNMAPPED outside oa_signer)"]
    end

    GC <-->|"rw @ 0x4000000"| RING
    RING <-->|"rw @ 0x4000000"| VP
    GC -->|"seL4 PPC ch 0 (ep_oa_virtio)"| VP
    VP <-->|"rw @ 0x4100000"| IPC
    IPC <-->|"rw @ 0x4000000"| SP
    VP -->|"seL4 PPC ch 1 (ep_oa_signer)"| SP
    SP --- KEY
```

### Static CapDL Isolation Proof (`report.txt`)

Microkit compiles `research/sel4/openagents_sel4.system` into a static **CapDL** capability distribution (`328` root objects, `47.84 KiB` spec) installed before any protection domain executes. Verified directly by `tests/test_m7_sel4.sh` against the generated `report.txt`:

| Protection Domain | Priority / Mode | Mapped Shared MRs | Outbound PPC Caps (`CNode`) | Access to `oa_signer` Keys? |
|---|---|---|---|---|
| `guest_client` | 90 (active) | `guest_virtio_ring` ONLY | Slot 74 -> `ep_oa_virtio` ONLY | **NONE** (0 caps to `oa_signer`, 0 mappings to `virtio_signer_ipc` or `oa_signer` `.bss`) |
| `oa_virtio` | 95 (passive) | `guest_virtio_ring`, `virtio_signer_ipc` | `ep_oa_signer` (ch 1) | **NONE** (`oa_signer` private `.bss` is unmapped in `oa_virtio`) |
| `oa_signer` | 100 (passive) | `virtio_signer_ipc` ONLY | None (replies only via reply cap) | **EXCLUSIVE** (`g_vault[192]` at `0x24a010` private VSpace) |

Attempting `microkit_ppcall(1, ...)` from `guest_client` to bypass `oa_virtio` fails immediately (`microkit_pps=0x1`, invalid channel `1`), and even bypassing `microkit.h` to invoke raw `seL4_Call` on an unpopulated CSlot traps as a hardware-enforced seL4 CapFault.

---

## 3. Measured TCB Reduction & Binary Footprint

Every figure below was measured directly from our prototype build (`research/sel4/build.sh` with `clang -target aarch64-none-elf -mstrict-align -ffreestanding -nostdlib -fno-builtin -O2`, `ld.lld`, `llvm-size`, `llvm-nm -u`, and Microkit SDK 2.4.0 `qemu_virt_aarch64/debug`):

### 3.1 ELF & Memory Footprint (Zero libc, Zero Unresolved Symbols)

| Artifact | `.text` (+`.rodata`) | `.data` | `.bss` | Loaded Total (`dec`) | Disk ELF Size | Undefined libc Symbols (`llvm-nm -u`) |
|---|---:|---:|---:|---:|---:|---|
| `oa_signer_core.o` (freestanding Coax) | 250,280 B code + 37,277 B rodata | 0 B | 0 B | 287,588 B | — | `0` libc (only `coax_os_trap` + LLVM `memcpy`/`memset`) |
| `oa_virtio_pd.o` (freestanding Coax) | 8,080 B code + 263 B rodata | 0 B | 0 B | 8,374 B | — | `0` libc (only `coax_os_trap` + LLVM `memcpy`) |
| **`oa_signer.elf`** (linked PD) | **300,898 B** | **8 B** | **328 B** | **301,234 B (294.2 KiB)** | 415 KiB | **0 unresolved symbols** |
| **`oa_virtio.elf`** (linked PD) | **16,379 B** | **8 B** | **2,248 B** | **18,635 B (18.2 KiB)** | 132 KiB | **0 unresolved symbols** |
| `guest_client.elf` (test harness PD) | 27,880 B | 8 B | 152 B | 28,040 B (27.4 KiB) | 139 KiB | **0 unresolved symbols** |
| `sel4.elf` (seL4 2.4.0 debug kernel) | — | — | — | — | 1,293 KiB | N/A (kernel) |
| `monitor.elf` + `initialiser.elf` | — | — | — | 756 KiB initial task | 309 KiB | N/A (Microkit) |
| **Complete bootable `loader.img`** | — | — | — | — | **3.00 MiB** | **0 Linux, 0 glibc, 0 POSIX** |

Note: ~31.1 KiB of `oa_signer_core.o`'s `.rodata` and the majority of its `.text` are the constant-time secp256k1 comb tables and constant-time elliptic-curve arithmetic (`secp_ct_group.coax`, `secp_fe_ct.coax`, `secp_glv.coax`, `schnorr_sign.coax`, `schnorr_self_verify.coax`) — replacing OpenSSL/libsecp256k1 completely in pure freestanding Coax.

### 3.2 Source LOC TCB Comparison

| Layer | Profile B (Linux Domain 0 `oa-signer`) | M7 seL4 Microkit Prototype |
|---|---:|---:|
| Privileged Kernel | ~30,000,000+ LOC (Linux 6.18 + modules) | ~10,000 LOC (formally verified seL4 microkernel) |
| Supervisor / Runtime | Multi-million LOC (`systemd`, `glibc`, `tpm2-tss`, `dbus`) | ~1,500 LOC (Microkit monitor + CapDL initialiser + `libmicrokit.a`) |
| Signer Policy + HAL + RPC Core | 1,629 LOC Coax + `tpm2_boundary.c` + `glibc` | 1,067 LOC Coax (`signer-policy.coax` 325 + `signer_ops.coax` 172 + `oa_signer_core.coax` 570) + 378 LOC C shims (`signer_pd.c` 114 + `freestanding_rt.h` 118 + `oa_rpc_abi.h` 146) |
| Signer Pure-Coax Cryptography | Shared (`@coax/crypto/*`) | 7,710 LOC non-test Coax across 43 crypto modules (SHA-256, constant-time secp256k1, BIP-340 sign/verify, HMAC-SHA256) |
| VirtIO Mediator | Shared inside host VMM / Linux kernel | **786 LOC Coax** (`oa-virtio-console.coax` 534 + `oa_virtio_pd.coax` 252; 0 foreign/unsafe/io effects) + 97 LOC `virtio_pd.c` |
| **Total Signer + VirtIO TCB** | **>30,000,000 LOC** (shared with entire OS) | **~21,500 LOC total** (~10k seL4 + ~1.5k Microkit + ~9.6k Coax + ~475 C glue) — **>1,000x reduction** |

---

## 4. Live QEMU Boot Verification & Measured Latency

All results were captured from a live boot of `loader.img` in `qemu-system-aarch64` (QEMU 10.2.4, `-machine virt,virtualization=on -cpu cortex-a53 -m size=2G -nographic`) executed via `tests/test_m7_sel4.sh`:

### 4.1 Real Serial Boot & Test Transcript (Recorded Verbatim)

```text
Booting all finished, dropped to user space
INFO  [sel4_capdl_initializer::initialize] Starting CapDL initializer
INFO  [sel4_capdl_initializer::initialize] Starting threads
MON|INFO: Microkit Monitor started!
OA_SIGNER|INIT ready pubkey=c1409e8b29982370d66a6381352049b773240159c005638a7c7e5a066b182afb epoch=1 key_vaddr=0x000000000024a010 ipc_vaddr=0x0000000004000000
MON|INFO: PD 'oa_signer' is now passive!
OA_VIRTIO|INIT ready queue_size=8 guest_ring=0x0000000004000000 signer_ipc=0x0000000004100000
MON|INFO: PD 'oa_virtio' is now passive!
GUEST_CLIENT|INIT start guest_ring=0x0000000004000000
guest_client microkit_ppcall: invalid channel given '1'
SEL4_ISOLATION_CHANNEL_DENIED_OK ch=1 microkit_pps=0x0000000000000001
SEL4_PUBKEY_RPC_OK pubkey=c1409e8b29982370d66a6381352049b773240159c005638a7c7e5a066b182afb epoch=1
SEL4_SIGNED_RPC_OK pubkey=c1409e8b29982370d66a6381352049b773240159c005638a7c7e5a066b182afb id=835db83270f18c1970fdf93778655b4e04d32ba8d469dfa7473b3b57fa4bae3e sig=949daaa54dac7c09123df8283cb1bfe82207b07b7ab0932f43cde42c7a72b4f23b1b1825da1e54f59674b8792cacb8948c7845dbb3702819a6e37bf5fa5cda0e
SEL4_TOKEN_MINT_OK granted_ttl_s=600 mac=430ce71380f01ba82dd7271809145714db2bb2496c0a80fd49c0f61b1b5720fe
SEL4_SPEND_ALLOW_OK spent_cents=400 remaining_cents=1600
SEL4_NEG_UNTRUSTED_DENY_OK reason=3
SEL4_NEG_FORBIDDEN_KIND_DENY_OK kinds=0,23194
SEL4_NEG_HOST_SPOOF_DENY_OK reason=host_uid_required
SEL4_NEG_SPEND_APPROVAL_OK amount_cents=600 verdict=require_human_approval
SEL4_NEG_SPEND_OVERCAP_DENY_OK amount_cents=1700 spent_still=400
SEL4_NEG_VIRTIO_MALICIOUS_OK cycle_err=4 oob_err=5 indirect_err=9
SEL4_EPOCH_REVOKE_AND_STALE_DENY_OK new_epoch=2
SEL4_BENCH_IPC_VIRTIO iters=200 cntfrq_hz=62500000 total_ticks=695472 avg_ticks=3477 avg_ns=55637
SEL4_BENCH_SIGN_BIP340 iters=5 total_ticks=433411 avg_ticks=86682 avg_us=1386
SEL4_PROTOTYPE_PASS
```

Additionally, `tests/test_m7_sel4.sh` extracted `(pubkey, id, sig)` from the live QEMU serial output and verified the BIP-340 Schnorr signature equation ($R = s \cdot G - e \cdot P$, even $y$, $R_x = r$) independently on the host (`PASS`).

### 4.2 End-to-End Security Checks Verified Live

- **Allow paths:** `pubkey`, `sign_nostr` (`agent_vm`, kind `1`, epoch `1`, 2-descriptor scatter-gather TX & RX -> independently verified BIP-340 signature), `mint_token` (`agent_vm` TTL clamped `1800s -> 600s` + HMAC-SHA256 MAC), `spend` (`\$4.00` within `\$5.00` per-tx & `\$20.00` daily caps).
- **Fail-closed deny paths:**
  - Ungranted seL4 channel `ch=1` refused (`microkit_pps=0x1`).
  - `untrusted_app` signing refused with zeroed 64-byte signature.
  - `agent_vm` metadata (`kind=0`) and wallet custody (`kind=23194`) refused with zeroed signature.
  - Non-host UID (`2000`) spoofing `host_session` or attempting `revoke_epoch` refused (`host_uid_required`).
  - Spend `\$6.00 > \$5.00` per-tx cap escalated to `require_human_approval` (spent ledger unchanged at `\$4.00`).
  - Spend `\$17.00` (`\$4.00 + \$17.00 > \$20.00` daily cap) denied (spent ledger unchanged at `\$4.00`).
  - Malicious guest VirtIO rings — self-loop descriptor cycle (`err=4`), out-of-bounds guest physical address (`err=5`), indirect descriptor (`err=9`) — dropped cleanly inside `oa_virtio` without ever contacting `oa_signer`.
  - Host admin (`peer_uid=1000`) revoked epoch `1 -> 2`; subsequent `grant_epoch=1` request immediately failed closed (`stale_epoch`), while `grant_epoch=2` succeeded.

### 4.3 Measured Latency & Bare-Metal Scaling Analysis

Timing uses the ARMv8 physical counter `CNTPCT_EL0` (`CONFIG_EXPORT_PCNT_USER=1`, `CNTFRQ_EL0 = 62.5 MHz`, `16 ns/tick`):

| Operation (End-to-End Across 3 PDs) | Iterations | Mean Ticks (`62.5 MHz`) | Measured Latency (QEMU TCG `cortex-a53`) | Projected Bare-Metal ARMv8 / x86_64 |
|---|---:|---:|---:|---:|
| **2-hop seL4 PPC + VirtIO 1.2 scatter-gather TX/RX + `#authority` policy** (`OA_OP_PING`) | 200 | 3,477 ticks | **55.64 µs** (`55,637 ns`) | ~2–5 µs (~15–25x faster than TCG emulation; seL4 fastpath PPC is ~300–600 cycles/hop on silicon) |
| **Full constant-time BIP-340 Schnorr signing + self-verify + VirtIO + 2-hop seL4 PPC** (`OA_OP_SIGN_NOSTR`) | 5 | 86,682 ticks | **1,386 µs** (`1.39 ms`) | ~120–350 µs (dominated by constant-time secp256k1 point arithmetic) |

**Key takeaway:** Under identical execution conditions, the entire 2-hop seL4 capability IPC + bounded VirtIO 1.2 split-virtqueue + `#authority` policy round-trip accounts for **4.0%** (`55.6 µs / 1,386 µs`) of a single BIP-340 signing RPC. Even under slow software TCG emulation, end-to-end signing completes in **1.39 ms** (~720 signatures/sec), orders of magnitude faster than interactive agent/wallet RPC rates.

---

## 5. GPU Domain Split Architecture Analysis

Moving `oa-signer` onto seL4 does **not** solve display or inference by itself — a modern workstation still drives high-bandwidth NVIDIA GPUs (`SM86`/`SM89`), Wayland/Vulkan compositors, NVMe, USB HID, and audio. Two architectural splits are viable, separated by maturity and risk:

```mermaid
flowchart TD
    subgraph Phase1["Phase 1: Hybrid seL4 Hypervisor + Linux GPU Guest (VT-d / SMMU)"]
        SEL4_1["seL4 Microkernel + IOMMU (Intel VT-d / ARM SMMUv3)"]
        SIGNER_1["Native Coax oa_signer PD<br/>(Exclusive TPM2 MMIO + Keys)"]
        VIRTIO_1["Native Coax oa_virtio / Policy Bridge PD"]
        LINUX_GPU["Unprivileged Linux Display & GPU VM<br/>(PCIe Passthrough NVIDIA + Wayland + CUDA/Psionic)<br/>DMA-constrained by IOMMU — CANNOT touch oa_signer RAM"]
        AGENT_1["Ephemeral Agent VMs (VirtioFS + Egress Proxy)"]

        SEL4_1 --- SIGNER_1
        SEL4_1 --- VIRTIO_1
        SEL4_1 --- LINUX_GPU
        SEL4_1 --- AGENT_1
        LINUX_GPU -->|"VirtIO / vchan"| VIRTIO_1
        AGENT_1 -->|"VirtIO / vchan"| VIRTIO_1
        VIRTIO_1 -->|"seL4 PPC"| SIGNER_1
    end

    subgraph Phase2["Phase 2 (Horizon): Native Coax Bare-Metal GPU PD on seL4"]
        SEL4_2["seL4 Microkernel + IOMMU"]
        SIGNER_2["Native Coax oa_signer PD"]
        GPU_2["Native Coax oa_gpu PD<br/>(Profile A GA10x/AD10x GSP-RM + GMMU v2 + Psionic)"]
        COMP_2["Native Coax oa_compositor PD"]
        DEV_VM["Linux Coding VM (git/clang/nix only; zero keys, zero raw GPU)"]

        SEL4_2 --- SIGNER_2
        SEL4_2 --- GPU_2
        SEL4_2 --- COMP_2
        SEL4_2 --- DEV_VM
    end
```

### Critical Engineering Realities

1. **IOMMU / SMMU DMA isolation is non-negotiable.** CPU MMU VSpace separation alone cannot stop a compromised GPU or NIC driver from issuing physical PCIe DMA writes into `oa_signer`'s RAM. Every DMA-capable PCIe bus master (GPU, NVMe, NIC, USB xHCI) assigned to a Linux VM MUST sit behind hardware-enforced Intel VT-d / AMD-Vi / ARM SMMUv3 IOMMU mappings managed by seL4 so that `oa_signer`'s physical frames are never present in any device's I/O page tables.
2. **Why Linux keeps GPU display/inference in Phase 1:** Desktop NVIDIA drivers, Wayland/Vulkan multi-head display management, Resizable BAR (>4 GiB 64-bit PCIe apertures), HDMI/DP audio, and consumer ACPI DMAR quirks make native seL4 GPU drivers infeasible today. Running Linux as a VT-d-isolated guest VM (or running `oa-signer` on a dedicated ARM64 security co-processor) immediately removes ~30M LOC of Linux from `oa-signer`'s TCB without sacrificing desktop usability.
3. **Why OpenAgents OS has a unique Phase 2 path:** Unlike typical seL4 projects that are permanently stuck with Linux for GPUs, OpenAgents OS Profile A (`bare/drivers/nvidia_gsp/`, M2/M3) is already building a freestanding Coax NVIDIA `GA10x`/`AD10x` GSP-RM + GMMU v2 + Psionic Qwen4 stack with zero Linux. Once that bare-metal driver stabilizes on physical RTX hardware, wrapping its 8-function `gpu_ops` HAL inside a dedicated seL4 PD becomes an incremental engineering step rather than a greenfield rewrite.

---

## 6. Missing Coax Language & Compiler Primitives Observed

Building and booting real freestanding Coax PDs on seL4 surfaced seven concrete compiler/language gaps:

1. **`coax c --freestanding` native-check runtime bug (observed live):** Invoking `coax c FILE.coax --freestanding` directly on an uncached `#authority` graph emits `coax_fs_memset(...)` inside the host-compiled native-check harness (`checks*.c`) without declaring it, forcing fallback to the tree-walk evaluator (which exceeds step limits on `secp_mult_base.coax`). *Workaround in `build.sh`:* run `coax check` before `coax c --freestanding` so verified `#authority` checks hit Coax's cache. *Fix:* native-check compilation must always use the host C runtime (`memset`), independent of `--freestanding`.
2. **Alignment & linker-section attributes (`#align(N)`, `#section("...")`):** Microkit `<map ... setvar_vaddr="sym" />` patches globals in `.bss`/`.data`, and VirtIO/DMA rings require 4 KiB page alignment or 64 B cache-line alignment. Coax lacks `#align` and `#section`, requiring those globals to live in C shims (`signer_pd.c`, `virtio_pd.c`).
3. **Explicit untrusted shared-memory & volatile MMIO primitives (`copy_from_untrusted`, `mmio_read32`/`write32`, `fence_acq_rel`):** Safe Coax slices (`[] u8`) assume non-concurrent memory. Reading a guest-writable VirtIO ring without volatile/copy-once semantics risks TOCTOU double-fetch bugs if a concurrent guest vCPU mutates a descriptor between validation and copy. Adding a narrow `#boundary` intrinsic module for volatile MMIO, `dmb ish`/`mfence`, and single-read copy-from-shared would eliminate most of `virtio_pd.c` and `signer_pd.c`.
4. **System-register / fastpath syscall `#boundary` intrinsics:** Reading ARMv8 `CNTPCT_EL0`/`CNTFRQ_EL0` or x86 `RDTSC` (and invoking `svc #0` / `syscall` for seL4 IPC) currently requires tiny inline-asm wrappers in C (`freestanding_rt.h`, `libmicrokit.a`).
5. **Static stack-frame budgeting (`#max_stack N`):** seL4 Microkit defaults to a **4 KiB** PD stack (`0xffffffd000..0xffffffe000`). Crypto (`SignWork`) and VirtIO (`VirtioConsole`) locals easily overflow 4 KiB unless `stack_size="0x40_000"` is set in the SDF. Extending `coax c --freestanding` with an optional `#max_stack N` check (matching `coax c --bpf`'s 512 B verifier budget) would catch microkernel stack overflows at compile time.
6. **Optional emitted freestanding `memcpy`/`memset`/`memmove`/`memcmp` (`--emit-memops`):** Although `coax c --freestanding` emits zero `libc` calls in C source, Clang `-target aarch64-none-elf -ffreestanding -fno-builtin -O2` lowers large C struct copies (`SignWork`, `SplitVirtqueue`) to `bl memcpy`/`bl memset` libcalls, requiring our 30-line `freestanding_rt.h`. Emitting optional weak/static freestanding `mem*` definitions directly would make freestanding `.o` outputs completely self-contained.
7. **Linear capability handle types & `#lease` shared buffers:** Typing Microkit channel IDs and mapped shared-memory regions as affine capability handles (combining `Handle(T)` with planned M5 `#lease` scoped buffer views) would turn wrong-channel calls and cross-domain buffer leaks into compile-time errors.

---

## 7. Go / No-Go Recommendation & Adoption Gates

### Decision: **PHASED GO** (Custody & Control Plane) / **NO-GO** (Wholesale Linux Replacement Before M5/M6)

| Track | Verdict | Rationale & Hard Exit Criteria |
|---|---|---|
| **M1–M6 Workstation & Bare Appliance** | **NO-GO on seL4 switchover now** | Keep shipping Profile B (`openagents-os-linux` immutable A/B NixOS + KVM microVMs + `oa-compositor` + `oa-sched-ext`/`oa-lsm`) and Profile A (`openagents-os-bare` UEFI GPU appliance). Do not stall desktop/GPU delivery waiting for x86_64 seL4 VT-d/VMM maturity. |
| **Phase 1 (Post-M6): seL4-Isolated `oa-signer` + VirtIO Control Plane** | **GO (Conditional on 4 Gates)** | Prototype proves our actual `#authority` `signer-policy.coax`, constant-time Coax BIP-340 crypto, and bounded `oa-virtio-console.coax` already compile cleanly (`0 libc`) and run natively on real seL4 with >1,000x TCB reduction and ~4% IPC overhead. **Required exit gates:** (1) physical hardware IOMMU/SMMU DMA-fault isolation test proving PCIe/GPU DMA cannot read `oa_signer` RAM; (2) freestanding Coax TPM2 CRB/TIS sealing driver (`#authority` audited) replacing the prototype seed; (3) fix `coax c --freestanding` native-check bug + add `copy_from_untrusted` / `#align` / `#max_stack`; (4) boot verification on real ARM64 (or x86_64 VT-d) silicon. |
| **Phase 2 (Horizon): Native Coax `oa_gpu` + `oa_compositor` PDs on seL4** | **DEFER (Re-evaluate after M3)** | Re-evaluate once Profile A's bare-metal Coax `GA10x`/`AD10x` driver + Psionic Qwen4 run reliably on physical RTX hardware; at that point moving `gpu_ops` into an IOMMU-isolated seL4 PD eliminates Linux from the entire trusted workstation TCB. |

---

## 8. Reproducing the Verification

```sh
# 1. Verify #authority policy (0 surviving mutants), bounded VirtIO effects, freestanding aarch64
#    0-libc build, static CapDL isolation, live QEMU seL4 boot, and independent BIP-340 verify:
./tests/test_m7_sel4.sh

# 2. Build the seL4 Microkit loader.img and CapDL report.txt directly:
./research/sel4/build.sh
```
