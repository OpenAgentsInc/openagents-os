{
  description = "OpenAgents OS (Linux Profile B): Frozen NixOS adapter flake consuming openagents.os.host.v1 JSON";

  # Pinned nixpkgs revision for reproducible evaluation & builds without rolling drift.
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/c25784012c9982bca5b3e0de87e90bbdac8927d3";

  outputs = { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      lib = nixpkgs.lib;

      # Minimal hardware-free stand-in disk/stateVersion for pure evaluation checks.
      evalBase = {
        fileSystems."/" = {
          device = "/dev/disk/by-label/openagents-os";
          fsType = "ext4";
        };
        system.stateVersion = "26.05";
      };

      buildHostSystem = lib.nixosSystem {
        inherit system;
        modules = [
          self.nixosModules.build-host
          evalBase
          {
            openagentsOs = {
              hostFile = ./fixtures/build-host.json;
              buildHost.enable = true;
            };
          }
        ];
      };

      workstationSystem = lib.nixosSystem {
        inherit system;
        modules = [
          self.nixosModules.openagents-os
          evalBase
          {
            openagentsOs = {
              enable = true;
              hostFile = ./fixtures/workstation.json;
            };
          }
        ];
      };

      # Existing NixOS workstation keeping its default boot entry untouched while
      # adding OpenAgents OS as `specialisation.openagents-os` (Tier 1 dual-boot).
      dualBootSystem = lib.nixosSystem {
        inherit system;
        modules = [
          self.nixosModules.openagents-os
          evalBase
          {
            networking.hostName = "existing-workstation";
            boot.loader.grub.enable = false;
            boot.loader.systemd-boot.enable = true;
            boot.loader.efi.canTouchEfiVariables = true;
            users.users.pilot = {
              isNormalUser = true;
              extraGroups = [ "wheel" ];
            };
            openagentsOs = {
              hostFile = ./fixtures/workstation.json;
              dualBootSpecialisation.enable = true;
            };
          }
        ];
      };

      # Negative check helper: verifies defense-in-depth NixOS assertions actually fail
      # when security invariants are violated (wheelNeedsPassword = false or exposed control port).
      failedAssertionsOf = sys:
        map (a: a.message) (builtins.filter (a: !a.assertion) sys.config.assertions);

      badNoPassSystem = lib.nixosSystem {
        inherit system;
        modules = [
          self.nixosModules.openagents-os
          evalBase
          {
            openagentsOs = {
              enable = true;
              hostConfig =
                let h = builtins.fromJSON (builtins.readFile ./fixtures/build-host.json);
                in h // { security = h.security // { wheel_needs_password = false; }; };
            };
          }
        ];
      };

      badExposedControlSystem = lib.nixosSystem {
        inherit system;
        modules = [
          self.nixosModules.openagents-os
          evalBase
          {
            networking.firewall.allowedTCPPorts = [ 18420 ];
            openagentsOs = {
              enable = true;
              hostFile = ./fixtures/build-host.json;
            };
          }
        ];
      };

      mkEvalCheck = name: sys: extraCheck:
        let
          cfg = sys.config;
          # Force full NixOS module evaluation, option type-checking, and assertions.
          toplevelDrv = builtins.unsafeDiscardStringContext cfg.system.build.toplevel.drvPath;
          grantHost = cfg.environment.etc."openagents-os/host.json".text;
          grantPower = cfg.environment.etc."openagents-os/power.json".text;
          grantIso = cfg.environment.etc."openagents-os/isolation.json".text;
          grantScreens = cfg.environment.etc."openagents-os/screens.json".text;
          grantUpdates = cfg.environment.etc."openagents-os/updates.json".text;
        in
        pkgs.runCommand name
          {
            nativeBuildInputs = [ pkgs.jq ];
            passAsFile = [ "grantHost" "grantPower" "grantIso" "grantScreens" "grantUpdates" ];
            inherit grantHost grantPower grantIso grantScreens grantUpdates;
          }
          ''
            set -euo pipefail
            mkdir -p "$out"
            printf '%s\n' "${toplevelDrv}" > "$out/toplevel.drv"

            cp "$grantHostPath" "$out/host.json"
            cp "$grantPowerPath" "$out/power.json"
            cp "$grantIsoPath" "$out/isolation.json"
            cp "$grantScreensPath" "$out/screens.json"
            cp "$grantUpdatesPath" "$out/updates.json"

            jq -e '.schema == "openagents.os.host.v1" and .security.wheel_needs_password == true and .security.git_safe_wildcard == false and .security.control_bind == "127.0.0.1"' "$out/host.json" >/dev/null
            jq -e '.schema == "openagents.os.power.v1" and .cpu_rapl_watts == 125 and .cpu_max_perf_pct == 88 and .gpu_serving_pct == 70' "$out/power.json" >/dev/null
            jq -e '.schema == "openagents.os.isolation.v1" and .disk_floor_gb >= 40 and .vm_ram_gb >= 1 and .vm_cpus >= 1' "$out/isolation.json" >/dev/null
            jq -e '.schema == "openagents.os.screens.v1"' "$out/screens.json" >/dev/null
            jq -e '.schema == "openagents.os.updates.v1" and .boot_tries == 3' "$out/updates.json" >/dev/null

            test "${lib.boolToString cfg.security.sudo.wheelNeedsPassword}" = "true"
            test "${lib.boolToString cfg.boot.loader.systemd-boot.enable}" = "true"
            test "${toString cfg.boot.kernel.sysctl."kernel.unprivileged_userns_clone"}" = "0"
            test "${lib.boolToString (builtins.elem "multi-user.target" cfg.systemd.targets.boot-complete.wantedBy)}" = "true"
            test "${lib.boolToString (builtins.hasAttr "openagents-dmesg-console-off" cfg.systemd.services)}" = "true"
            test "${lib.boolToString (builtins.hasAttr "openagents-workrooms" cfg.systemd.slices)}" = "true"
            ${extraCheck}
          '';

      dualBootSpecCfg = dualBootSystem.config.specialisation.openagents-os.configuration;
      dualBootParentDrv = builtins.unsafeDiscardStringContext dualBootSystem.config.system.build.toplevel.drvPath;
      dualBootSpecDrv = builtins.unsafeDiscardStringContext dualBootSpecCfg.system.build.toplevel.drvPath;
    in
    {
      nixosModules = {
        openagents-os = ./modules/openagents-os.nix;
        build-host = ./modules/build-host.nix;
        default = ./modules/default.nix;
      };

      nixosConfigurations = {
        example-build-host = buildHostSystem;
        example-workstation = workstationSystem;
        example-dual-boot = dualBootSystem;
      };

      checks.${system} = {
        eval-build-host = mkEvalCheck "eval-build-host" buildHostSystem ''
          jq -e '.profile == "build-host" and .hostname == "example-build-host"' "$out/host.json" >/dev/null
          jq -e '(.screens | length) == 0' "$out/screens.json" >/dev/null
          test "${lib.boolToString buildHostSystem.config.services.openssh.enable}" = "true"
          test "${lib.boolToString buildHostSystem.config.services.xserver.enable}" = "false"
          test "${toString (builtins.length (failedAssertionsOf badNoPassSystem))}" -ge 1
          test "${toString (builtins.length (failedAssertionsOf badExposedControlSystem))}" -ge 1
        '';

        eval-workstation = mkEvalCheck "eval-workstation" workstationSystem ''
          jq -e '.profile == "workstation" and .hostname == "example-workstation"' "$out/host.json" >/dev/null
          jq -e '(.screens | length) == 2 and .screens[0].name == "DP-1" and .screens[0].rotation == 0 and .screens[1].name == "HDMI-A-1" and .screens[1].rotation == 90' "$out/screens.json" >/dev/null
        '';

        eval-dual-boot-specialisation =
          let
            specGrantHost = dualBootSpecCfg.environment.etc."openagents-os/host.json".text;
            specGrantPower = dualBootSpecCfg.environment.etc."openagents-os/power.json".text;
            specGrantIso = dualBootSpecCfg.environment.etc."openagents-os/isolation.json".text;
            specGrantScreens = dualBootSpecCfg.environment.etc."openagents-os/screens.json".text;
            specGrantUpdates = dualBootSpecCfg.environment.etc."openagents-os/updates.json".text;
            parentHasGrant = builtins.hasAttr "openagents-os/host.json" dualBootSystem.config.environment.etc;
          in
          pkgs.runCommand "eval-dual-boot-specialisation"
            {
              nativeBuildInputs = [ pkgs.jq ];
              passAsFile = [ "specGrantHost" "specGrantPower" "specGrantIso" "specGrantScreens" "specGrantUpdates" ];
              inherit specGrantHost specGrantPower specGrantIso specGrantScreens specGrantUpdates;
            }
            ''
              set -euo pipefail
              mkdir -p "$out"
              printf '%s\n' "${dualBootParentDrv}" > "$out/parent-toplevel.drv"
              printf '%s\n' "${dualBootSpecDrv}" > "$out/specialisation-toplevel.drv"

              # Parent default boot entry must stay untouched (no OpenAgents OS grants on base)
              test "${lib.boolToString parentHasGrant}" = "false"
              test "${dualBootSystem.config.networking.hostName}" = "existing-workstation"

              # Specialisation carries tag, grants, hardening, and dual rotated screens
              test "${lib.boolToString (builtins.elem "openagents-os" dualBootSpecCfg.system.nixos.tags)}" = "true"
              test "${lib.boolToString dualBootSpecCfg.security.sudo.wheelNeedsPassword}" = "true"
              test "${toString dualBootSpecCfg.boot.kernel.sysctl."kernel.unprivileged_userns_clone"}" = "0"
              test "${lib.boolToString (builtins.hasAttr "openagents-dmesg-console-off" dualBootSpecCfg.systemd.services)}" = "true"

              cp "$specGrantHostPath" "$out/host.json"
              cp "$specGrantPowerPath" "$out/power.json"
              cp "$specGrantIsoPath" "$out/isolation.json"
              cp "$specGrantScreensPath" "$out/screens.json"
              cp "$specGrantUpdatesPath" "$out/updates.json"

              jq -e '.schema == "openagents.os.host.v1" and .profile == "workstation" and .security.wheel_needs_password == true' "$out/host.json" >/dev/null
              jq -e '.schema == "openagents.os.power.v1" and .cpu_rapl_watts == 125' "$out/power.json" >/dev/null
              jq -e '.schema == "openagents.os.isolation.v1" and .disk_floor_gb == 40' "$out/isolation.json" >/dev/null
              jq -e '.schema == "openagents.os.screens.v1" and (.screens | length) == 2 and .screens[1].rotation == 90' "$out/screens.json" >/dev/null
              jq -e '.schema == "openagents.os.updates.v1" and .dual_boot_specialisation == true and .boot_tries == 3' "$out/updates.json" >/dev/null
            '';
      };
    };
}
