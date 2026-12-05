# OpenAgents OS: Pure-Nix placeholder bundle strictly for `nix flake check`
# module evaluation tests (`eval-workstation-services`) so the public flake
# checks evaluate with zero pre-built host binaries committed to git.
{ pkgs }:

let
  lib = pkgs.lib;
  bins = [
    "oa-compositor"
    "oa-session"
    "oa-signer"
    "oa-signer-ctl"
    "oa-cpu-limits"
    "oa-gpu-limits"
    "oa-update"
    "oa-vmm"
    "oa-egress-proxy"
    "oa-vsockd"
    "oa-camera-serve"
    "oa-hands"
    "oa-screen-record"
    "oa-recording-hud"
    "oa-presentation-mode"
    "oa-dictate"
    "oa-bpf-loader"
  ];
in
pkgs.runCommand "openagents-os-eval-stub-bundle" { } ''
  mkdir -p "$out/bin" "$out/share/openagents-os"
  ${lib.concatMapStringsSep "\n" (b: ''
    printf '#!%s\nexit 0\n' "${pkgs.bash}/bin/bash" > "$out/bin/${b}"
    chmod 0755 "$out/bin/${b}"
  '') bins}
  printf 'xkb_keymap {};\n' > "$out/share/openagents-os/compositor-us.xkb"
  printf 'eval-stub-scx\n' > "$out/share/openagents-os/oa_sched_ext.bpf.o"
  printf 'eval-stub-lsm\n' > "$out/share/openagents-os/oa_lsm.bpf.o"
  printf 'domain 0 host_session 15\n' > "$out/share/openagents-os/lsm-policy.kv"
''
