# OpenAgents OS (Linux Profile B): Immutable A/B NixOS Appliance Image Module.
# Driven declaratively from canonical `openagents.os.host.v1` JSON emitted by `core/host/host.coax`
# so end users never see, author, or evaluate Nix.
#
# Disk & Update Architecture (docs/DUAL-BOOT-AND-MIGRATION.md §4 Stage 3, docs/ISOLATION-AND-SIGNER.md §2):
#   - 512-byte GPT sectors (OVMF & bare-metal UEFI safe)
#   - 10-esp:    FAT32 EFI System Partition (systemd-boot + boot-counted UKI `+N` + locked loader.conf)
#   - 20-root-a: Read-only ext4 holding `/nix/store` (Slot A, minimized up to `rootSize`, default 8 GiB)
#   - First-boot `systemd-repart` creates:
#       - 30-root-b: Empty matching A/B root slot (`Label = "_empty"`, exact `rootSize`)
#       - 40-home:   ext4 inside TPM2-encrypted LUKS2 (`Encrypt = "tpm2"`, `Label = "openagents-home"`),
#                    auto-unlocked at boot via `systemd-cryptsetup` using `/dev/tpmrm0`
#   - `/` is an ephemeral `tmpfs`; `/nix/store` is mounted read-only; `nix.enable = false` & `system.switch.enable = false`
#   - `systemd-sysupdate` + `oa-update` + `boot-complete.target` + `systemd-bless-boot` (`TriesLeft = 3` default)
#   - Domain 0 hardening: zero setuid/setgid binaries (`security.wrappers = {}`, `security.sudo.enable = false`,
#     polkit + setuid-free `run0` with `wheelNeedsPassword = true`), `kernel.unprivileged_userns_clone = 0`,
#     `lockdown=integrity` with signed in-tree kernel modules, `NoNewPrivileges=yes` across OpenAgents units,
#     no listening `sshd`, zero secrets or model weights inside `/nix/store`.
{ config, lib, pkgs, modulesPath, ... }:

let
  cfg = config.openagentsOs.image;
  baseCfg = config.openagentsOs;
  efiArch = pkgs.stdenv.hostPlatform.efiArch;

  hostData =
    if baseCfg.hostConfig != null then baseCfg.hostConfig
    else if baseCfg.hostFile != null then builtins.fromJSON (builtins.readFile baseCfg.hostFile)
    else null;

  hasHost = hostData != null;
  primaryUser = if hasHost then (hostData.primary_user or "pilot") else "pilot";
  stateVersion = if hasHost then (hostData.state_version or "26.05") else "26.05";
  isolation = if hasHost then (hostData.isolation or { }) else { };
  diskFloorGb = isolation.disk_floor_gb or 40;
  updates = if hasHost then (hostData.updates or { }) else { };
  bootTries = updates.boot_tries or 3;

  hasSigner = cfg.packages.signer != null;
  hasCompositor = cfg.packages.compositor != null;
  hasUpdater = cfg.packages.updater != null;

  # Hardened loader.conf written onto the ESP: instant boot of highest valid version,
  # kernel cmdline editor disabled, and clean menu without firmware/auto-entry noise.
  loaderConf = pkgs.writeText "loader.conf" ''
    timeout 0
    editor no
    auto-entries no
    auto-firmware no
    console-mode keep
  '';

  # First-boot repart wrapper: since `/` is tmpfs, locate the physical disk backing
  # the mounted `/nix/store` A/B slot (vda, nvme0n1, sda, ...), ensure `/dev/tpmrm0`
  # is visible, run `systemd-repart`, and settle udev so `PARTLABEL=openagents-home`
  # is immediately available to `systemd-cryptsetup@home.service`.
  repartScript = pkgs.writeShellScript "openagents-os-repart" ''
    set -euo pipefail
    part="$(${pkgs.util-linux}/bin/findmnt -fn -o SOURCE /nix/store || true)"
    if [ -z "$part" ] || [ ! -b "$part" ]; then
      part="$(${pkgs.coreutils}/bin/readlink -f "/dev/disk/by-partlabel/openagents-os_${cfg.version}" || true)"
    fi
    if [ -z "$part" ] || [ ! -b "$part" ]; then
      echo "openagents-os-repart: unable to locate /nix/store backing block partition" >&2
      exit 76
    fi
    pkname="$(${pkgs.util-linux}/bin/lsblk -no PKNAME "$part" | ${pkgs.coreutils}/bin/head -n 1)"
    if [ -z "$pkname" ]; then
      echo "openagents-os-repart: unable to locate parent disk for $part" >&2
      exit 76
    fi
    disk="/dev/$pkname"

    # Expose backing root-slot block device at /run/systemd/volatile-root so
    # `systemd-sysupdate` (`Target.Path = "auto"`) locates the A/B disk cleanly
    # even though `/` is an ephemeral tmpfs.
    ${pkgs.coreutils}/bin/mkdir -p /run/systemd
    ${pkgs.coreutils}/bin/ln -sfn "$part" /run/systemd/volatile-root

    # Wait briefly for TPM2 resource manager device before TPM2-encrypted /home creation.
    for _ in $(${pkgs.coreutils}/bin/seq 1 50); do
      if [ -c /dev/tpmrm0 ]; then
        break
      fi
      ${pkgs.coreutils}/bin/sleep 0.1
    done

    ${config.systemd.package}/bin/systemd-repart --dry-run=no --definitions=/etc/repart.d "$disk"
    ${config.systemd.package}/bin/udevadm settle --timeout=10 || true
  '';

  # Non-networked virtio-serial test console strictly for automated QEMU/KVM harness
  # execution (NEVER enabled in production appliance builds).
  vmTestAgentScript = pkgs.writeShellScript "openagents-vm-test-agent" ''
    set -u
    export PATH="/run/current-system/sw/bin:/run/current-system/systemd/lib/systemd:${lib.makeBinPath [ pkgs.bash pkgs.coreutils pkgs.util-linux pkgs.findutils pkgs.gnugrep pkgs.gawk pkgs.iproute2 pkgs.jq pkgs.systemd pkgs.cryptsetup pkgs.tpm2-tools pkgs.e2fsprogs pkgs.procps pkgs.curl pkgs.gnupg ]}"
    port="/dev/virtio-ports/org.openagents.test"
    for _ in $(seq 1 100); do
      [ -e "$port" ] && break
      sleep 0.1
    done
    [ -e "$port" ] || exit 0
    stty -F "$port" raw -echo 2>/dev/null || true

    while true; do
      exec 3<>"$port" || { sleep 0.1; continue; }
      while IFS= read -r b64_cmd <&3; do
        [ -z "$b64_cmd" ] && continue
        if [ "$b64_cmd" = "__PING__" ]; then
          printf 'OA_TEST_PONG\n' >&3
          continue
        fi
        cmd_file="$(mktemp /tmp/oa-vm-cmd.XXXXXX)"
        out_file="$(mktemp /tmp/oa-vm-out.XXXXXX)"
        printf '%s' "$b64_cmd" | base64 -d > "$cmd_file" 2>/dev/null || true
        rc=0
        bash "$cmd_file" > "$out_file" 2>&1 || rc=$?
        {
          printf 'OA_TEST_BEGIN\n'
          base64 -w 0 "$out_file"
          printf '\nOA_TEST_END %d\n' "$rc"
        } >&3
        rm -f "$cmd_file" "$out_file"
      done
      exec 3>&- 3<&-
      sleep 0.05
    done
  '';

  setuidWrappers = lib.filterAttrs (_: w: (w.setuid or false) || (w.setgid or false)) config.security.wrappers;

  lockdownParam = if cfg.confidentialServing then "lockdown=confidentiality" else "lockdown=integrity";

  # Minimal Domain 0 hardened Linux kernel with CONFIG_SECURITY_LOCKDOWN_LSM=y,
  # CONFIG_LOCK_DOWN_KERNEL_FORCE_INTEGRITY=y (or FORCE_CONFIDENTIALITY=y when
  # `confidentialServing = true`), BPF-LSM + Yama, and signed in-tree modules
  # (CONFIG_MODULE_SIG_ALL=y). Disabling autoModules strips thousands of unneeded
  # third-party drivers from Domain 0 while keeping bare-metal NVMe/SATA/USB,
  # TPM2, dm-crypt LUKS2, ext4/vfat, KVM/VSOCK/VirtioFS, and virtio-gpu support.
  lockdownKernelPackages = pkgs.linuxKernel.packagesFor (
    pkgs.linuxPackages.kernel.override {
      autoModules = false;
      ignoreConfigErrors = true;
      structuredExtraConfig = with lib.kernel; {
        # Keep Domain 0 kernel attack surface small & build times fast
        RUST = lib.mkForce no;
        DEBUG_INFO = lib.mkForce no;
        DEBUG_INFO_NONE = lib.mkForce yes;
        DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT = lib.mkForce no;
        DEBUG_INFO_BTF = lib.mkForce no;
        SOUND = lib.mkForce no;
        WLAN = lib.mkForce no;
        BT = lib.mkForce no;
        DRM_AMDGPU = lib.mkForce no;
        DRM_NOUVEAU = lib.mkForce no;
        DRM_I915 = lib.mkForce no;
        DRM_XE = lib.mkForce no;

        # Kernel lockdown (integrity or confidentiality for OACI Tier 2) + BPF-LSM + signed modules
        SECURITY_LOCKDOWN_LSM = lib.mkForce yes;
        SECURITY_LOCKDOWN_LSM_EARLY = lib.mkForce yes;
        LOCK_DOWN_KERNEL_FORCE_INTEGRITY = lib.mkForce (if cfg.confidentialServing then no else yes);
        LOCK_DOWN_KERNEL_FORCE_CONFIDENTIALITY = lib.mkForce (if cfg.confidentialServing then yes else no);
        BPF_LSM = lib.mkForce yes;
        SECURITY_YAMA = lib.mkForce yes;
        MODULE_SIG = lib.mkForce yes;
        MODULE_SIG_ALL = lib.mkForce yes;
        MODULE_SIG_SHA512 = lib.mkForce yes;

        # TPM2 + dm-crypt LUKS2 + filesystems + GPT/UEFI
        TCG_TPM = lib.mkForce yes;
        TCG_TIS_CORE = lib.mkForce yes;
        TCG_TIS = lib.mkForce yes;
        TCG_CRB = lib.mkForce yes;
        HW_RANDOM_TPM = lib.mkForce yes;
        MD = lib.mkForce yes;
        BLK_DEV_DM = lib.mkForce yes;
        DM_CRYPT = lib.mkForce module;
        CRYPTO_USER_API_SKCIPHER = lib.mkForce yes;
        CRYPTO_XTS = lib.mkForce yes;
        CRYPTO_AES = lib.mkForce yes;
        CRYPTO_AES_NI_INTEL = lib.mkForce yes;
        CRYPTO_SHA256 = lib.mkForce yes;
        CRYPTO_SHA512 = lib.mkForce yes;
        CRYPTO_ESSIV = lib.mkForce yes;
        EXT4_FS = lib.mkForce yes;
        VFAT_FS = lib.mkForce yes;
        FAT_FS = lib.mkForce yes;
        MSDOS_FS = lib.mkForce yes;
        NLS_CODEPAGE_437 = lib.mkForce yes;
        NLS_ISO8859_1 = lib.mkForce yes;
        TMPFS = lib.mkForce yes;
        EFI_PARTITION = lib.mkForce yes;
        BLK_DEV_LOOP = lib.mkForce yes;

        # Bare-metal + QEMU/KVM storage, virtio, console, GPU, KVM, VSOCK, VirtioFS
        PCI = lib.mkForce yes;
        NVME_CORE = lib.mkForce module;
        BLK_DEV_NVME = lib.mkForce module;
        ATA = lib.mkForce yes;
        SATA_AHCI = lib.mkForce module;
        SCSI = lib.mkForce yes;
        BLK_DEV_SD = lib.mkForce yes;
        USB_SUPPORT = lib.mkForce yes;
        USB = lib.mkForce yes;
        USB_XHCI_HCD = lib.mkForce yes;
        USB_XHCI_PCI = lib.mkForce yes;
        USB_STORAGE = lib.mkForce module;
        USB_UAS = lib.mkForce module;
        VIRTIO = lib.mkForce yes;
        VIRTIO_PCI = lib.mkForce yes;
        VIRTIO_BLK = lib.mkForce yes;
        VIRTIO_SCSI = lib.mkForce module;
        VIRTIO_NET = lib.mkForce module;
        VIRTIO_CONSOLE = lib.mkForce yes;
        VIRTIO_BALLOON = lib.mkForce module;
        DRM = lib.mkForce yes;
        DRM_VIRTIO_GPU = lib.mkForce module;
        DRM_SIMPLEDRM = lib.mkForce yes;
        SYSFB_SIMPLEFB = lib.mkForce yes;
        SERIAL_8250 = lib.mkForce yes;
        SERIAL_8250_CONSOLE = lib.mkForce yes;
        KVM = lib.mkForce module;
        KVM_INTEL = lib.mkForce module;
        KVM_AMD = lib.mkForce module;
        VSOCKETS = lib.mkForce module;
        VIRTIO_VSOCKETS = lib.mkForce module;
        VHOST_VSOCK = lib.mkForce module;
        FUSE_FS = lib.mkForce module;
        VIRTIO_FS = lib.mkForce module;
      };
    }
  );
in
{
  imports = [
    ./openagents-os.nix
    "${modulesPath}/image/repart.nix"
  ];

  options.openagentsOs.image = {
    enable = lib.mkEnableOption "OpenAgents OS immutable A/B NixOS appliance image";

    version = lib.mkOption {
      type = lib.types.str;
      default = "1.0.0";
      description = "Semantic image version naming the A/B root partition label and UKI filename.";
    };

    updateUrl = lib.mkOption {
      type = lib.types.str;
      default = "https://updates.openagents.com/openagents-os/";
      description = ''
        HTTPS update feed consumed by `systemd-sysupdate` serving SHA256SUMS,
        SHA256SUMS.gpg, manifest.json, manifest.json.sig, `openagents-os_@v.efi`,
        and `openagents-os_@v.root.raw.xz`.
      '';
    };

    releaseChannel = lib.mkOption {
      type = lib.types.str;
      default = "stable";
      description = "Signed A/B release channel enforced by `oa-update` and `core/policy/release-policy.coax`.";
    };

    releasePubringFile = lib.mkOption {
      type = lib.types.nullOr lib.types.path;
      default = null;
      description = ''
        Binary OpenPGP public keyring baked read-only into `/etc/systemd/import-pubring.gpg`
        and `/etc/openagents-os/release-pubring.gpg` for `systemd-sysupdate` (`Verify=yes`).
      '';
    };

    releaseEd25519PubkeyFile = lib.mkOption {
      type = lib.types.nullOr lib.types.path;
      default = null;
      description = ''
        64-character lowercase hex RFC 8032 Ed25519 release public key baked read-only into
        `/etc/openagents-os/release-ed25519.pub.hex` for pure-Coax `oa-update` verification.
      '';
    };

    rootSize = lib.mkOption {
      type = lib.types.str;
      default = "8G";
      description = "Maximum size of each A/B root slot (`20-root-a` and first-boot `30-root-b`).";
    };

    lockdownKernel = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Enable `CONFIG_SECURITY_LOCKDOWN_LSM`, `CONFIG_LOCK_DOWN_KERNEL_FORCE_INTEGRITY`
        (or `CONFIG_LOCK_DOWN_KERNEL_FORCE_CONFIDENTIALITY` when `confidentialServing = true`),
        and signed in-tree kernel modules (`CONFIG_MODULE_SIG_ALL`) so `/sys/kernel/security/lockdown`
        genuinely enforces lockdown at runtime.
      '';
    };

    confidentialServing = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = ''
        Enable RFC-002 Tier 2 (`hardened-os`) confidential serving mode:
        `CONFIG_LOCK_DOWN_KERNEL_FORCE_CONFIDENTIALITY=y`, `lockdown=confidentiality`,
        locked `loader.conf`, zero setuid/setgid, `kernel.yama.ptrace_scope = 3`,
        `kernel.perf_event_paranoid = 3`, `kernel.kexec_load_disabled = 1`, and a dedicated
        `psionic-conf` system domain protected by BPF-LSM `ptrace`/`/proc/<pid>/mem` denial.
      '';
    };

    serialJournal = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = "Mirror systemd journal output to `/dev/ttyS0` for headless VM diagnostics.";
    };

    vmTestConsole = {
      enable = lib.mkEnableOption ''
        non-networked QEMU virtio-serial command channel (`/dev/virtio-ports/org.openagents.test`)
        for automated VM verification harnesses (must remain false on production appliance builds)
      '';
    };

    packages = {
      signer = lib.mkOption {
        type = lib.types.nullOr lib.types.package;
        default = null;
        description = "Compiled Coax `oa-signer` package providing `bin/oa-signer` and `bin/oa-signer-ctl`.";
      };

      compositor = lib.mkOption {
        type = lib.types.nullOr lib.types.package;
        default = null;
        description = "Compiled Coax `oa-compositor` package providing `bin/oa-compositor`.";
      };

      updater = lib.mkOption {
        type = lib.types.nullOr lib.types.package;
        default = null;
        description = "Compiled Coax `oa-update` package providing `bin/oa-update`.";
      };
    };
  };

  config = lib.mkIf cfg.enable {
    openagentsOs.enable = lib.mkDefault true;

    # Defense-in-depth Domain 0 & immutable appliance assertions.
    assertions = [
      {
        assertion = config.nix.enable == false;
        message = "openagentsOs.image requires nix.enable = false (immutable appliance; users never run Nix).";
      }
      {
        assertion = config.system.switch.enable == false;
        message = "openagentsOs.image requires system.switch.enable = false (updates flow via A/B systemd-sysupdate).";
      }
      {
        assertion = config.fileSystems."/".fsType == "tmpfs";
        message = "openagentsOs.image requires ephemeral tmpfs root filesystem (`/`).";
      }
      {
        assertion = builtins.elem "ro" (config.fileSystems."/nix/store".options or [ ]);
        message = "openagentsOs.image requires `/nix/store` mounted read-only (`ro`).";
      }
      {
        assertion = setuidWrappers == { };
        message = "openagentsOs.image refuses setuid/setgid binaries in Domain 0 (found: ${lib.concatStringsSep ", " (builtins.attrNames setuidWrappers)}).";
      }
      {
        assertion = config.security.sudo.enable == false && config.security.sudo.wheelNeedsPassword == true;
        message = "openagentsOs.image requires setuid-free privilege escalation (security.sudo.enable = false, security.sudo.wheelNeedsPassword = true, polkit + run0).";
      }
      {
        assertion = config.boot.kernel.sysctl."kernel.unprivileged_userns_clone" == 0
          && config.boot.kernel.sysctl."user.max_user_namespaces" == 0;
        message = "openagentsOs.image requires kernel.unprivileged_userns_clone = 0 and user.max_user_namespaces = 0.";
      }
      {
        assertion = builtins.elem lockdownParam config.boot.kernelParams;
        message = "openagentsOs.image requires `${lockdownParam}` kernel boot parameter.";
      }
      {
        assertion = (!cfg.confidentialServing) || (
          cfg.lockdownKernel
          && builtins.elem "lockdown=confidentiality" config.boot.kernelParams
          && !(builtins.elem "lockdown=integrity" config.boot.kernelParams)
          && config.boot.loader.systemd-boot.editor == false
          && config.boot.loader.timeout == 0
          && setuidWrappers == { }
          && config.boot.kernel.sysctl."kernel.yama.ptrace_scope" == 3
        );
        message = "openagentsOs.image.confidentialServing requires lockdownKernel=true, `lockdown=confidentiality`, locked loader.conf (editor=false, timeout=0), zero setuid/setgid, and kernel.yama.ptrace_scope = 3.";
      }
      {
        assertion = config.services.openssh.enable == false;
        message = "openagentsOs.image refuses listening sshd by default (services.openssh.enable must be false).";
      }
      {
        assertion = config.systemd.services.oa-signer.serviceConfig.NoNewPrivileges or false;
        message = "openagentsOs.image requires NoNewPrivileges=yes on oa-signer.service.";
      }
      {
        assertion = config.systemd.services.oa-compositor.serviceConfig.NoNewPrivileges or false;
        message = "openagentsOs.image requires NoNewPrivileges=yes on oa-compositor.service.";
      }
      {
        assertion = config.systemd.services.oa-update.serviceConfig.NoNewPrivileges or false;
        message = "openagentsOs.image requires NoNewPrivileges=yes on oa-update.service.";
      }
      {
        assertion = config.image.repart.sectorSize == 512;
        message = "openagentsOs.image requires 512-byte GPT sectors for OVMF and bare-metal UEFI safety.";
      }
      {
        assertion = (config.systemd.sysupdate.transfers."10-uki".Transfer.Verify or "no") == "yes"
          && (config.systemd.sysupdate.transfers."20-root".Transfer.Verify or "no") == "yes";
        message = "openagentsOs.image requires Verify=yes on all systemd-sysupdate transfers (fail-closed cryptographic verification).";
      }
      {
        assertion = (config.systemd.sysupdate.transfers."10-uki".Transfer.ProtectVersion or "") == "%A"
          && (config.systemd.sysupdate.transfers."20-root".Transfer.ProtectVersion or "") == "%A";
        message = "openagentsOs.image requires ProtectVersion=%A on all systemd-sysupdate transfers to protect the active booted slot.";
      }
    ];

    # Image identity & versioning consumed by UKI (.osrel) and systemd-sysupdate.
    system.stateVersion = lib.mkDefault stateVersion;
    system.nixos.distroId = lib.mkDefault "openagents-os";
    system.nixos.distroName = lib.mkDefault "OpenAgents OS";
    system.image.id = "openagents-os";
    system.image.version = cfg.version;

    # Immutable appliance: zero Nix toolchain or on-host system switching.
    nix.enable = false;
    nix.settings.sandbox = false;
    system.switch.enable = false;

    # Lean closure & fast boot (< 15 s target).
    documentation.enable = lib.mkDefault false;
    documentation.nixos.enable = lib.mkDefault false;
    services.xserver.enable = lib.mkDefault false;
    services.journald.console = lib.mkIf cfg.serialJournal "/dev/ttyS0";
    systemd.services.systemd-udev-settle.enable = false;
    systemd.network.wait-online.enable = false;
    networking.useDHCP = lib.mkDefault false;

    # Domain 0 network surface: zero listening sshd, zero default exposed TCP ports.
    services.openssh.enable = lib.mkForce false;
    networking.firewall.allowedTCPPorts = lib.mkForce [ ];

    # Domain 0 privilege model:
    #   - Zero setuid/setgid binaries anywhere on root (`security.wrappers = {}`).
    #   - Password-authenticated wheel escalation via setuid-free `run0` + `polkit`
    #     (polkit default adminIdentities = ["unix-group:wheel"] requires password;
    #     `security.sudo.wheelNeedsPassword = true` retained and asserted).
    security.sudo.enable = false;
    security.sudo.wheelNeedsPassword = true;
    security.polkit.enable = true;
    security.wrappers = lib.mkForce { };
    services.dbus.implementation = "broker";

    # TPM2 subsystem: `/dev/tpmrm0` owned `root:tss` (0660) for `oa-signer` & cryptsetup.
    security.tpm2 = {
      enable = true;
      tctiEnvironment.enable = true;
    };

    # Kernel hardening: lockdown LSM (integrity or confidentiality) + signed in-tree modules + restricted userns.
    boot.kernelPackages = lib.mkIf cfg.lockdownKernel (lib.mkDefault lockdownKernelPackages);

    boot.kernelParams = [
      lockdownParam
      "console=tty1"
      "console=ttyS0,115200"
    ] ++ lib.optionals cfg.confidentialServing [
      "lsm=landlock,lockdown,yama,integrity,bpf"
    ];

    security.allowUserNamespaces = false;
    boot.kernel.sysctl = {
      "kernel.unprivileged_userns_clone" = lib.mkForce 0;
      "user.max_user_namespaces" = lib.mkForce 0;
      "kernel.dmesg_restrict" = lib.mkOverride 900 1;
      "kernel.kptr_restrict" = lib.mkOverride 900 2;
      "fs.protected_hardlinks" = lib.mkOverride 900 1;
      "fs.protected_symlinks" = lib.mkOverride 900 1;
      "fs.suid_dumpable" = lib.mkOverride 900 0;
    } // lib.optionalAttrs cfg.confidentialServing {
      "kernel.yama.ptrace_scope" = lib.mkForce 3;
      "kernel.perf_event_paranoid" = lib.mkForce 3;
      "kernel.kexec_load_disabled" = lib.mkForce 1;
    };

    # Bootloader & initrd: systemd-boot + UKI with boot counting (`+3` from host JSON).
    boot.loader.grub.enable = false;
    boot.loader.systemd-boot.enable = lib.mkForce false;
    boot.loader.systemd-boot.editor = false;
    boot.loader.timeout = 0;

    boot.uki = {
      name = "openagents-os";
      version = cfg.version;
      tries = bootTries;
    };

    boot.initrd.systemd.enable = true;
    boot.initrd.compressor = "zstd";
    boot.initrd.compressorArgs = [ "-3" ];
    boot.initrd.supportedFilesystems = [ "ext4" ];
    boot.initrd.includeDefaultModules = false;
    boot.initrd.kernelModules = [
      "dm_crypt"
    ];
    boot.initrd.availableKernelModules = [
      "tpm_tis"
      "tpm_crb"
      "nvme"
      "ahci"
      "xhci_pci"
      "usb_storage"
      "uas"
      "sd_mod"
      "virtio_pci"
      "virtio_blk"
      "virtio_scsi"
      "virtio_gpu"
      "virtio_console"
      "aesni_intel"
      "xts"
      "sha256"
      "ext4"
      "vfat"
      "nls_cp437"
      "nls_iso8859_1"
    ];
    boot.kernelModules = lib.optionals cfg.vmTestConsole.enable [ "virtio_console" "virtio_net" ];

    # Ephemeral tmpfs `/`, read-only `/nix/store` A/B slot, ESP at `/boot`, and TPM2-LUKS `/home`.
    fileSystems."/" = {
      device = "none";
      fsType = "tmpfs";
      options = [ "mode=0755" "size=2G" ];
    };

    fileSystems."/nix/store" = {
      device = "/dev/disk/by-partlabel/openagents-os_${cfg.version}";
      fsType = "ext4";
      options = [ "ro" ];
      neededForBoot = true;
    };

    fileSystems."/boot" = {
      device = "/dev/disk/by-partlabel/OA-ESP";
      fsType = "vfat";
      neededForBoot = false;
      options = [ "umask=0077" "nofail" "x-systemd.device-timeout=15s" ];
    };

    fileSystems."/home" = {
      device = "/dev/mapper/home";
      fsType = "ext4";
      neededForBoot = false;
      options = [
        "x-systemd.device-timeout=30s"
        "x-systemd.requires=systemd-cryptsetup@home.service"
        "x-systemd.after=systemd-cryptsetup@home.service"
      ];
    };

    # Raw GPT disk image layout built via `image.repart` (512-byte sectors).
    image.repart = {
      name = "openagents-os";
      sectorSize = 512;
      partitions = {
        "10-esp" = {
          contents = {
            "/EFI/BOOT/BOOT${lib.toUpper efiArch}.EFI".source =
              "${pkgs.systemd}/lib/systemd/boot/efi/systemd-boot${efiArch}.efi";
            "/EFI/Linux/${config.system.boot.loader.ukiFile}".source =
              "${config.system.build.uki}/${config.system.boot.loader.ukiFile}";
            "/loader/loader.conf".source = loaderConf;
          };
          repartConfig = {
            Type = "esp";
            Format = "vfat";
            Label = "OA-ESP";
            SizeMinBytes = "256M";
          };
        };

        "20-root-a" = {
          storePaths = [ config.system.build.toplevel ];
          nixStorePrefix = "/";
          repartConfig = {
            Type = "root";
            Format = "ext4";
            Label = "openagents-os_${cfg.version}";
            Minimize = "guess";
            SizeMaxBytes = cfg.rootSize;
          };
        };
      };
    };

    # First-boot `systemd-repart`: reserves matching empty Slot B (`30-root-b`) and
    # creates TPM2-encrypted LUKS2 `/home` (`40-home`) before cryptsetup runs.
    systemd.repart = {
      enable = true;
      partitions = {
        "10-esp" = {
          Type = "esp";
        };
        "20-root-a" = {
          Type = "root";
          SizeMaxBytes = cfg.rootSize;
        };
        "30-root-b" = {
          Type = "root";
          Label = "_empty";
          SizeMinBytes = cfg.rootSize;
          SizeMaxBytes = cfg.rootSize;
        };
        "40-home" = {
          Type = "home";
          Label = "openagents-home";
          Format = "ext4";
          Encrypt = "tpm2";
          SizeMinBytes = "256M";
        };
      };
    };

    systemd.services.systemd-repart = {
      after = [ "systemd-udevd.service" "systemd-udev-trigger.service" ];
      before = [ "cryptsetup-pre.target" "local-fs-pre.target" ];
      path = [ pkgs.e2fsprogs pkgs.util-linux pkgs.coreutils ];
      serviceConfig.ExecStart = lib.mkForce [ "" "${repartScript}" ];
    };

    # Atomic A/B OS image updates via `systemd-sysupdate` with cryptographic GPG verification
    # (`Verify=yes`), active-slot protection (`ProtectVersion=%A`), and boot-counted UKIs (`TriesLeft = 3`).
    systemd.sysupdate = {
      enable = true;
      transfers = {
        "10-uki" = {
          Transfer = {
            ProtectVersion = "%A";
            Verify = "yes";
          };
          Source = {
            Type = "url-file";
            Path = cfg.updateUrl;
            MatchPattern = "openagents-os_@v.efi";
          };
          Target = {
            Type = "regular-file";
            Path = "/EFI/Linux";
            PathRelativeTo = "esp";
            MatchPattern = "openagents-os_@v+@l-@d.efi openagents-os_@v+@l.efi openagents-os_@v.efi";
            Mode = "0644";
            TriesLeft = bootTries;
            TriesDone = 0;
            InstancesMax = 2;
          };
        };
        "20-root" = {
          Transfer = {
            ProtectVersion = "%A";
            Verify = "yes";
          };
          Source = {
            Type = "url-file";
            Path = cfg.updateUrl;
            MatchPattern = "openagents-os_@v.root.raw.xz";
          };
          Target = {
            Type = "partition";
            Path = "auto";
            MatchPattern = "openagents-os_@v";
            MatchPartitionType = "root";
            ReadOnly = 1;
            InstancesMax = 2;
          };
        };
      };
    };

    systemd.services.systemd-sysupdate.path = [ pkgs.gnupg ];

    # Read-only crypttab, release channel identity, and cryptographic verification keyrings.
    environment.etc =
      {
        "crypttab".text = ''
          home PARTLABEL=openagents-home - tpm2-device=auto,x-systemd.device-timeout=30s
        '';
        "openagents-os/release-version".text = "${cfg.version}\n";
        "openagents-os/release-channel".text = "${cfg.releaseChannel}\n";
      }
      // lib.optionalAttrs (cfg.releasePubringFile != null) {
        "systemd/import-pubring.gpg".source = cfg.releasePubringFile;
        "openagents-os/release-pubring.gpg".source = cfg.releasePubringFile;
      }
      // lib.optionalAttrs (cfg.releaseEd25519PubkeyFile != null) {
        "openagents-os/release-ed25519.pub.hex".source = cfg.releaseEd25519PubkeyFile;
      }
      // lib.optionalAttrs cfg.confidentialServing {
        "openagents-os/confidential-serving.json".text = builtins.toJSON {
          schema = "openagents.os.confidential-serving.v1";
          at_level = "hardened-os";
          lockdown = "confidentiality";
          lsm_domain = "psionic_conf";
          ptrace_scope = 3;
          hw_psk_op = "oaci_hw_psk";
          hw_psk_label = "openagents.oaci.psk.v1";
          zero_setuid = true;
          loader_editor = false;
        };
      };

    # Dedicated unprivileged custody UID for `oa-signer` (Invariant 9).
    users.users.oa-signer = {
      isSystemUser = true;
      group = "oa-signer";
      extraGroups = [ "tss" ];
      description = "OpenAgents OS isolated TPM2 key & wallet custody daemon";
    };
    users.groups.oa-signer = { };

    users.users.psionic-conf = lib.mkIf cfg.confidentialServing {
      isSystemUser = true;
      group = "psionic-conf";
      extraGroups = [ "oa-signer" "render" "video" ];
      description = "OpenAgents OS Tier 2 confidential inference serving domain (OACI v1)";
    };
    users.groups.psionic-conf = lib.mkIf cfg.confidentialServing { };

    users.users.${primaryUser} = {
      extraGroups = [ "wheel" "kvm" "video" "render" "input" ];
    };

    # Essential appliance runtime utilities + optional compiled Coax daemons (zero secrets/weights).
    environment.systemPackages =
      [
        pkgs.cryptsetup
        pkgs.curl
        pkgs.e2fsprogs
        pkgs.findutils
        pkgs.gnupg
        pkgs.iproute2
        pkgs.jq
        pkgs.tpm2-tools
        pkgs.util-linux
      ]
      ++ lib.optional hasSigner cfg.packages.signer
      ++ lib.optional hasCompositor cfg.packages.compositor
      ++ lib.optional hasUpdater cfg.packages.updater;

    # Initialize encrypted `/home` layout after `home.mount` and before daemons/sessions.
    systemd.services.openagents-home-init = {
      description = "OpenAgents OS: initialize user and isolated signer directories on TPM2-encrypted /home";
      after = [ "home.mount" ];
      requires = [ "home.mount" ];
      before = [ "oa-signer.service" "oa-compositor.service" "getty@tty1.service" "boot-complete.target" ];
      wantedBy = [ "multi-user.target" ];
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        NoNewPrivileges = true;
        ProtectKernelModules = true;
        RestrictSUIDSGID = true;
        LockPersonality = true;
      };
      script = ''
        ${pkgs.coreutils}/bin/install -d -m 0700 -o ${lib.escapeShellArg primaryUser} -g users /home/${lib.escapeShellArg primaryUser}
        ${pkgs.coreutils}/bin/install -d -m 0755 -o ${lib.escapeShellArg primaryUser} -g users /home/openagents
        ${pkgs.coreutils}/bin/install -d -m 0700 -o oa-signer -g oa-signer /home/.oa-signer
        ${pkgs.coreutils}/bin/install -d -m 0750 -o root -g root /home/.oa-update
      '';
    };

    # Hardening drop-in on dmesg console-off unit inherited from `openagents-os.nix`.
    systemd.services.openagents-dmesg-console-off.serviceConfig = {
      NoNewPrivileges = true;
      ProtectKernelModules = true;
      RestrictSUIDSGID = true;
      LockPersonality = true;
    };

    # Isolated TPM2 key & wallet custody daemon (`linux/signer/oa-signer.coax`).
    systemd.services.oa-signer = {
      description = "OpenAgents OS: TPM2-sealed key & wallet custody daemon (oa-signer)";
      after = [ "home.mount" "openagents-home-init.service" "tpm2-udev-trigger.service" ];
      requires = [ "home.mount" "openagents-home-init.service" ];
      before = [ "boot-complete.target" ];
      wantedBy = [ "multi-user.target" ];
      path = [ pkgs.tpm2-tools pkgs.coreutils ];
      environment = {
        TPM2TOOLS_TCTI = "device:/dev/tpmrm0";
      };
      unitConfig = lib.optionalAttrs (!hasSigner) {
        ConditionPathExists = "/run/current-system/sw/bin/oa-signer";
      };
      serviceConfig = {
        Type = "simple";
        User = "oa-signer";
        Group = "oa-signer";
        SupplementaryGroups = [ "tss" ];
        RuntimeDirectory = "oa-signer";
        RuntimeDirectoryMode = "0755";
        NoNewPrivileges = true;
        ProtectSystem = "strict";
        ProtectKernelTunables = true;
        ProtectKernelModules = true;
        ProtectControlGroups = true;
        PrivateTmp = true;
        RestrictSUIDSGID = true;
        LockPersonality = true;
        ReadWritePaths = [ "/home/.oa-signer" ];
        Restart = "on-failure";
        RestartSec = 1;
        ExecStart =
          if hasSigner then
            "${cfg.packages.signer}/bin/oa-signer --socket /run/oa-signer/oa-signer.sock --state-dir /home/.oa-signer --socket-mode 0660 --tpm-dev /dev/tpmrm0 --require-tpm"
          else
            "/run/current-system/sw/bin/oa-signer --socket /run/oa-signer/oa-signer.sock --state-dir /home/.oa-signer --socket-mode 0660 --tpm-dev /dev/tpmrm0 --require-tpm";
      } // lib.optionalAttrs hasSigner {
        ExecStartPost = pkgs.writeShellScript "oa-signer-wait-ready" ''
          for _ in $(${pkgs.coreutils}/bin/seq 1 100); do
            [ -S /run/oa-signer/oa-signer.sock ] && exit 0
            ${pkgs.coreutils}/bin/sleep 0.1
          done
          echo "oa-signer: control socket did not appear within 10s" >&2
          exit 1
        '';
      };
    };

    # Zero-copy Wayland/Vulkan/DMABUF compositor (`linux/compositor/oa-compositor.coax`),
    # ready for both bare-metal multi-card DRM/KMS and headless/virtio-gpu VMs.
    systemd.services.oa-compositor = {
      description = "OpenAgents OS: Zero-copy Wayland/Vulkan/DMABUF compositor (oa-compositor)";
      after = [ "home.mount" "openagents-home-init.service" "systemd-udevd.service" ];
      requires = [ "home.mount" "openagents-home-init.service" ];
      before = [ "boot-complete.target" ];
      wantedBy = [ "multi-user.target" ];
      unitConfig = lib.optionalAttrs (!hasCompositor) {
        ConditionPathExists = "/run/current-system/sw/bin/oa-compositor";
      };
      serviceConfig = {
        Type = "simple";
        User = primaryUser;
        Group = "users";
        SupplementaryGroups = [ "video" "render" "input" ];
        RuntimeDirectory = "oa-compositor";
        RuntimeDirectoryMode = "0755";
        NoNewPrivileges = true;
        ProtectSystem = "strict";
        ProtectKernelTunables = true;
        ProtectKernelModules = true;
        ProtectControlGroups = true;
        PrivateTmp = true;
        RestrictSUIDSGID = true;
        LockPersonality = true;
        Restart = "on-failure";
        RestartSec = 1;
        ExecStart =
          if hasCompositor then
            "${cfg.packages.compositor}/bin/oa-compositor --socket /run/oa-compositor/wayland-0 --desk-socket /run/oa-compositor/oa-desk-control.sock --screens-file /etc/openagents-os/screens.json"
          else
            "/run/current-system/sw/bin/oa-compositor --socket /run/oa-compositor/wayland-0 --desk-socket /run/oa-compositor/oa-desk-control.sock --screens-file /etc/openagents-os/screens.json";
      } // lib.optionalAttrs hasCompositor {
        ExecStartPost = pkgs.writeShellScript "oa-compositor-wait-ready" ''
          for _ in $(${pkgs.coreutils}/bin/seq 1 100); do
            [ -S /run/oa-compositor/wayland-0 ] && [ -S /run/oa-compositor/oa-desk-control.sock ] && exit 0
            ${pkgs.coreutils}/bin/sleep 0.1
          done
          echo "oa-compositor: Wayland / desk-control sockets did not appear within 10s" >&2
          exit 1
        '';
      };
    };

    # Transactional Coax self-update verifier wired with `core/policy/update-policy.coax`
    # and `core/policy/release-policy.coax` alongside `systemd-sysupdate` A/B OS transfers.
    systemd.services.oa-update = {
      description = "OpenAgents OS: transactional self-update daemon (oa-update)";
      after = [ "home.mount" "openagents-home-init.service" ];
      requires = [ "home.mount" "openagents-home-init.service" ];
      path = [ pkgs.curl pkgs.gnupg pkgs.util-linux config.systemd.package ];
      unitConfig = {
        ConditionPathExists = "/home/.oa-update/programs";
      };
      serviceConfig = {
        Type = "oneshot";
        NoNewPrivileges = true;
        ProtectSystem = "strict";
        ProtectKernelTunables = true;
        ProtectKernelModules = true;
        ProtectControlGroups = true;
        PrivateTmp = true;
        RestrictSUIDSGID = true;
        LockPersonality = true;
        ReadWritePaths = [ "/home/.oa-update" ];
        ExecStart =
          if hasUpdater then
            "${cfg.packages.updater}/bin/oa-update --state /home/.oa-update --floor-gb ${toString diskFloorGb}"
          else
            "/run/current-system/sw/bin/oa-update --state /home/.oa-update --floor-gb ${toString diskFloorGb}";
      };
    };

    systemd.timers.oa-update = {
      description = "OpenAgents OS: periodic transactional update check";
      wantedBy = [ "timers.target" ];
      timerConfig = {
        OnBootSec = "10m";
        OnUnitActiveSec = "6h";
        Persistent = false;
      };
    };

    # Automatic Boot Assessment: `systemd-bless-boot.service` only blesses the booted
    # UKI entry (`+2-1` -> uncounted) once `/home` is TPM2-unlocked and `oa-signer`
    # + `oa-compositor` have come up cleanly.
    systemd.targets.boot-complete = {
      wantedBy = [ "multi-user.target" ];
      after =
        [ "local-fs.target" "home.mount" "openagents-home-init.service" ]
        ++ lib.optional hasSigner "oa-signer.service"
        ++ lib.optional hasCompositor "oa-compositor.service";
      requires =
        [ "home.mount" "openagents-home-init.service" ]
        ++ lib.optional hasSigner "oa-signer.service"
        ++ lib.optional hasCompositor "oa-compositor.service";
    };

    # Non-networked virtio-serial command runner ONLY for automated QEMU/KVM test images.
    systemd.services.openagents-vm-test-agent = lib.mkIf cfg.vmTestConsole.enable {
      description = "OpenAgents OS: QEMU virtio-serial test runner (test image only)";
      after = [ "multi-user.target" "boot-complete.target" ];
      wantedBy = [ "multi-user.target" ];
      serviceConfig = {
        Type = "simple";
        ExecStart = "${vmTestAgentScript}";
        Restart = "on-failure";
        RestartSec = 1;
      };
    };
  };
}
