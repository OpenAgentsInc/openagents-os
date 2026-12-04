# OpenAgents OS: Default combined NixOS module importing both `openagents-os`
# (workstation + dual-boot specialisation) and `build-host` profiles.
{
  imports = [
    ./openagents-os.nix
    ./build-host.nix
  ];
}
