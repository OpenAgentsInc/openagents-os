# Profile A: Bare-Metal UEFI Appliance (`bare/`)

Zero-Linux, zero-CUDA, zero-`libc` UEFI bootable target (`openagents-os-bare`, Milestones M0, M2, M3).

- `boot/` — Minimal UEFI PE32+ entry (`BOOTX64.EFI`), GOP framebuffer capture, ACPI/MCFG PCIe discovery, `EFI_BLOCK_IO_PROTOCOL` `>4 GiB` GGUF streaming, `ExitBootServices`, private GDT/IDT/4-level page tables.
- `drivers/nvidia_gsp/` — Freestanding `#authority` Coax port of VBIOS `FWSEC-FRTS`, Radix3 ELF loader, R610 GSP-RM 63-slot SPSC RPC queues, Ampere/Ada GMMU v2 page tables, and runtime-detected `GA10x` (`0xC7C0` / `0x86`) + `AD10x` (`0xC9C0` / `0x89`) compute + `0xC7B5` DMA channels.
- `drivers/net_e1000/` — Freestanding Coax Ethernet/ARP/IPv4/ICMP/UDP/DHCPv4/TCPv4 stack over a minimal `e1000`/`e1000e`/`virtio-net` DMA ring shim.
- `vm/` — Freestanding in-RAM `#script` compiler + bounded bytecode/Wasm32 runtime for 60 fps live hot-reloaded apps.
- `tools/` — Offline `.coaxgpu` kernel packer (`psionic` CUDA C → build-time `ptxas` → audited SASS blobs), `#authority` SASS scoreboard/hazard verifier, and `>4 GiB` GPT/UEFI ISO builder.
