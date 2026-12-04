# Verification Suites (`tests/`)

End-to-end verification harnesses for OpenAgents OS:

- **Policy & mutation gates:** `./scripts/check.sh` runs `coax check`, `coax test`, and `coax mutate` (zero surviving mutants) on every `#authority` policy in `core/policy/`.
- **Bare-metal QEMU/OVMF tests (M0/M2/M3):** Boot `BOOTX64.EFI` under OVMF with COM1 serial verification and GOP framebuffer readback.
- **Clang R610 layout oracle (M2):** Cross-checks Coax-serialized WPR, GSP RPC, and GMMU v2 structures byte-for-byte against NVIDIA R610 published headers.
- **Immutable A/B image tests (M1/M5):** Boot NixOS `image.repart` under QEMU/KVM + `swtpm` and verify first-boot repartitioning, TPM2 `/home` unlock, `oa-signer` isolation, and A/B rollback.
