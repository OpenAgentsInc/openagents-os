# OpenAgents OS — Frozen NixOS Adapter & Immutable A/B Appliance Flake

This flake is the thin, pinned NixOS adapter for **OpenAgents OS (Linux Profile B)**. End users describe machines in typed Coax (`core/host/host.coax` -> `openagents.os.host.v1` JSON) and never author or evaluate Nix directly.

## Modules

- `nixosModules.openagents-os` (`modules/openagents-os.nix`): Consumes `openagents.os.host.v1` JSON, materializes read-only capability grants under `/etc/openagents-os/{host,power,isolation,screens,updates}.json`, enforces build-time security assertions, and supports zero-repartition dual-boot via `specialisation.openagents-os`.
- `nixosModules.build-host` (`modules/build-host.nix`): Composes `openagents-os` for headless build hosts with bounded `nix-daemon` `TasksMax`/`MemoryMax` and disk floor enforcement (`>= 40 GiB`).
- `nixosModules.openagents-os-image` (`modules/openagents-os-image.nix`): Builds the Stage 3 immutable A/B appliance raw disk image (`image.repart`) with:
  - **Immutable OS:** `nix.enable = false`, `system.switch.enable = false`, ephemeral `tmpfs` `/`, read-only ext4 `/nix/store`.
  - **512-byte GPT layout:**
    - `10-esp`: FAT32 ESP with `systemd-boot`, locked `loader.conf` (`editor no`), and boot-counted UKI (`/EFI/Linux/openagents-os_<ver>+3.efi`).
    - `20-root-a`: Read-only Slot A holding `/nix/store` (minimized up to `8G` default).
    - First-boot `systemd-repart` creates `30-root-b` (`Label = "_empty"`, matching `8G` slot) and `40-home` (ext4 inside TPM2-encrypted LUKS2, `Label = "openagents-home"`, auto-unlocked via `/dev/tpmrm0` and `/etc/crypttab`).
  - **Atomic A/B Updates & Boot Counting:** `systemd-sysupdate` (`10-uki` with `TriesLeft=3`, `20-root` read-only partition) + `oa-update` (`core/policy/update-policy.coax`) + `boot-complete.target` gated on `/home`, `oa-signer`, and `oa-compositor` + `systemd-bless-boot`.
  - **Domain 0 Hardening:**
    - Zero `setuid`/`setgid` binaries (`security.wrappers = {}`, `security.sudo.enable = false`, setuid-free `run0` + `polkit` with `wheelNeedsPassword = true`).
    - `kernel.unprivileged_userns_clone = 0`.
    - `lockdown=integrity` kernel boot parameter with `CONFIG_SECURITY_LOCKDOWN_LSM=y` and signed in-tree modules (`CONFIG_MODULE_SIG_ALL=y`).
    - `NoNewPrivileges=yes` across OpenAgents services (`oa-signer`, `oa-compositor`, `oa-update`, `openagents-home-init`, `openagents-dmesg-console-off`).
    - No listening `sshd` by default (`services.openssh.enable = false`) and zero exposed TCP ports.
    - Zero secrets, private keys, or model weights inside `/nix/store`.

## Building & Verifying

```sh
# 1. Pure evaluation & Domain 0 assertion checks (fast; zero host mutation)
nix flake check ./linux/nix

# 2. Build the immutable A/B raw disk image (x86_64-linux)
nix build ./linux/nix#openagents-os-appliance-image

# 3. End-to-end QEMU/KVM + OVMF + swtpm verification:
#    builds real oa-signer/oa-compositor/oa-update + appliance image, boots first-boot
#    repart + TPM2 /home auto-unlock, executes tests/test_image_hardening.sh live inside
#    the guest, and verifies TriesLeft=3 broken Slot-B automatic rollback to Slot A
#    preserving encrypted /home with exact SHA-256 verification.
./tests/test_m5_image_ab.sh
```
