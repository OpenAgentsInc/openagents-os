# Profile A: Bare-Metal UEFI GPU OS (`openagents-os-bare`)

Technical specification for the zero-Linux, zero-CUDA, zero-`libc` UEFI bootable appliance profile (`bare/`).

---

## 1. Design Principle: Freestanding Coax Over Minimal `#boundary` Glue

Bare-metal bring-up separates **hardware protocol logic** (100% safe, bounds-checked, `#authority` freestanding Coax with `#test`/`#forall` and 0-survivor mutation gates) from **hardware side effects** (~600–1,000 LOC of audited C11/asm `#boundary` shims carrying `#effects(foreign, unsafe)`):

| Layer | Language | Responsibilities |
|---|---|---|
| `bare/boot/efi_entry.c` + `trampoline.S` | C11 (`-ffreestanding`) + minimal asm | PE32+ entry (`BOOTX64.EFI`), UEFI Boot Services thunks, GOP capture, ACPI RSDP/XSDT/MCFG discovery, `EFI_BLOCK_IO_PROTOCOL` reads, `ExitBootServices`, private GDT/TSS/256-gate IDT, CR3 4-level page tables + `IA32_PAT`, COM1 serial trap handler |
| `bare/boot/mmio_boundary.c` | Audited C11 `#boundary` | Volatile 32/64-bit BAR MMIO reads/writes, memory/WC fences, coherent DMA page allocator, RDTSC calibration, PS/2 & USB HID/COM1 byte polls |
| `bare/drivers/nvidia_gsp/*.coax` | Freestanding `#authority` Coax | VBIOS/PCIR/NPDE/BIT/`FWSEC-FRTS` parsing, downward WPR2 layout, Radix3 ELF loader, R610 GSP 63-slot SPSC RPC queues + XOR checksums + fragmentation, 48-bit Ampere/Ada GMMU v2, GPFIFO/pushbuffer/QMD v03_00 builders |
| `bare/drivers/net_*/*.coax` | Freestanding `#authority` Coax | Ethernet II, ARP, IPv4/ICMP, UDP/DHCPv4, 8-slot TCPv4, HTTP/1.1 + SSE OpenAI API over thin NIC DMA ring shims (`virtio-net`, `e1000`, `rtl8125`) |
| `core/` + `psionic/lib/qwen4/` | Freestanding Coax | GGUF v3 parser, auto-VRAM context sizer, Qwen4 graph orchestration, split-pane GOP WM + telemetry HUD, `#script` live-app compiler/VM, agent harness |

---

## 2. UEFI Boot & Memory Map Contract (`bare/boot/`)

1. **Build toolchain:** Compile Coax with `./coax/bin/coax c --freestanding`, then compile C11 + entry stubs with:
   ```sh
   clang -target x86_64-unknown-windows -ffreestanding -fno-stack-protector \
         -mno-red-zone -O2 -c ...
   lld-link /subsystem:efi_application /entry:efi_main /out:BOOTX64.EFI ...
   ```
   Zero `libc`, zero `gnu-efi`, zero EDK2 tree required.
2. **Payload & `>4 GiB` GGUF Loading:**
   - Small signed payloads (`gsp_ga10x.bin`, `.coaxgpu` kernel packs) load from ESP via `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` with SHA-256 verification.
   - Large model weights (`>4 GiB`, exceeding FAT32 limits) stream via `EFI_BLOCK_IO_PROTOCOL` from a raw GPT partition with fixed label `COAX-MODEL-DATA` (or GPT partition type UUID), reading directly into page-aligned system RAM buffers before `ExitBootServices`.
3. **Hardware Discovery (Zero Config-Space Writes):**
   - Validate ACPI 2.0 RSDP/XSDT/MCFG checksums.
   - Read-only ECAM PCIe scan (`seg_base + (bus<<20) + (dev<<15) + (fn<<12)`), recording GPU BAR0/BAR1/BAR2 extents and NIC BARs via `EFI_PCI_IO_PROTOCOL.GetBarAttributes`.
   - Capture GOP physical base, pixel stride, width/height, and RGB/BGR bitmasks.
4. **Runtime Ownership (`ExitBootServices`):**
   - Retry `GetMemoryMap` + `ExitBootServices` with 16 KiB slack and zero intervening allocations.
   - Install private 64-bit GDT, TSS, 256-gate IDT (exception stubs dump vector, RIP, CS, RFLAGS, CR2, error code to COM1 and halt), enable SSE/OSXSAVE/AVX.
   - Build 4-level identity page tables (2 MiB leaves; 4 KiB splits where required) with `IA32_PAT = 0x0007040100070406`: **UC** for PCI MMIO BARs, **WC** for GOP framebuffer, **WB** for conventional RAM.

---

## 3. NVIDIA Ampere (`GA10x`) & Ada (`AD10x`) Bare-Metal Bring-Up

The `bare/drivers/nvidia_gsp/` driver implements the 8-function `core/hal/gpu_ops.coax` contract and supports both **Ampere (`SM86`)** and **Ada Lovelace (`SM89`)** from a single runtime-detected binary:

### 3.1 Verified `GA10x` vs `AD10x` Hardware Delta

| Component | Ampere (`GA10x` / `SM86`, e.g., RTX 3090) | Ada (`AD10x` / `SM89`, e.g., RTX 4080 `10de:2704`) |
|---|---|---|
| Boot firmware | VBIOS `FWSEC-FRTS` → SEC2 `BooterLoad` → R610 `gsp_ga10x.bin` | Identical (`gsp_ga10x.bin`) |
| Page tables | 48-bit 5-level Ampere GMMU v2 (4 KiB + 2 MiB leaves, apertures 0=FB / 2=Sysmem) | Identical |
| GPFIFO / Usermode doorbell | `0xC56F` (`AMPERE_CHANNEL_GPFIFO_A`) / `0xC461` (`TURING_USERMODE_A`) | Identical |
| DMA Copy class | `0xC7B5` (`AMPERE_DMA_COPY_B`) | **Identical (`0xC7B5`)** (`0xC8B5` is Hopper-only) |
| Compute class | `0xC7C0` (`AMPERE_COMPUTE_B`) | **`0xC9C0` (`ADA_COMPUTE_A`)** (runtime-selected) |
| Launch descriptor | QMD v03_00 (256 bytes, `QMD_MAJOR_VERSION=3`) | Identical layout (v04_00 is Hopper-only) |
| QMD DW51 `SASS_VERSION[31:24]` | `0x86` | **`0x89`** (runtime-stamped) |
| SASS ISA encoding | `SM86` 128-bit instruction words | `SM89` (100% binary-compatible with `SM86` + Ada FP8 QMMA) |

*(Future Blackwell `SM120` adds a separate GSP-FMC + QMD v05_00 driver behind the same `gpu_ops` HAL; AMD RDNA3 `gfx1100` adds PSP/MEC/SDMA + AQL packets behind `gpu_ops`.)*

### 3.2 Mandatory Verification Oracles (M2 Gate)

1. **Offline Clang R610 Layout Oracle (`tests/r610_oracle/`):** Compiles actual NVIDIA open-gpu-kernel-modules R610 C headers with Clang and compares every field offset, struct size, zero-padding byte, XOR checksum, Radix3 entry, WPR2 boundary, and GMMU v2 PTE/PDE emitted by our `#authority` Coax modules byte-for-byte.
2. **M2 Smoke Kernel Gate:** Before loading any LLM, `init_hw()` must launch a 256-thread Coax-compiled compute kernel (`out[tid] = tid * 3 + base`) via `0xC7C0`/`0xC9C0`, copy VRAM → coherent sysmem via `0xC7B5`, wait on the 64-bit coherent semaphore (`wait_u64`), and verify all 256 words exact.

---

## 4. Offline `.coaxgpu` Kernel Pack & `#authority` SASS Verifier

Instead of hand-assembling tens of thousands of lines of raw SASS, **all compute kernels stay in pure Coax** (`psionic/lib/qwen4/kernels-cuda.coax`):

1. **Build-time compilation (build host only):**
   - `coax cuda` emits CUDA C from `psionic/lib/qwen4/kernels-cuda.coax`.
   - `ptxas`/`nvcc -cubin -arch=sm_86` (and `-arch=sm_89`) produces ELF cubins.
   - `bare/tools/pack_coaxgpu.coax` extracts each kernel's raw `.text.<name>` machine code, register count, shared-memory bytes, constant-bank `c0[0x160..]` parameter offsets, and SHA-256 into a compact `.coaxgpu` binary table.
2. **Static SASS Verification (`core/policy/sass-audit-policy.coax`, `#authority`):**
   - Decodes 128-bit `SM86`/`SM89` instruction slots and control words (`stall`, `yield`, `wr`/`rd` scoreboards `0..5`, `wait` mask, `reuse`).
   - Enforces zero errors before packing: valid stall/yield rules, no reserved barrier index `6`, no branch crossing kernel extent, no XU/SFU write-barrier reassignment before wait.
   - Cross-checked differentially against `nvdisasm -hex -b SM86` / `-b SM89` in CI.

---

## 5. Full Qwen4-35B-A3B via 3-Tier VRAM / RAM / NVMe Expert Streaming & Cooperative Loop

### 5.1 Full-Quality 3-Tier Residency (No Forced Quant Downgrade on 16 GB GPUs)

Rather than forcing 16 GB GPUs (like RTX 4080) down to lossy `IQ2` or smaller models, `llm_ops.init` runs **full normal `Qwen4-35B-A3B` (`Q4_K_M`, ~20.5 GB, or larger MoEs)** on any `>= 16 GB` GPU by reusing Psionic's exact bit-preserving tiering architecture (`psionic/lib/expert-stream.coax` Ch. 191, `ch096` decayed-heat cache, `ch100`/`ch101` `#authority` tier planner, and `psionic/platform/qwen4-cuda.c`'s hybrid MoE + zero-VRAM PLE pipeline):

1. **Tier 0 — GPU VRAM (always resident):** 100% of dense/attention/Gated DeltaNet/router/shared-expert weights + FP16 KV cache (auto-scaled `64K → 32K → 16K → 8K`) + a **hot-expert VRAM cache** holding the highest-heat routed experts (~60–70% of all Qwen4 `Q4_K_M` experts on a 16 GB card; 100% resident on 24 GB cards).
2. **Tier 1 — Coherent Pinned System RAM (PCIe DMA via `0xC7B5`):** Zero-VRAM Layer-1 (`blk.1`) PLE table + overflow/cold routed MoE experts kept in host RAM (coherent GMMU aperture 2), streaming only the active top-K routed experts per token into GPU staging buffers (`d_exp_remap_ids`) asynchronously on the `0xC7B5` DMA Copy channel overlapped with compute on `0xC7C0`/`0xC9C0`.
3. **Tier 2 — NVMe / BlockIO Streaming (for checkpoints exceeding RAM, e.g., 100B–500B+ MoEs):** Cold experts beyond host RAM stream on-demand from raw GPT `COAX-MODEL-DATA` via `EFI_BLOCK_IO_PROTOCOL` / bare-metal NVMe queue (or Linux `io_uring`/direct I/O on Profile B), governed by `expert-stream.coax`'s decayed-frequency heat policy (`1,024 heat/use`, `9/10` decay per 256 tokens, `4 * incoming > 5 * coldest + 4,096` admission hysteresis, next-layer prefetch).

**Bit-exactness invariant (Psionic Ch. 96):** Tier placement changes *where* an expert's bytes live, never its route weight or arithmetic — tiered 16 GB execution must produce bit-identical tokens to full-VRAM 24 GB execution.

### 5.2 Cooperative Main Loop (Zero UI Freeze During Generation)

Between every single GPU token decode step (while waiting on `wait_u64` or immediately after token emission):

1. Poll keyboard (PS/2 / USB HID) and COM1 serial input; route to left chat pane or focused right-pane `#script` app.
2. If `>= 16 ms` elapsed since last frame, execute active right-pane app's `on_tick(st, dt_ms)` and `on_draw(st)` under a strict per-frame instruction budget (500k ops) onto the clipped right-pane canvas.
3. Sample GPU die temperature, P-state, busy ratio, VRAM, and tok/s into the top telemetry strip / `[F1:HUD]`.
4. Poll Ring-0 NIC RX/TX rings to drive active LAN HTTP/SSE connections without stalling local display or generation.
