# OpenAgents OS: Headless Linux `build-host` profile NixOS module.
# Composes `openagents-os.nix` with SSH-only headless build-host hardening,
# Nix disk-floor enforcement, and bounded `nix-daemon` TasksMax/MemoryMax.
{ config, lib, ... }:

let
  cfg = config.openagentsOs.buildHost;
  baseCfg = config.openagentsOs;
  hostData =
    if baseCfg.hostConfig != null then baseCfg.hostConfig
    else if baseCfg.hostFile != null then builtins.fromJSON (builtins.readFile baseCfg.hostFile)
    else null;
  profile = if hostData != null then (hostData.profile or "") else "";
  isolation = if hostData != null then (hostData.isolation or { }) else { };
  diskFloorGb = isolation.disk_floor_gb or 40;
  tasksMax = isolation.tasks_max or 4096;
  memoryMaxGb = isolation.memory_max_gb or 32;
in
{
  imports = [ ./openagents-os.nix ];

  options.openagentsOs.buildHost = {
    enable = lib.mkEnableOption "OpenAgents OS headless build-host profile";
  };

  config = lib.mkIf cfg.enable {
    openagentsOs.enable = lib.mkDefault true;

    assertions = [
      {
        assertion = profile == "build-host";
        message = "openagentsOs.buildHost requires host JSON profile == \"build-host\" (got \"${profile}\").";
      }
    ];

    # Headless SSH-only access (key auth only, no root login)
    services.openssh = {
      enable = lib.mkDefault true;
      settings = {
        PasswordAuthentication = lib.mkDefault false;
        KbdInteractiveAuthentication = lib.mkDefault false;
        PermitRootLogin = lib.mkDefault "no";
      };
    };

    # Headless: no display server required
    services.xserver.enable = lib.mkDefault false;

    # Enforce disk floor and bounded build resources on nix-daemon (Invariant 11)
    nix.settings = {
      experimental-features = lib.mkDefault [ "nix-command" "flakes" ];
      min-free = lib.mkDefault (diskFloorGb * 1024 * 1024 * 1024);
    };

    systemd.services.nix-daemon.serviceConfig = {
      TasksMax = lib.mkDefault tasksMax;
      MemoryMax = lib.mkDefault "${toString memoryMaxGb}G";
    };
  };
}
