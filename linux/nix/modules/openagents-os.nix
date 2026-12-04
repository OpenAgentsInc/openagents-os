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
      };
    })
  ];
}
