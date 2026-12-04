# Profile B: Multi-Domain Linux / NixOS Host (`linux/`)

Immutable A/B NixOS-built workstation & headless build-host target (`openagents-os-linux`, Milestones M1, M4, M5, M6).

- `compositor/` — Revived Coax Wayland + Xwayland + multi-card rotated screen compositor + `desk-control-v2` + zero-copy Vulkan/DMABUF (`#lease`) + `virtio-gpu` cross-domain guest window import.
- `signer/` — `oa-signer`: isolated TPM2-sealed Nostr key and wallet custody daemon enforcing `#authority` signing/spending limits.
- `vmm/` — Ephemeral KVM/Firecracker microVM runner (`AF_VSOCK` tool RPC + SSRF-hardened host egress proxy + secret-masked `VirtioFS`) and Coax-written bounded virtio device models.
- `bpf/` — `coax c --bpf` programs: `oa-sched-ext.coax` (`sched_ext` frame-deadline CPU scheduler) and `oa-lsm.coax` (BPF-LSM domain enforcement generated from `host.coax`).
- `daemons/` — Compiled Coax system daemons: `oa-cpu-limits`, `oa-gpu-limits`, `oa-camera-serve`, `oa-hands`, `oa-screen-record`, `oa-dictate`, `oa-update`.
- `nix/` — Thin, frozen NixOS flake consuming `host.coax` JSON output (`openagents.os.host.v1`) to build immutable A/B `image.repart` + TPM2-encrypted `/home` + `systemd-sysupdate` boot-counted appliances.
