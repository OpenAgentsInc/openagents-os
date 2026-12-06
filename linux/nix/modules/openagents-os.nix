# OpenAgents OS: Core Linux (Profile B) NixOS adapter module.
# Consumes canonical `openagents.os.host.v1` JSON emitted by `core/host/host.coax`,
# enforces defense-in-depth NixOS assertions, materializes typed capability grants
# under `/etc/openagents-os/{host,power,isolation,screens,updates}.json`, applies
# baseline hardening defaults, and supports zero-repartition dual-boot via
# `openagentsOs.dualBootSpecialisation.enable = true` (`specialisation.openagents-os`).
{ config, lib, pkgs, ... }:

let
  cfg = config.openagentsOs;
  hostData =
    if cfg.hostConfig != null then cfg.hostConfig
    else if cfg.hostFile != null then builtins.fromJSON (builtins.readFile cfg.hostFile)
    else null;

  # When dualBootSpecialisation is enabled on the parent system, OpenAgents OS is
  # wrapped strictly inside `specialisation.openagents-os.configuration` so the
  # existing NixOS workstation default boot entry remains untouched.
  activeDirect = cfg.enable && (!cfg.dualBootSpecialisation.enable || cfg.internal.inSpecialisation);
  activeSpecialisation = cfg.dualBootSpecialisation.enable && !cfg.internal.inSpecialisation;

  hasHost = hostData != null;
  schema = if hasHost then (hostData.schema or "") else "";
  profile = if hasHost then (hostData.profile or "") else "";
  hostname = if hasHost then (hostData.hostname or "") else "";
  primaryUser = if hasHost then (hostData.primary_user or "") else "";
  stateVersion = if hasHost then (hostData.state_version or "26.05") else "26.05";

  screens = if hasHost then (hostData.screens or [ ]) else [ ];
  screenNames = map (s: s.name or "") screens;
  screenRotationsValid =
    builtins.all (s: builtins.elem (s.rotation or (-1)) [ 0 90 180 270 ]) screens;
  screenGeometryValid =
    builtins.all (s: (s.width or 0) > 0 && (s.height or 0) > 0 && (s.refresh_hz or 0) > 0 && (s.name or "") != "") screens;
  screenCount = builtins.length screens;
  screenCountValid =
    if profile == "workstation" then screenCount >= 1 && screenCount <= 8
    else if profile == "build-host" then screenCount >= 0 && screenCount <= 8
    else false;

  power = if hasHost then (hostData.power or { }) else { };
  cpuRaplWatts = power.cpu_rapl_watts or 0;
  cpuMaxPerfPct = power.cpu_max_perf_pct or 0;
  gpuServingPct = power.gpu_serving_pct or 0;

  isolation = if hasHost then (hostData.isolation or { }) else { };
  diskFloorGb = isolation.disk_floor_gb or 0;
  vmRamGb = isolation.vm_ram_gb or 0;
  vmCpus = isolation.vm_cpus or 0;
  maxVms = isolation.max_vms or 0;
  tasksMax = isolation.tasks_max or 0;
  memoryMaxGb = isolation.memory_max_gb or 0;
  vsockRpcPort = isolation.vsock_rpc_port or 0;
  vsockEgressPort = isolation.vsock_egress_port or 0;

  security = if hasHost then (hostData.security or { }) else { };
  wheelNeedsPassword = security.wheel_needs_password or false;
  gitSafeWildcard = security.git_safe_wildcard or true;
  controlPort = security.control_port or 0;
  controlBind = security.control_bind or "";
  allowedTcpPorts = security.allowed_tcp_ports or [ ];
  allowedPortsInRange = builtins.all (p: p >= 1 && p <= 65535) allowedTcpPorts;
  allowedPortsUnique = builtins.length allowedTcpPorts == builtins.length (lib.unique allowedTcpPorts);

  updates = if hasHost then (hostData.updates or { }) else { };
  bootTries = updates.boot_tries or 0;

  usernsClone =
    if cfg.hardening.unprivilegedUsernsClone != null
    then cfg.hardening.unprivilegedUsernsClone
    else (security.unprivileged_userns_clone or false);

  dmesgConsoleOff =
    if cfg.hardening.dmesgConsoleOff != null
    then cfg.hardening.dmesgConsoleOff
    else (security.dmesg_console_off or true);

  hostGrant = {
    schema = schema;
    hostname = hostname;
    profile = profile;
    primary_user = primaryUser;
    state_version = stateVersion;
    security = {
      wheel_needs_password = wheelNeedsPassword;
      git_safe_wildcard = gitSafeWildcard;
      control_port = controlPort;
      control_bind = controlBind;
      unprivileged_userns_clone = usernsClone;
      dmesg_console_off = dmesgConsoleOff;
      allowed_tcp_ports = allowedTcpPorts;
    };
  };

  powerGrant = {
    schema = "openagents.os.power.v1";
    hostname = hostname;
    cpu_rapl_watts = cpuRaplWatts;
    cpu_max_perf_pct = cpuMaxPerfPct;
    gpu_serving_pct = gpuServingPct;
    pylon_enabled = power.pylon_enabled or false;
    pylon_idle_s = power.pylon_idle_s or 600;
    pylon_rest_s = power.pylon_rest_s or 300;
  };

  isolationGrant = {
    schema = "openagents.os.isolation.v1";
    hostname = hostname;
    disk_floor_gb = diskFloorGb;
    vm_ram_gb = vmRamGb;
    vm_cpus = vmCpus;
    max_vms = maxVms;
    tasks_max = tasksMax;
    memory_max_gb = memoryMaxGb;
    vsock_rpc_port = vsockRpcPort;
    vsock_egress_port = vsockEgressPort;
  };

  screensGrant = {
    schema = "openagents.os.screens.v1";
    hostname = hostname;
    profile = profile;
    screens = screens;
  };

  updatesGrant = {
    schema = "openagents.os.updates.v1";
    hostname = hostname;
    channel = updates.channel or "stable";
    boot_tries = bootTries;
    auto_reboot = updates.auto_reboot or false;
    dual_boot_specialisation = updates.dual_boot_specialisation or cfg.dualBootSpecialisation.enable;
  };

  svc = cfg.services;
  svcPkg = svc.package;
  anyServiceEnabled =
    svc.signer.enable
    || svc.cpuLimits.enable
    || svc.gpuLimits.enable
    || svc.updater.enable
    || svc.schedExt.enable
    || svc.lsm.enable
    || svc.vmm.enable
    || svc.desktop.enable;

  footConfigText = ''
    [main]
    font=Cascadia Code:size=11
    pad=8x8

    [colors-dark]
    background=0a0a0a
    foreground=ffffff
    regular0=1a1a1a
    regular1=f87171
    regular2=34d399
    regular3=fbbf24
    regular4=60a5fa
    regular5=c084fc
    regular6=2dd4bf
    regular7=c8c8c8
    bright0=4a4a4a
    bright1=fca5a5
    bright2=6ee7b7
    bright3=fcd34d
    bright4=93c5fd
    bright5=d8b4fe
    bright6=5eead4
    bright7=ffffff
  '';

  signerStartScript = pkgs.writeShellScript "oa-signer-start" ''
    set -euo pipefail
    host_uid="$(${pkgs.coreutils}/bin/id -u ${lib.escapeShellArg primaryUser})"
    exec ${svcPkg}/bin/oa-signer \
      --socket /run/openagents-os/signer.sock \
      --state-dir /var/lib/openagents-os/signer \
      --socket-mode 0660 \
      --host-uid "$host_uid" \
      --per-tx-cap ${toString svc.signer.perTxCapCents} \
      --daily-cap ${toString svc.signer.dailyCapCents} \
      --tpm-dev ${lib.escapeShellArg svc.signer.tpmDevice} \
      ${lib.optionalString svc.signer.requireTpm "--require-tpm"}
  '';

  nvidiaBinPkgs =
    lib.optionals (builtins.elem "nvidia" (config.services.xserver.videoDrivers or [ ])) [
      config.hardware.nvidia.package.bin
    ];
in
{
  options.openagentsOs = {
    enable = lib.mkEnableOption "OpenAgents OS (Linux Profile B)";

    hostFile = lib.mkOption {
      type = lib.types.nullOr lib.types.path;
      default = null;
      description = ''
        Path to an `openagents.os.host.v1` JSON file produced by `core/host/host.coax`.
      '';
    };

    hostConfig = lib.mkOption {
      type = lib.types.nullOr (lib.types.attrsOf lib.types.anything);
      default = null;
      description = ''
        Parsed `openagents.os.host.v1` attribute set. Overrides `hostFile` when non-null.
      '';
    };

    dualBootSpecialisation = {
      enable = lib.mkEnableOption "OpenAgents OS dual-boot NixOS specialisation (`specialisation.openagents-os`)";

      inheritParentConfig = lib.mkOption {
        type = lib.types.bool;
        default = true;
        description = ''
          Whether `specialisation.openagents-os` inherits the existing workstation's
          base NixOS configuration (zero repartitioning; shares `/nix/store` and `/home`).
        '';
      };

      label = lib.mkOption {
        type = lib.types.str;
        default = "OpenAgents OS (Linux)";
        description = "Human-readable label recorded for the dual-boot specialisation.";
      };
    };

    hardening = {
      unprivilegedUsernsClone = lib.mkOption {
        type = lib.types.nullOr lib.types.bool;
        default = null;
        description = ''
          Override `kernel.unprivileged_userns_clone` (defaults to the host JSON's
          `security.unprivileged_userns_clone`, which defaults to `false` -> `0`).
        '';
      };

      dmesgConsoleOff = lib.mkOption {
        type = lib.types.nullOr lib.types.bool;
        default = null;
        description = ''
          Override `dmesg --console-off` at boot (defaults to the host JSON's
          `security.dmesg_console_off`, which defaults to `true`).
        '';
      };
    };

    services = {
      package = lib.mkOption {
        type = lib.types.nullOr lib.types.package;
        default = null;
        description = ''
          Compiled OpenAgents OS workstation bundle package providing `bin/oa-*`
          and `share/openagents-os/{compositor-us.xkb,oa_sched_ext.bpf.o,oa_lsm.bpf.o,lsm-policy.kv}`.
        '';
      };

      signer = {
        enable = lib.mkEnableOption "oa-signer hardware TPM2 custody daemon";

        tpmDevice = lib.mkOption {
          type = lib.types.str;
          default = "/dev/tpmrm0";
          description = "Kernel TPM2 resource manager device node used by oa-signer.";
        };

        requireTpm = lib.mkOption {
          type = lib.types.bool;
          default = true;
          description = "Fail closed if no working TPM2 hardware device is present.";
        };

        perTxCapCents = lib.mkOption {
          type = lib.types.int;
          default = 500;
          description = "Autonomous per-transaction USD credit cap in whole cents.";
        };

        dailyCapCents = lib.mkOption {
          type = lib.types.int;
          default = 2000;
          description = "Autonomous daily USD credit cap in whole cents.";
        };
      };

      cpuLimits = {
        enable = lib.mkEnableOption "oa-cpu-limits RAPL/pstate ceiling service";
      };

      gpuLimits = {
        enable = lib.mkEnableOption "oa-gpu-limits NVIDIA power ceiling service";
      };

      updater = {
        enable = lib.mkEnableOption "oa-update transactional self-update service and timer";
      };

      schedExt = {
        enable = lib.mkEnableOption "oa-sched-ext persistent Coax --bpf frame-deadline scheduler daemon";
      };

      lsm = {
        enable = lib.mkEnableOption "oa-lsm persistent Coax --bpf domain enforcement LSM daemon";
      };

      vmm = {
        enable = lib.mkEnableOption "OpenAgents OS microVM runtime (oa-vmm, oa-egress-proxy, oa-vsockd, qemu_kvm)";
      };

      desktop = {
        enable = lib.mkEnableOption "OpenAgents OS daily-driver tty1 oa-compositor desktop session and media daemons";

        terminal = lib.mkOption {
          type = lib.types.str;
          default = "foot --config=/etc/openagents-os/foot.ini";
          description = "Terminal command launched by Super+Return and default tty1 autostart.";
        };

        browser = lib.mkOption {
          type = lib.types.str;
          default = "google-chrome-stable";
          description = "Browser command launched by Super+B.";
        };

        autostart = lib.mkOption {
          type = lib.types.nullOr lib.types.str;
          default = null;
          description = "Optional command passed via OA_AUTOSTART on tty1 session start (defaults to terminal).";
        };

        xwayland = lib.mkOption {
          type = lib.types.bool;
          default = true;
          description = "Enable rootless Xwayland (-wm) support inside oa-compositor.";
        };
      };
    };

    internal.inSpecialisation = lib.mkOption {
      type = lib.types.bool;
      default = false;
      internal = true;
      description = "Internal guard preventing recursive specialisation wrapping.";
    };
  };

  config = lib.mkMerge [
    (lib.mkIf activeSpecialisation {
      assertions = [
        {
          assertion = hasHost;
          message = "openagentsOs.dualBootSpecialisation requires openagentsOs.hostFile or openagentsOs.hostConfig.";
        }
        {
          assertion = schema == "openagents.os.host.v1";
          message = "openagentsOs.dualBootSpecialisation expected schema \"openagents.os.host.v1\", got \"${schema}\".";
        }
      ];

      # Zero-repartition dual-boot specialisation (docs/DUAL-BOOT-AND-MIGRATION.md Tier 1):
      # Existing workstation remains the default systemd-boot entry; OpenAgents OS appears
      # as `nixos-generation-N-specialisation-openagents-os.conf`.
      specialisation.openagents-os = {
        inheritParentConfig = cfg.dualBootSpecialisation.inheritParentConfig;
        configuration = {
          system.nixos.tags = [ "openagents-os" ];
          openagentsOs.enable = lib.mkForce true;
          openagentsOs.dualBootSpecialisation.enable = lib.mkForce false;
          openagentsOs.internal.inSpecialisation = lib.mkForce true;
          openagentsOs.hostFile = lib.mkIf (!cfg.dualBootSpecialisation.inheritParentConfig) cfg.hostFile;
          openagentsOs.hostConfig = lib.mkIf (!cfg.dualBootSpecialisation.inheritParentConfig) cfg.hostConfig;
          openagentsOs.hardening.unprivilegedUsernsClone = lib.mkIf (!cfg.dualBootSpecialisation.inheritParentConfig) cfg.hardening.unprivilegedUsernsClone;
          openagentsOs.hardening.dmesgConsoleOff = lib.mkIf (!cfg.dualBootSpecialisation.inheritParentConfig) cfg.hardening.dmesgConsoleOff;
        };
      };
    })

    (lib.mkIf activeDirect {
      assertions = [
        {
          assertion = hasHost;
          message = "openagentsOs.enable requires openagentsOs.hostFile (openagents.os.host.v1 JSON) or openagentsOs.hostConfig.";
        }
        {
          assertion = schema == "openagents.os.host.v1";
          message = "openagentsOs requires schema == \"openagents.os.host.v1\" (got \"${schema}\").";
        }
        {
          assertion = builtins.elem profile [ "build-host" "workstation" ];
          message = "openagentsOs requires profile \"build-host\" or \"workstation\" (got \"${profile}\").";
        }
        {
          assertion = hostname != "";
          message = "openagentsOs requires a non-empty hostname.";
        }
        {
          assertion = primaryUser != "" && primaryUser != "root";
          message = "openagentsOs requires a non-empty, non-root primary_user.";
        }
        {
          assertion = wheelNeedsPassword == true;
          message = "openagentsOs refuses insecure host JSON: security.wheel_needs_password must be true.";
        }
        {
          assertion = config.security.sudo.wheelNeedsPassword == true;
          message = "openagentsOs refuses passwordless wheel sudo: security.sudo.wheelNeedsPassword must remain true.";
        }
        {
          assertion = gitSafeWildcard == false;
          message = "openagentsOs refuses insecure host JSON: security.git_safe_wildcard must be false.";
        }
        {
          assertion = controlBind == "127.0.0.1";
          message = "openagentsOs requires loopback-only control bind (127.0.0.1), got \"${controlBind}\".";
        }
        {
          assertion = controlPort >= 1024 && controlPort <= 65535;
          message = "openagentsOs requires security.control_port in 1024..65535 (got ${toString controlPort}).";
        }
        {
          assertion = !(builtins.elem controlPort allowedTcpPorts);
          message = "openagentsOs refuses exposing loopback control_port (${toString controlPort}) in security.allowed_tcp_ports.";
        }
        {
          assertion = !(builtins.elem controlPort config.networking.firewall.allowedTCPPorts);
          message = "openagentsOs refuses exposing loopback control_port (${toString controlPort}) in networking.firewall.allowedTCPPorts.";
        }
        {
          assertion = allowedPortsInRange && allowedPortsUnique;
          message = "openagentsOs requires valid, unique TCP ports in security.allowed_tcp_ports.";
        }
        {
          assertion = screenCountValid && screenRotationsValid && screenGeometryValid;
          message = "openagentsOs requires valid screen count, positive geometry, and rotations in {0,90,180,270}.";
        }
        {
          assertion = builtins.length screenNames == builtins.length (lib.unique screenNames);
          message = "openagentsOs refuses duplicate monitor names in screens.";
        }
        {
          assertion = cpuRaplWatts >= 35 && cpuRaplWatts <= 250;
          message = "openagentsOs requires power.cpu_rapl_watts in 35..250.";
        }
        {
          assertion = cpuMaxPerfPct >= 50 && cpuMaxPerfPct <= 100;
          message = "openagentsOs requires power.cpu_max_perf_pct in 50..100.";
        }
        {
          assertion = gpuServingPct >= 50 && gpuServingPct <= 100;
          message = "openagentsOs requires power.gpu_serving_pct in 50..100.";
        }
        {
          assertion = diskFloorGb >= 40;
          message = "openagentsOs requires isolation.disk_floor_gb >= 40.";
        }
        {
          assertion = vmRamGb >= 1 && vmCpus >= 1 && maxVms >= 1 && maxVms <= 64;
          message = "openagentsOs requires isolation VM RAM >= 1, CPUs >= 1, and max_vms in 1..64.";
        }
        {
          assertion = tasksMax >= 256 && memoryMaxGb >= 2;
          message = "openagentsOs requires isolation.tasks_max >= 256 and isolation.memory_max_gb >= 2.";
        }
        {
          assertion = vsockRpcPort >= 1024 && vsockRpcPort <= 65535 && vsockEgressPort >= 1024 && vsockEgressPort <= 65535 && vsockRpcPort != vsockEgressPort;
          message = "openagentsOs requires distinct AF_VSOCK RPC and egress ports in 1024..65535.";
        }
        {
          assertion = bootTries >= 1 && bootTries <= 10;
          message = "openagentsOs requires updates.boot_tries in 1..10.";
        }
        {
          assertion = (!anyServiceEnabled) || svcPkg != null;
          message = "openagentsOs.services.* requires openagentsOs.services.package to be set.";
        }
        {
          assertion = (!svc.desktop.enable) || (profile == "workstation" && screenCount >= 1);
          message = "openagentsOs.services.desktop requires profile == \"workstation\" and at least one screen.";
        }
        {
          assertion = (!svc.signer.enable) || (config.systemd.services.oa-signer.serviceConfig.NoNewPrivileges or false);
          message = "openagentsOs.services.signer requires NoNewPrivileges=true on oa-signer.service.";
        }
      ];

      # Host identity & network defaults
      networking.hostName = lib.mkDefault hostname;
      networking.firewall.enable = lib.mkDefault true;
      networking.firewall.allowedTCPPorts = allowedTcpPorts;

      # Primary non-root operator account
      users.users = lib.optionalAttrs (primaryUser != "") {
        ${primaryUser} = {
          isNormalUser = lib.mkDefault true;
          extraGroups = [ "wheel" "kvm" ];
        };
      };

      # Hardening defaults
      security.sudo.wheelNeedsPassword = lib.mkDefault true;

      boot.loader.grub.enable = lib.mkDefault false;
      boot.loader.systemd-boot.enable = lib.mkDefault true;
      boot.loader.systemd-boot.editor = lib.mkDefault false;
      boot.loader.systemd-boot.configurationLimit = lib.mkDefault 10;
      boot.loader.efi.canTouchEfiVariables = lib.mkDefault true;

      # Boot counting: bless booted generation once multi-user.target is reached
      systemd.targets.boot-complete.wantedBy = [ "multi-user.target" ];

      # Kernel hardening: disable unprivileged user namespaces by default (configurable)
      boot.kernel.sysctl."kernel.unprivileged_userns_clone" = lib.mkDefault (if usernsClone then 1 else 0);

      # Silence kernel console spam on interactive TTYs (Invariant 12)
      systemd.services.openagents-dmesg-console-off = lib.mkIf dmesgConsoleOff {
        description = "OpenAgents OS: disable kernel dmesg console output";
        wantedBy = [ "multi-user.target" ];
        serviceConfig = {
          Type = "oneshot";
          RemainAfterExit = true;
          ExecStart = "${pkgs.util-linux}/bin/dmesg --console-off";
        };
      };

      # Bounded resource limits for untrusted agent/build workloads (Invariant 11)
      systemd.settings.Manager.DefaultTasksMax = lib.mkDefault (toString tasksMax);
      systemd.slices.openagents-workrooms = {
        description = "OpenAgents OS bounded microVM and build workload slice";
        sliceConfig = {
          TasksMax = tasksMax;
          MemoryMax = "${toString memoryMaxGb}G";
        };
      };

      # Materialize read-only typed capability grants (Invariant 3; zero secrets)
      environment.etc = {
        "openagents-os/host.json" = {
          mode = "0444";
          text = builtins.toJSON hostGrant;
        };
        "openagents-os/power.json" = {
          mode = "0444";
          text = builtins.toJSON powerGrant;
        };
        "openagents-os/isolation.json" = {
          mode = "0444";
          text = builtins.toJSON isolationGrant;
        };
        "openagents-os/screens.json" = {
          mode = "0444";
          text = builtins.toJSON screensGrant;
        };
        "openagents-os/updates.json" = {
          mode = "0444";
          text = builtins.toJSON updatesGrant;
        };
      } // lib.optionalAttrs (svc.desktop.enable && svcPkg != null) {
        "openagents-os/compositor-us.xkb" = {
          mode = "0444";
          source = "${svcPkg}/share/openagents-os/compositor-us.xkb";
        };
        "openagents-os/foot.ini" = {
          mode = "0444";
          text = footConfigText;
        };
      };

      # Install OpenAgents OS binary bundle whenever supplied
      environment.systemPackages = lib.optional (svcPkg != null) svcPkg;
    })

    # ---- Optional Workstation Services (`openagentsOs.services.*`) ----

    (lib.mkIf (activeDirect && svc.signer.enable && svcPkg != null) {
      security.tpm2 = {
        enable = lib.mkDefault true;
        tctiEnvironment.enable = lib.mkDefault true;
      };

      users.groups.oa-signer = { };
      users.groups.openagents-signer = { };
      users.users.oa-signer = {
        isSystemUser = true;
        group = "oa-signer";
        extraGroups = [ "tss" "openagents-signer" ];
        description = "OpenAgents OS isolated TPM2 key & wallet custody daemon";
      };
      users.users.${primaryUser}.extraGroups = [ "openagents-signer" ];

      environment.systemPackages = [ pkgs.tpm2-tools ];
      environment.variables.OA_SIGNER_SOCKET = "/run/openagents-os/signer.sock";

      systemd.tmpfiles.rules = [
        "d /var/lib/openagents-os 0755 root root -"
        "d /var/lib/openagents-os/signer 0700 oa-signer oa-signer -"
      ];

      systemd.services.oa-signer = {
        description = "OpenAgents OS: TPM2-sealed key & wallet custody daemon (oa-signer)";
        after = [ "local-fs.target" "systemd-udevd.service" "tpm2-udev-trigger.service" ];
        wants = [ "tpm2-udev-trigger.service" ];
        wantedBy = [ "multi-user.target" ];
        path = [ pkgs.tpm2-tools pkgs.coreutils ];
        environment = {
          TPM2TOOLS_TCTI = "device:${svc.signer.tpmDevice}";
        };
        serviceConfig = {
          Type = "simple";
          User = "oa-signer";
          Group = "openagents-signer";
          SupplementaryGroups = [ "tss" ];
          RuntimeDirectory = "openagents-os";
          RuntimeDirectoryMode = "0755";
          RuntimeDirectoryPreserve = "yes";
          StateDirectory = "openagents-os/signer";
          StateDirectoryMode = "0700";
          NoNewPrivileges = true;
          ProtectSystem = "strict";
          ProtectKernelTunables = true;
          ProtectKernelModules = true;
          ProtectControlGroups = true;
          PrivateTmp = true;
          RestrictSUIDSGID = true;
          LockPersonality = true;
          Restart = "on-failure";
          RestartSec = 2;
          ExecStart = "${signerStartScript}";
        };
      };
    })

    (lib.mkIf (activeDirect && svc.cpuLimits.enable && svcPkg != null) {
      systemd.services.oa-cpu-limits = {
        description = "OpenAgents OS: CPU RAPL & pstate ceiling daemon (oa-cpu-limits)";
        after = [ "local-fs.target" ];
        wantedBy = [ "multi-user.target" ];
        unitConfig.ConditionPathExists = "/etc/openagents-os/power.json";
        serviceConfig = {
          Type = "oneshot";
          NoNewPrivileges = true;
          ProtectHome = true;
          PrivateTmp = true;
          RestrictSUIDSGID = true;
          LockPersonality = true;
          ExecStart = "${svcPkg}/bin/oa-cpu-limits";
        };
      };

      systemd.timers.oa-cpu-limits = {
        description = "OpenAgents OS: periodic CPU RAPL & pstate ceiling check";
        wantedBy = [ "timers.target" ];
        timerConfig = {
          OnBootSec = "1m";
          OnUnitActiveSec = "15m";
          Unit = "oa-cpu-limits.service";
        };
      };
    })

    (lib.mkIf (activeDirect && svc.gpuLimits.enable && svcPkg != null) {
      systemd.services.oa-gpu-limits = {
        description = "OpenAgents OS: GPU serving power ceiling daemon (oa-gpu-limits)";
        after = [ "local-fs.target" "systemd-modules-load.service" ];
        wantedBy = [ "multi-user.target" ];
        unitConfig.ConditionPathExists = "/etc/openagents-os/power.json";
        path = nvidiaBinPkgs ++ [ pkgs.coreutils ];
        serviceConfig = {
          Type = "oneshot";
          NoNewPrivileges = true;
          ProtectHome = true;
          PrivateTmp = true;
          RestrictSUIDSGID = true;
          LockPersonality = true;
          ExecStart = "${svcPkg}/bin/oa-gpu-limits";
        };
      };

      systemd.timers.oa-gpu-limits = {
        description = "OpenAgents OS: periodic GPU serving power ceiling check";
        wantedBy = [ "timers.target" ];
        timerConfig = {
          OnBootSec = "2m";
          OnUnitActiveSec = "5m";
          Unit = "oa-gpu-limits.service";
        };
      };
    })

    (lib.mkIf (activeDirect && svc.updater.enable && svcPkg != null) {
      systemd.tmpfiles.rules = [
        "d /var/lib/openagents-os 0755 root root -"
        "d /var/lib/openagents-os/update 0755 root root -"
      ];

      systemd.services.oa-update = {
        description = "OpenAgents OS: transactional self-update daemon (oa-update)";
        wants = [ "network-online.target" ];
        after = [ "local-fs.target" "network-online.target" ];
        unitConfig.ConditionPathExists = [
          "/etc/openagents-os/updates.json"
          "/var/lib/openagents-os/update/programs"
        ];
        serviceConfig = {
          Type = "oneshot";
          StateDirectory = "openagents-os/update";
          NoNewPrivileges = true;
          ProtectKernelTunables = true;
          ProtectKernelModules = true;
          ProtectControlGroups = true;
          PrivateTmp = true;
          RestrictSUIDSGID = true;
          LockPersonality = true;
          ExecStart = "${svcPkg}/bin/oa-update --state /var/lib/openagents-os/update --floor-gb ${toString diskFloorGb}";
        };
      };

      systemd.timers.oa-update = {
        description = "OpenAgents OS: periodic transactional self-update check";
        wantedBy = [ "timers.target" ];
        timerConfig = {
          OnBootSec = "10m";
          OnUnitActiveSec = "6h";
          Persistent = false;
          Unit = "oa-update.service";
        };
      };
    })

    (lib.mkIf (activeDirect && svc.schedExt.enable && svcPkg != null) {
      environment.systemPackages = [ pkgs.bpftools ];

      systemd.services.oa-sched-ext = {
        description = "OpenAgents OS: Coax --bpf sched_ext frame-deadline scheduler (oa-sched-ext)";
        after = [ "local-fs.target" "sys-fs-bpf.mount" ];
        wantedBy = [ "multi-user.target" ];
        unitConfig.ConditionPathExists = "/sys/kernel/sched_ext/state";
        serviceConfig = {
          Type = "simple";
          ExecStart = "${svcPkg}/bin/oa-bpf-loader attach-sched-ext ${svcPkg}/share/openagents-os/oa_sched_ext.bpf.o";
          Restart = "on-failure";
          RestartSec = 5;
          LimitMEMLOCK = "infinity";
          NoNewPrivileges = true;
          ProtectHome = true;
          PrivateTmp = true;
          RestrictSUIDSGID = true;
          LockPersonality = true;
        };
      };
    })

    (lib.mkIf (activeDirect && svc.lsm.enable && svcPkg != null) {
      environment.systemPackages = [ pkgs.bpftools ];

      systemd.services.oa-lsm = {
        description = "OpenAgents OS: Coax --bpf domain enforcement LSM hooks (oa-lsm)";
        after = [ "local-fs.target" "sys-fs-bpf.mount" ];
        wantedBy = [ "multi-user.target" ];
        unitConfig.ConditionPathExists = "/sys/kernel/security/lsm";
        serviceConfig = {
          Type = "simple";
          ExecStart = "${svcPkg}/bin/oa-bpf-loader attach-lsm ${svcPkg}/share/openagents-os/oa_lsm.bpf.o --policy ${svcPkg}/share/openagents-os/lsm-policy.kv";
          Restart = "on-failure";
          RestartSec = 5;
          LimitMEMLOCK = "infinity";
          NoNewPrivileges = true;
          ProtectHome = true;
          PrivateTmp = true;
          RestrictSUIDSGID = true;
          LockPersonality = true;
        };
      };
    })

    (lib.mkIf (activeDirect && svc.vmm.enable && svcPkg != null) {
      boot.kernelModules = [ "vhost_vsock" ];
      environment.systemPackages = [ pkgs.qemu_kvm ];
      systemd.tmpfiles.rules = [
        "d /var/lib/openagents-os 0755 root root -"
        "d /var/lib/openagents-os/vmm 0775 ${primaryUser} kvm -"
      ];
    })

    (lib.mkIf (activeDirect && svc.desktop.enable && svcPkg != null) {
      services.getty.autologinUser = lib.mkDefault primaryUser;
      services.seatd.enable = lib.mkDefault true;
      programs.xwayland.enable = lib.mkDefault svc.desktop.xwayland;

      security.rtkit.enable = lib.mkDefault true;
      services.pipewire = {
        enable = lib.mkDefault true;
        alsa.enable = lib.mkDefault true;
        alsa.support32Bit = lib.mkDefault true;
        pulse.enable = lib.mkDefault true;
      };

      users.users.${primaryUser}.extraGroups = [ "input" "video" "render" "kvm" "seat" "audio" ];

      fonts.packages = [ pkgs.cascadia-code ];

      environment.systemPackages = [
        pkgs.foot
        pkgs.xwayland
        pkgs.cascadia-code
        pkgs.wl-clipboard
        pkgs.seatd
      ];

      # OpenAgents Swarm (PirateFace BEP 52 BitTorrent v1+v2 + BEP 14 LAN Service Discovery)
      networking.firewall.allowedTCPPorts = [ 6881 ];
      networking.firewall.allowedUDPPorts = [ 6771 6881 ];

      environment.variables = {
        OA_COMPOSITOR_SCREENS = "/etc/openagents-os/screens.json";
        OA_KEYMAP = "/etc/openagents-os/compositor-us.xkb";
        OA_TERMINAL = svc.desktop.terminal;
        OA_BROWSER = svc.desktop.browser;
        OA_AUTOSTART = if svc.desktop.autostart != null then svc.desktop.autostart else svc.desktop.terminal;
        OPENAGENTS_SWARM_PORT = lib.mkDefault "6881";
      };

      # Launch oa-session on tty1 WITHOUT exec (Invariant 7: hold-Escape 3s or compositor
      # fault returns cleanly to the interactive tty1 login shell; Ctrl+Alt+F2..F6 switch VTs).
      programs.bash.loginShellInit = ''
        if [ "$(${pkgs.coreutils}/bin/tty 2>/dev/null || true)" = "/dev/tty1" ] && [ -z "''${WAYLAND_DISPLAY:-}" ] && [ -z "''${OA_SESSION_ACTIVE:-}" ]; then
          export OA_SESSION_ACTIVE=1
          ${svcPkg}/bin/oa-session
        fi
      '';
    })
  ];
}
