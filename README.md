# OpenAgents OS

**OpenAgents OS** — a verifiable, self-evolving operating system written in [Coax](https://github.com/OpenAgentsInc/coax) and powered by [Psionic](https://github.com/OpenAgentsInc/psionic).

One freestanding Coax OS core (`#authority` policies with zero surviving mutants, `#effects`-enforced contracts, durable agent execution, `#script` live apps, telemetry HUD, and Psionic model orchestration) targeting two first-class boot profiles:

1. **Profile A (`openagents-os-bare`) — Zero-Linux UEFI Bare-Metal GPU Appliance:** Boots straight from UEFI (`BOOTX64.EFI`) into Ring-0 Coax + bare-metal NVIDIA Ampere/Ada (`GA10x`/`AD10x`) GSP-RM driver + pure-Coax Psionic Qwen4 + cooperatively ticked live `#script` apps + Ring-0 LAN OpenAI/Nostr server.
2. **Profile B (`openagents-os-linux`) — Immutable Multi-Domain Workstation & Build Host:** Declarative Coax `host.coax` compiled to JSON for a thin, frozen NixOS A/B `image.repart` appliance (users never touch Nix), pairing a small trusted host (Coax Wayland/Vulkan compositor, TPM2-sealed `oa-signer`, Coax `sched_ext` & BPF-LSM) with one ephemeral KVM microVM per untrusted agent or Pylon compute job.

## Documentation

- [docs/SPEC.md](docs/SPEC.md) — Canonical architecture & implementation specification
- [docs/ROADMAP.md](docs/ROADMAP.md) — Dependency-ordered execution roadmap (M0–M7) and GitHub issue map
- [docs/DUAL-BOOT-AND-MIGRATION.md](docs/DUAL-BOOT-AND-MIGRATION.md) — Zero-repartition dual-boot playbook (NixOS `specialisation`, ESP `bootctl set-oneshot`, remote VFIO GPU dev, cutover gates)
- [docs/BARE-METAL-GPU.md](docs/BARE-METAL-GPU.md) — Profile A zero-Linux UEFI boot, NVIDIA `GA10x`/`AD10x` GSP-RM bring-up, `.coaxgpu` SASS packing & VRAM tiering
- [docs/ISOLATION-AND-SIGNER.md](docs/ISOLATION-AND-SIGNER.md) — Profile B trust domains, TPM2 `oa-signer`, KVM microVM workrooms, Flue durable settlement, and `coax c --bpf`
- [INVARIANTS.md](INVARIANTS.md) — Sixteen non-negotiable engineering invariants

## Quick Start

```sh
# 1. Clone with pinned Coax and Psionic submodules
git clone --recursive https://github.com/OpenAgentsInc/openagents-os.git
cd openagents-os

# 2. Install the published checked Coax compiler
./coax/build.sh

# 3. Run typechecks, unit/property checks, and zero-survivor #authority mutation gates
./scripts/check.sh
```

## Repository Layout

```text
openagents-os/
├── coax.toml                   # Package roots: @coax, @psionic, @os
├── coax -> vendor/coax/coax    # Pinned OpenAgentsInc/coax submodule
├── psionic -> vendor/psionic/psionic  # Pinned OpenAgentsInc/psionic submodule
├── core/                       # 100% Freestanding Coax OS core (shared by Profile A & B)
│   ├── hal/                    # Narrow typed HAL contracts (gpu, llm, display, net, signer, vm)
│   ├── policy/                 # #authority policies (0 surviving mutants mandatory)
│   ├── agent/                  # Durable agent loop, tool parser, MCP + OpenAI SSE control plane
│   ├── apps/                   # #script_api (<os.coax>), app registry, coax compat hot-reload
│   ├── wm/                     # Split-pane WM, dwindle tiling, theme compiler, telemetry HUD
│   └── host/                   # Typed host.coax schema & JSON emitter
├── bare/                       # Profile A: Zero-Linux UEFI bare-metal GPU OS
├── linux/                      # Profile B: Multi-domain Linux/NixOS workstation & build host
├── docs/SPEC.md                # Canonical architecture & implementation specification
├── examples/                   # Public example host descriptions (zero private secrets/hosts)
├── scripts/                    # Verification entrypoints (thin wrappers only; tools live in Coax)
└── tests/                      # QEMU/OVMF bare-metal boot tests, R610 oracle, image tests
```

## Roadmap

- **M0:** `coax c --freestanding` in `OpenAgentsInc/coax` + QEMU/OVMF `BOOTX64.EFI` smoke boot
- **M1:** Headless `build-host` profile (`host.coax` → Nix) + TPM2-sealed `oa-signer` + core power/update policies
- **M2:** Bare-metal Coax NVIDIA `GA10x`/`AD10x` GPU driver (`FWSEC` → R610 GSP → GMMU v2 → `0xC7C0`/`0xC9C0`) + `.coaxgpu` SASS verifier
- **M3:** Bare-metal Psionic Qwen4 + live `#script` right-pane apps + Ring-0 HTTP/SSE server
- **M4:** Linux KVM microVM agent workrooms (`AF_VSOCK` RPC + SSRF egress proxy + `VirtioFS` secret masking) + durable settlement
- **M5:** Zero-copy Coax Wayland/Vulkan compositor (`#lease` DMABUF + `virtio-gpu` guest panels) + immutable A/B `image.repart`
- **M6:** `coax c --bpf` (`oa-sched-ext` frame-deadline scheduler + `oa-lsm` hooks)
- **M7:** Microkernel (`seL4`) convergence study

## License

Apache License 2.0 — see [LICENSE](LICENSE).
