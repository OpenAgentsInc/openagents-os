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

      mkWorkstationBundle = { pkgs ? nixpkgs.legacyPackages.${system}, bundleDir, version ? "1.0.0" }:
        import ./pkgs/mk-workstation-bundle.nix { inherit pkgs bundleDir version; };

      evalStubBundle = import ./pkgs/mk-eval-stub-bundle.nix { inherit pkgs; };

      workstationFullSystem = lib.nixosSystem {
        inherit system;
        modules = [
          self.nixosModules.openagents-os
          evalBase
          {
            openagentsOs = {
              enable = true;
              hostFile = ./fixtures/workstation.json;
              services = {
                package = evalStubBundle;
                signer.enable = true;
                cpuLimits.enable = true;
                gpuLimits.enable = true;
                updater.enable = true;
                schedExt.enable = true;
                lsm.enable = true;
                vmm.enable = true;
                desktop.enable = true;
              };
            };
          }
        ];
      };

      badServiceNoPkgSystem = lib.nixosSystem {
        inherit system;
        modules = [
          self.nixosModules.openagents-os
          evalBase
          {
            openagentsOs = {
              enable = true;
              hostFile = ./fixtures/workstation.json;
              services.signer.enable = true;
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

      # Builder for immutable A/B `image.repart` appliance systems driven from `host.coax` JSON.
      mkApplianceSystem =
        {
          hostFile ? ./fixtures/workstation.json,
          hostConfig ? null,
          version ? "1.0.0",
          rootSize ? "8G",
          updateUrl ? "https://updates.openagents.com/openagents-os/",
          lockdownKernel ? true,
          confidentialServing ? false,
          serialJournal ? false,
          vmTestConsole ? false,
          signerPackage ? null,
          compositorPackage ? null,
          updaterPackage ? null,
          extraModules ? [ ],
        }:
        lib.nixosSystem {
          inherit system;
          modules = [
            self.nixosModules.openagents-os-image
            {
              openagentsOs = {
                enable = true;
                inherit hostFile hostConfig;
                image = {
                  enable = true;
                  inherit version rootSize updateUrl lockdownKernel confidentialServing serialJournal;
                  vmTestConsole.enable = vmTestConsole;
                  packages = {
                    signer = signerPackage;
                    compositor = compositorPackage;
                    updater = updaterPackage;
                  };
                };
              };
            }
          ] ++ extraModules;
        };

      applianceWorkstationSystem = mkApplianceSystem {
        hostFile = ./fixtures/workstation.json;
      };

      applianceConfidentialSystem = mkApplianceSystem {
        hostFile = ./fixtures/workstation.json;
        confidentialServing = true;
      };

      applianceBuildHostSystem = mkApplianceSystem {
        hostFile = ./fixtures/build-host.json;
      };

      applianceVmTestSystem = mkApplianceSystem {
        hostFile = ./fixtures/workstation.json;
        serialJournal = true;
        vmTestConsole = true;
      };

      # Negative check helper: verifies defense-in-depth NixOS assertions actually fail
      # when security invariants are violated.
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

      badApplianceSshSystem = mkApplianceSystem {
        hostFile = ./fixtures/workstation.json;
        extraModules = [
          { services.openssh.enable = lib.mkOverride 10 true; }
        ];
      };

      badApplianceSetuidSystem = mkApplianceSystem {
        hostFile = ./fixtures/workstation.json;
        extraModules = [
          {
            security.wrappers = lib.mkOverride 10 {
              badsu = {
                setuid = true;
                owner = "root";
                group = "root";
                source = "${pkgs.util-linux}/bin/su";
              };
            };
          }
        ];
      };

      badApplianceUsernsSystem = mkApplianceSystem {
        hostFile = ./fixtures/workstation.json;
        extraModules = [
          { boot.kernel.sysctl."kernel.unprivileged_userns_clone" = lib.mkOverride 10 1; }
        ];
      };

      badApplianceConfDowngradeSystem = mkApplianceSystem {
        hostFile = ./fixtures/workstation.json;
        confidentialServing = true;
        extraModules = [
          { boot.kernelParams = lib.mkOverride 10 [ "lockdown=integrity" ]; }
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

      appCfg = applianceWorkstationSystem.config;
      appConfCfg = applianceConfidentialSystem.config;
      appBhCfg = applianceBuildHostSystem.config;
      appSetuidWrappers = lib.filterAttrs (_: w: (w.setuid or false) || (w.setgid or false)) appCfg.security.wrappers;
      appConfSetuidWrappers = lib.filterAttrs (_: w: (w.setuid or false) || (w.setgid or false)) appConfCfg.security.wrappers;
    in
    {
      lib = {
        inherit mkApplianceSystem mkWorkstationBundle;
      };

      nixosModules = {
        openagents-os = ./modules/openagents-os.nix;
        openagents-os-image = ./modules/openagents-os-image.nix;
        build-host = ./modules/build-host.nix;
        default = ./modules/default.nix;
      };

      nixosConfigurations = {
        example-build-host = buildHostSystem;
        example-workstation = workstationSystem;
        example-workstation-full = workstationFullSystem;
        example-dual-boot = dualBootSystem;
        openagents-os-appliance = applianceWorkstationSystem;
        openagents-os-appliance-confidential = applianceConfidentialSystem;
        openagents-os-appliance-build-host = applianceBuildHostSystem;
        openagents-os-appliance-vm-test = applianceVmTestSystem;
      };

      packages.${system} = {
        openagents-os-appliance-image = appCfg.system.build.image;
        openagents-os-appliance-uki = appCfg.system.build.uki;
        openagents-os-appliance-vm-test-image = applianceVmTestSystem.config.system.build.image;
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

        eval-workstation-services =
          let
            wsCfg = workstationFullSystem.config;
            pilotGroups = wsCfg.users.users.pilot.extraGroups;
          in
          mkEvalCheck "eval-workstation-services" workstationFullSystem ''
            jq -e '.profile == "workstation" and .hostname == "example-workstation"' "$out/host.json" >/dev/null

            # Every OpenAgents OS workstation unit is declared with NoNewPrivileges=true
            for unit_check in \
              "${lib.boolToString (builtins.hasAttr "oa-signer" wsCfg.systemd.services)}" \
              "${lib.boolToString (wsCfg.systemd.services.oa-signer.serviceConfig.NoNewPrivileges or false)}" \
              "${lib.boolToString (builtins.hasAttr "oa-cpu-limits" wsCfg.systemd.services)}" \
              "${lib.boolToString (wsCfg.systemd.services.oa-cpu-limits.serviceConfig.NoNewPrivileges or false)}" \
              "${lib.boolToString (builtins.hasAttr "oa-gpu-limits" wsCfg.systemd.services)}" \
              "${lib.boolToString (wsCfg.systemd.services.oa-gpu-limits.serviceConfig.NoNewPrivileges or false)}" \
              "${lib.boolToString (builtins.hasAttr "oa-update" wsCfg.systemd.services)}" \
              "${lib.boolToString (wsCfg.systemd.services.oa-update.serviceConfig.NoNewPrivileges or false)}" \
              "${lib.boolToString (builtins.hasAttr "oa-update" wsCfg.systemd.timers)}" \
              "${lib.boolToString (builtins.hasAttr "oa-sched-ext" wsCfg.systemd.services)}" \
              "${lib.boolToString (wsCfg.systemd.services.oa-sched-ext.serviceConfig.NoNewPrivileges or false)}" \
              "${lib.boolToString (builtins.hasAttr "oa-lsm" wsCfg.systemd.services)}" \
              "${lib.boolToString (wsCfg.systemd.services.oa-lsm.serviceConfig.NoNewPrivileges or false)}"; do
              test "$unit_check" = "true"
            done

            # Desktop session, TPM2, Xwayland, PipeWire, keymap, and group membership
            test "${wsCfg.services.getty.autologinUser}" = "pilot"
            test "${lib.boolToString wsCfg.security.tpm2.enable}" = "true"
            test "${lib.boolToString wsCfg.programs.xwayland.enable}" = "true"
            test "${lib.boolToString wsCfg.services.pipewire.enable}" = "true"
            test "${lib.boolToString (builtins.hasAttr "openagents-os/compositor-us.xkb" wsCfg.environment.etc)}" = "true"
            test "${lib.boolToString (builtins.hasAttr "openagents-os/foot.ini" wsCfg.environment.etc)}" = "true"
            test "${lib.boolToString (builtins.elem "input" pilotGroups)}" = "true"
            test "${lib.boolToString (builtins.elem "video" pilotGroups)}" = "true"
            test "${lib.boolToString (builtins.elem "render" pilotGroups)}" = "true"
            test "${lib.boolToString (builtins.elem "kvm" pilotGroups)}" = "true"
            test "${lib.boolToString (builtins.elem "openagents-signer" pilotGroups)}" = "true"

            # Negative assertion: enabling a service without package fails closed
            test "${toString (builtins.length (failedAssertionsOf badServiceNoPkgSystem))}" -ge 1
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

        appliance-hardening-eval =
          let
            appToplevelDrv = builtins.unsafeDiscardStringContext appCfg.system.build.toplevel.drvPath;
            appUkiDrv = builtins.unsafeDiscardStringContext appCfg.system.build.uki.drvPath;
            appImgDrv = builtins.unsafeDiscardStringContext appCfg.system.build.image.drvPath;
            appBhImgDrv = builtins.unsafeDiscardStringContext appBhCfg.system.build.image.drvPath;
            grantHost = appCfg.environment.etc."openagents-os/host.json".text;
            grantUpdates = appCfg.environment.etc."openagents-os/updates.json".text;
            confGrant = appConfCfg.environment.etc."openagents-os/confidential-serving.json".text;
            crypttab = appCfg.environment.etc."crypttab".text;
            polkitRules = appCfg.environment.etc."polkit-1/rules.d/10-nixos.rules".text;
          in
          pkgs.runCommand "appliance-hardening-eval"
            {
              nativeBuildInputs = [ pkgs.jq pkgs.gnugrep ];
              passAsFile = [ "grantHost" "grantUpdates" "confGrant" "crypttab" "polkitRules" ];
              inherit grantHost grantUpdates confGrant crypttab polkitRules;
            }
            ''
              set -euo pipefail
              mkdir -p "$out"
              printf '%s\n' "${appToplevelDrv}" > "$out/toplevel.drv"
              printf '%s\n' "${appUkiDrv}" > "$out/uki.drv"
              printf '%s\n' "${appImgDrv}" > "$out/image.drv"
              printf '%s\n' "${appBhImgDrv}" > "$out/build-host-image.drv"
              cp "$grantHostPath" "$out/host.json"
              cp "$grantUpdatesPath" "$out/updates.json"
              cp "$confGrantPath" "$out/confidential-serving.json"
              cp "$crypttabPath" "$out/crypttab"
              cp "$polkitRulesPath" "$out/polkit.rules"

              # Immutable OS invariants
              test "${lib.boolToString appCfg.nix.enable}" = "false"
              test "${lib.boolToString appCfg.system.switch.enable}" = "false"
              test "${appCfg.fileSystems."/".fsType}" = "tmpfs"
              test "${lib.boolToString (builtins.elem "ro" appCfg.fileSystems."/nix/store".options)}" = "true"
              test "${toString appCfg.image.repart.sectorSize}" = "512"
              test "${appCfg.system.image.id}" = "openagents-os"
              test "${appCfg.system.boot.loader.ukiFile}" = "openagents-os_1.0.0+3.efi"

              # A/B partition & first-boot TPM2 LUKS /home layout
              test "${appCfg.image.repart.partitions."10-esp".repartConfig.Format}" = "vfat"
              test "${appCfg.image.repart.partitions."20-root-a".repartConfig.SizeMaxBytes}" = "8G"
              test "${appCfg.systemd.repart.partitions."30-root-b".Label}" = "_empty"
              test "${appCfg.systemd.repart.partitions."30-root-b".SizeMinBytes}" = "8G"
              test "${appCfg.systemd.repart.partitions."40-home".Encrypt}" = "tpm2"
              test "${appCfg.systemd.repart.partitions."40-home".Format}" = "ext4"
              grep -q "tpm2-device=auto" "$out/crypttab"

              # systemd-sysupdate + boot counting
              test "${lib.boolToString appCfg.systemd.sysupdate.enable}" = "true"
              test "${toString appCfg.systemd.sysupdate.transfers."10-uki".Target.TriesLeft}" = "3"
              test "${toString appCfg.systemd.sysupdate.transfers."20-root".Target.ReadOnly}" = "1"
              test "${lib.boolToString (builtins.elem "multi-user.target" appCfg.systemd.targets.boot-complete.wantedBy)}" = "true"

              # Domain 0 hardening invariants
              test "${toString (builtins.length (builtins.attrNames appSetuidWrappers))}" = "0"
              test "${lib.boolToString appCfg.security.sudo.enable}" = "false"
              test "${lib.boolToString appCfg.security.sudo.wheelNeedsPassword}" = "true"
              test "${lib.boolToString appCfg.security.polkit.enable}" = "true"
              test "${toString appCfg.boot.kernel.sysctl."kernel.unprivileged_userns_clone"}" = "0"
              test "${toString appCfg.boot.kernel.sysctl."user.max_user_namespaces"}" = "0"
              test "${lib.boolToString (builtins.elem "lockdown=integrity" appCfg.boot.kernelParams)}" = "true"
              test "${lib.boolToString appCfg.services.openssh.enable}" = "false"
              test "${toString (builtins.length appCfg.networking.firewall.allowedTCPPorts)}" = "0"
              test "${lib.boolToString appCfg.openagentsOs.image.vmTestConsole.enable}" = "false"

              # NoNewPrivileges=yes across OpenAgents units
              test "${lib.boolToString appCfg.systemd.services.oa-signer.serviceConfig.NoNewPrivileges}" = "true"
              test "${lib.boolToString appCfg.systemd.services.oa-compositor.serviceConfig.NoNewPrivileges}" = "true"
              test "${lib.boolToString appCfg.systemd.services.oa-update.serviceConfig.NoNewPrivileges}" = "true"
              test "${lib.boolToString appCfg.systemd.services.openagents-home-init.serviceConfig.NoNewPrivileges}" = "true"
              test "${lib.boolToString appCfg.systemd.services.openagents-dmesg-console-off.serviceConfig.NoNewPrivileges}" = "true"

              # No passwordless polkit rules or legacy third-party brand strings
              ! grep -Eiq "NOPASSWD|return \"yes\"|return polkit\.Result\.YES" "$out/polkit.rules"
              ! grep -Eiq "verse-os|verseos|zeron" "$out/host.json" "$out/updates.json" "$out/crypttab"

              # Negative assertions fail closed when Domain 0 invariants are broken
              test "${toString (builtins.length (failedAssertionsOf badApplianceSshSystem))}" -ge 1
              test "${toString (builtins.length (failedAssertionsOf badApplianceSetuidSystem))}" -ge 1
              test "${toString (builtins.length (failedAssertionsOf badApplianceUsernsSystem))}" -ge 1
              test "${toString (builtins.length (failedAssertionsOf badApplianceConfDowngradeSystem))}" -ge 1

              # Tier 2 confidentialServing mode invariants (RFC-002 hardened-os)
              test "${toString (builtins.length (builtins.attrNames appConfSetuidWrappers))}" = "0"
              test "${lib.boolToString (builtins.elem "lockdown=confidentiality" appConfCfg.boot.kernelParams)}" = "true"
              test "${lib.boolToString (builtins.elem "lockdown=integrity" appConfCfg.boot.kernelParams)}" = "false"
              test "${lib.boolToString appConfCfg.boot.loader.systemd-boot.editor}" = "false"
              test "${toString appConfCfg.boot.loader.timeout}" = "0"
              test "${toString appConfCfg.boot.kernel.sysctl."kernel.yama.ptrace_scope"}" = "3"
              test "${toString appConfCfg.boot.kernel.sysctl."kernel.kexec_load_disabled"}" = "1"
              jq -e '.schema == "openagents.os.confidential-serving.v1" and .at_level == "hardened-os" and .lockdown == "confidentiality" and .lsm_domain == "psionic_conf"' "$out/confidential-serving.json" >/dev/null

              # Host grants validate
              jq -e '.schema == "openagents.os.host.v1" and .security.wheel_needs_password == true' "$out/host.json" >/dev/null
              jq -e '.schema == "openagents.os.updates.v1" and .boot_tries == 3' "$out/updates.json" >/dev/null
            '';
      };
    };
}
