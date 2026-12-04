# Needs Owner — Physical Hardware Sign-Off Gates

All 13 OpenAgents OS epic issues (`#1`–`#13`) and all upstream `OpenAgentsInc/coax` compiler prerequisites (`--freestanding`, `--no-float`, scoped `#lease`, and `coax c --bpf`) are implemented, tested, and verified on `main` (19 `#authority` units, `4,068` mutants, `0` survived). **9 of 13 issues are closed end-to-end** (`#1`, `#2`, `#3`, `#4`, `#6`, `#9`, `#11`, `#12`, `#13`).

The remaining **4 open issues (`#5`, `#7`, `#8`, `#10`)** are kept open strictly because their final acceptance boxes require **physical hardware actions** (enabling `intel_iommu=on` / VFIO or an at-the-desk one-shot UEFI reboot, or switching a live physical dual-monitor TTY) that cannot be executed safely over SSH without owner consent and desk access.

---

## 1. Issue `#5` — Bare-Metal NVIDIA GA10x/AD10x Live Silicon Smoke Gate
- **Already verified on `main` (`b8264e8`):** `gsp-boot-policy.coax` (`355` mutants, `0` survived), zero-libc ELF & PE32+ `BOOTX64_M2.EFI`, Clang C11 R610 byte-for-byte oracle (`1,353,194` bytes, `0` mismatches), live QEMU Q35 + OVMF Ring-0 rehearsal (`M2_REHEARSAL_PASS`).
- **Owner action required:** Either enable `intel_iommu=on iommu=pt` on a host with an unbound secondary RTX 3090 / RTX 4080 for QEMU/OVMF VFIO passthrough, OR stage `BOOTX64_M2.EFI` on the ESP and run `bootctl set-oneshot` at the desk.
- **Pass bar to close `#5`:** Live silicon reaches `GSP_INIT_DONE`, launches `oa_smoke_256` (`out[tid] = tid * 3 + base`), DMAs VRAM → coherent sysmem, verifies all 256 words exact, and prints live die temperature & P-state telemetry.

## 2. Issue `#7` — Bare-Metal Full `Qwen4-35B-A3B` (`Q4_K_M`) Silicon Tok/s & Logit Gate
- **Already verified on `main` (`c2c28a2`):** `residency-policy.coax` (`407` mutants, `0` survived), zero-libc `BOOTX64_M3.EFI`, 3-tier bit-exact parity (24 GB VRAM vs 16 GB VRAM+RAM vs 3-tier VRAM+RAM+NVMe + MTP rollback, both quantized & 256-expert IEEE-754 `f32`), live QEMU/OVMF NVMe `EFI_BLOCK_IO_PROTOCOL` boot (`M3_QWEN4_REHEARSAL_PASS`), and real 24.47 GB multi-shard `Qwen4-35B-A3B` GGUF ingestion (`0` byte discrepancy).
- **Owner action required:** Provision full `Qwen4-35B-A3B` (`Q4_K_M`, ~20.5 GB) into a `COAX-MODEL-DATA` GPT partition and boot on physical RTX 4080 / RTX 3090 silicon (VFIO or one-shot UEFI, after `#5` silicon gate).
- **Pass bar to close `#7`:** Bare-metal Ring-0 execution produces greedy tokens bit-identical to Linux `vendor/psionic/psionic/platform/qwen4-cuda.c` and records honest measured cold prefill and decode tok/s.

## 3. Issue `#8` — Bare-Metal Self-Evolving OS Physical GPU + NIC Boot Gate
- **Already verified on `main` (`3c03fe2`):** `script-vm-policy.coax` (`238/238`, `0` survived), `tool_harness.coax` (`346/346`, `0` survived), 168 KiB zero-libc `BOOTX64_M3_OS.EFI`, `1280x800` GOP split-pane readback, cooperative 60 Hz `#script` game hot-reload with `#persisted` state preservation & fault isolation, and live QEMU Q35 + OVMF `e1000` DHCP/HTTP/SSE/`patch_web_ui` `curl` verification (`M3_SELF_EVOLVING_OS_PASS`).
- **Owner action required:** Boot `BOOTX64_M3_OS.EFI` directly on physical RTX 3090 / RTX 4080 hardware alongside `#5` and `#7`.
- **Pass bar to close `#8`:** Live Qwen4 prompt triggers `set_theme` + `app_write` on the physical GOP display while a remote LAN `curl -N http://<ip>:8080/v1/chat/completions` streams live SSE tokens and `patch_web_ui` edits `GET /`.

## 4. Issue `#10` — Physical Dual-Card Workstation HDMI & Live `tty2` VT-Switch Burn-In
- **Already verified on `main` (`d17bff6`):** `desk-buffer-policy.coax` (`160/161`, `0` survived), `desk-control-policy.coax` (`69/69`), `record-policy.coax` (`391/396`, `0` survived), real Coax `#lease` negative checks (`E0991`–`E0993`), native macOS & Linux x86-64 builds, headless multi-card rotated topology (`3640x1920`, `6200x2160`, `5120x2160`, `cpu_readbacks == 0`), live `AF_UNIX` Wayland + `desk-control-v2` socket tests, and all 6 media daemon `--self-test` gates.
- **Owner action required:** Follow `docs/DUAL-BOOT-AND-MIGRATION.md` (§4 Stage 1–2): enable `specialisation.openagents-os` on a dual-card workstation (e.g., upright 1440p NVIDIA HDMI + rotated 1080p Intel iGPU HDMI) and test `linux/compositor/oa-session.sh` on `tty2`/`tty3`.
- **Pass bar to close `#10`:** Chrome/WebGPU, terminal, Xwayland client, and a `virtio-gpu` microVM guest window render across both physical cards with zero CPU readback, and physical `Ctrl+Alt+F1`/`F2` VT switching drops and reacquires DRM master cleanly with zero stuck keys.
