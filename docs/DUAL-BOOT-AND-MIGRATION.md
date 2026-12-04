# Dual-Booting & Migrating a NixOS Workstation to OpenAgents OS

This playbook describes how to develop, dual-boot, and eventually cut over an existing NixOS workstation to **OpenAgents OS** without repartitioning disks, breaking active services, or losing remote Tailscale/SSH access.

---

## 1. Zero-Repartition Dual-Boot Architecture

On a modern UEFI workstation running `systemd-boot` (255+) with Secure Boot disabled, TPM2 (`/dev/tpmrm0`), KVM (`/dev/kvm`), Linux 6.12+ (`sched_ext` + `lsm=landlock,yama,bpf`), and a standard `>= 512 MiB` FAT32 ESP (`/boot`), you can test **both** OpenAgents OS profiles alongside an existing NixOS installation across three progressive tiers:

### Tier 0 — Co-Resident on the Running NixOS Host (Zero Reboot)

If the host kernel already exposes `/dev/kvm`, `/dev/tpmrm0`, `/sys/kernel/sched_ext`, and `lsm=landlock,yama,bpf`, most Profile B components and QEMU-based Profile A tests run directly on the existing workstation with zero boot changes:

- **M0 (Bare-metal boot):** Run `openagents-os-bare.efi` inside QEMU/OVMF on the workstation itself.
- **M1 (`oa-signer`, `oa-cpu-limits`, `oa-gpu-limits`):** Run and verify in user/dry-run mode against real TPM2 and sysfs/NVML telemetry.
- **M4 (KVM microVM workrooms):** Spawn isolated Alpine/minimal-Linux microVMs over `/dev/kvm` + `AF_VSOCK` + `VirtioFS`.
- **M5 (`oa-compositor`):** Run on a secondary TTY (`tty2`/`tty3`) or on a secondary display head without touching the primary `tty1` session.
- **M6 (`oa-sched-ext`, `oa-lsm`):** Load and verify against `/sys/kernel/sched_ext` and BPF-LSM (with automatic kernel fallback on fault).

### Tier 1 — Profile B Dual-Boot via NixOS `specialisation` (Zero Repartitioning)

Add a NixOS `specialisation.openagents-os` block to the host flake importing `github:OpenAgentsInc/openagents-os`:

- Every `nixos-rebuild switch` generates **two** `systemd-boot` entries sharing `/nix/store` and `/home`:
  1. **Default entry:** Existing workstation configuration (untouched).
  2. **Specialisation entry:** `OpenAgents OS (Linux)` (`nixos-generation-N-specialisation-openagents-os.conf`).
- Test safely with one-shot boot:
  ```sh
  sudo bootctl set-oneshot nixos-generation-<N>-specialisation-openagents-os.conf
  sudo reboot
  ```
- Any hang, display failure, or hard power cycle automatically boots back into the default working generation.

### Tier 2 — Profile A (`openagents-os-bare`) Dual-Boot from ESP + USB 3.2 Drive

With Secure Boot disabled and sufficient free space on `/boot` (ESP):

1. Copy the bare-metal payload (~45 MiB total) to the ESP:
   - `/boot/EFI/openagents-os/openagents-os-bare.efi` (~500 KB)
   - `/boot/EFI/openagents-os/gsp_ga10x.bin` (~40 MB)
   - `/boot/EFI/openagents-os/qwen4-sm89.coaxgpu` (~1 MB)
2. Add a `systemd-boot` Type #1 EFI entry at `/boot/loader/entries/openagents-os-bare.conf`:
   ```ini
   title   OpenAgents OS (Bare-Metal UEFI)
   efi     /EFI/openagents-os/openagents-os-bare.efi
   ```
3. Place `>4 GiB` GGUF model weights on a fast **USB 3.2 NVMe stick/enclosure** formatted with a raw GPT partition (`PARTLABEL=COAX-MODEL-DATA`) read via `EFI_BLOCK_IO_PROTOCOL` — leaving the host's primary NVMe completely untouched.
4. Boot strictly via one-shot:
   ```sh
   sudo bootctl set-oneshot openagents-os-bare.conf
   sudo reboot
   ```
   A hard reset or `/reboot` returns automatically to NixOS.

---

## 2. Remote Bare-Metal GPU Development via VFIO + iGPU

On workstations with **both an integrated GPU (e.g., Intel UHD 770) and a discrete NVIDIA GPU (e.g., RTX 4080 `AD103`)**, you can iterate on Profile A (`openagents-os-bare.efi`) against **real NVIDIA silicon remotely over SSH/Tailscale** without rebooting the host:

1. Enable IOMMU in the host kernel cmdline (`intel_iommu=on iommu=pt` or `amd_iommu=on iommu=pt`) while keeping host display on the iGPU.
2. Temporarily stop GPU consumers (`ollama`, `coder-earn`, etc.) and bind the NVIDIA PCIe GPU (+ its HDMI audio function) to `vfio-pci`.
3. Launch QEMU/OVMF with `-device vfio-pci,host=01:00.0` booting `openagents-os-bare.efi`, capturing COM1 serial logs and virtual display directly over SSH.
4. On exit, rebind the GPU to `nvidia` (or reboot cleanly). Host SSH/Tailscale never drops, and every bare-metal GPU test gets automated timeouts and full serial traces.

---

## 3. Workstation Hardware Realities & Constraints Checklist

Check these four hardware realities before dual-booting or cutting over any workstation:

1. **16 GB vs 24 GB VRAM — Full Normal Qwen4 via 3-Tier Expert Streaming:**
   - **24 GB VRAM (RTX 3090 / 4090):** Full `Qwen4-35B-A3B Q4_K_M` (~20.5 GB) stays 100% resident in VRAM alongside FP16 KV cache.
   - **16 GB VRAM + large RAM/NVMe (e.g., RTX 4080 + 125 GiB RAM + PCIe 4.0 NVMe):** Still runs **full normal `Qwen4-35B-A3B Q4_K_M`** (no forced downgrade to `IQ2` or smaller models) via Psionic's bit-preserving 3-tier placement (`ch096` decayed-heat VRAM hot-expert cache + `psionic/platform/qwen4-cuda.c` zero-VRAM host-pinned PLE + async `0xC7B5` PCIe DMA streaming of overflow experts from host RAM, scaling to NVMe via `expert-stream.coax` for >125 GB MoEs).
2. **WiFi-Only Hosts Lose Remote Access in Bare-Metal Mode:**
   - Bare-metal Profile A does not implement WiFi/WPA3 or Tailscale. On WiFi-only boxes, only boot bare-metal on hardware when physically at the desk (or use VFIO inside QEMU/OVMF remotely).
   - For bare-metal LAN OpenAI/SSE serving, use a wired NIC (`virtio-net` in QEMU, Intel `e1000`/`e1000e`/`i210`, or Realtek `RTL8125` once its Ring-0 DMA ring shim lands).
3. **Dual-Card Multi-Monitor Setups:**
   - Profile A UEFI GOP drives the primary firmware boot display only.
   - Profile B (`oa-compositor`) must drive all connected heads across both GPUs (including rotated side monitors) before replacing `tty1`.
4. **Single-Partition `ext4` Root vs Immutable A/B `image.repart`:**
   - Workstations with `/` and `/home` on a single `ext4` partition **must not** be converted in-place to the wipe-and-repart A/B appliance image (`linux/nix/modules/openagents-os-image.nix`).
   - When ready for the full immutable A/B + TPM2-encrypted `/home` appliance, prefer installing a **second M.2 NVMe** (keeping the original workstation drive intact as a physical fallback) or perform a verified full backup before clean provisioning.

---

## 4. Staged Cutover Timeline & Exit Gates

| Stage | When to Enter | What Changes | Hard Exit Gate to Advance |
|---|---|---|---|
| **Stage 0: Co-Resident Dev** | Immediately (M0, M1, M4, M6) | Zero changes to default boot. Develop/verify QEMU OVMF, `oa-signer`, KVM microVMs, and BPF programs on existing Linux 6.18+ host. Optionally enable `intel_iommu=on` for remote VFIO M2/M3 testing. | M0, M1, M2 (VFIO), M4 pass automated verification suites |
| **Stage 1: Dual-Boot Burn-In** | After M1 + M4 + M5 compositor pass in VM/TTY | Add `specialisation.openagents-os` in `systemd-boot` (existing OS remains default) and optionally `/boot/EFI/openagents-os/openagents-os-bare.efi` via `bootctl set-oneshot`. | Boot cleanly into `openagents-os` specialisation and verify all hardware (dual monitors, audio/mic, WiFi, Tailscale, GPU, microVMs) |
| **Stage 2: Default Boot Swap (Profile B)** | Only after **~1 week of daily driving** Stage 1 with zero blocking regressions | Make OpenAgents OS Profile B the default `systemd-boot` entry; retain previous workstation generation as an explicit pinned fallback entry. | All 5 daily-driver gates green: (1) dual-card monitors + Chrome/WebGPU + Xwayland, (2) background daemons + Tailscale + WiFi + Docker + audio/mic + Pylon, (3) `oa-signer` key custody + KVM agent workrooms, (4) `oa-cpu-limits`/`oa-gpu-limits` + `oa-sched-ext` stable under heavy compiles, (5) verified 1-reboot fallback |
| **Stage 3: Immutable A/B Appliance** | After Stage 2 is stable and boring | Deploy immutable `image.repart` (RO `/nix/store`, `tmpfs` `/`, A/B `systemd-sysupdate`, TPM2-LUKS `/home`) onto a dedicated second NVMe or cleanly reprovisioned drive. | Verified failed-boot A/B rollback preserves encrypted `/home` with zero data loss |
