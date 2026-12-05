# OpenAgents OS: Reproducible NixOS package derivation importing the compiled
# workstation binary bundle produced by `linux/nix/build_workstation_bundle.sh`.
# Runs `autoPatchelfHook` so every ELF binary carries pure Nix store interpreter
# & RPATH references, verifies all 17 binaries + 4 data/BPF objects exist, and
# exposes per-component `passthru` packages (`signer`, `compositor`, `updater`,
# `vmm`, `media`, `bpf`) for reuse across both full workstations and appliances.
{ pkgs
, bundleDir
, version ? "1.0.0"
}:

let
  lib = pkgs.lib;
  src = builtins.path {
    path = bundleDir;
    name = "openagents-os-bundle-${version}-src";
  };

  requiredBins = [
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

  requiredData = [
    "compositor-us.xkb"
    "oa_sched_ext.bpf.o"
    "oa_lsm.bpf.o"
    "lsm-policy.kv"
  ];

  mkSubPkg = name: bins: data:
    pkgs.runCommand "openagents-os-${name}-${version}" { } ''
      mkdir -p "$out/bin" "$out/share/openagents-os"
      ${lib.concatMapStringsSep "\n" (b: ''
        ln -s "${bundle}/bin/${b}" "$out/bin/${b}"
      '') bins}
      ${lib.concatMapStringsSep "\n" (d: ''
        ln -s "${bundle}/share/openagents-os/${d}" "$out/share/openagents-os/${d}"
      '') data}
    '';

  bundle = pkgs.stdenv.mkDerivation {
    pname = "openagents-os-bundle";
    inherit version src;

    dontUnpack = true;
    dontConfigure = true;
    dontBuild = true;

    nativeBuildInputs = [ pkgs.autoPatchelfHook ];
    buildInputs = [
      pkgs.glibc
      pkgs.stdenv.cc.cc.lib
      pkgs.libbpf
      pkgs.zlib
      pkgs.elfutils
    ];

    installPhase = ''
      runHook preInstall
      mkdir -p "$out/bin" "$out/share/openagents-os"

      ${lib.concatMapStringsSep "\n" (b: ''
        test -x "$src/bin/${b}" || { echo "missing executable in bundle: bin/${b}" >&2; exit 1; }
        install -m 0755 "$src/bin/${b}" "$out/bin/${b}"
      '') requiredBins}

      ${lib.concatMapStringsSep "\n" (d: ''
        test -r "$src/share/openagents-os/${d}" || { echo "missing data file in bundle: share/openagents-os/${d}" >&2; exit 1; }
        install -m 0644 "$src/share/openagents-os/${d}" "$out/share/openagents-os/${d}"
      '') requiredData}

      # Ensure oa-session resolves this bundle's oa-compositor and keymap cleanly by default
      # while preserving its Invariant 7 non-exec login-shell fallback wrapper.
      substituteInPlace "$out/bin/oa-session" \
        --replace-quiet 'bin="''${OA_COMPOSITOR_BIN:-oa-compositor}"' "bin=\"\''${OA_COMPOSITOR_BIN:-$out/bin/oa-compositor}\""
      sed -i "1s|^#!/usr/bin/env bash$|#!${pkgs.bash}/bin/bash|" "$out/bin/oa-session"

      runHook postInstall
    '';

    passthru = {
      signer = mkSubPkg "signer" [ "oa-signer" "oa-signer-ctl" ] [ ];
      compositor = mkSubPkg "compositor" [ "oa-compositor" "oa-session" ] [ "compositor-us.xkb" ];
      updater = mkSubPkg "updater" [ "oa-update" ] [ ];
      power = mkSubPkg "power" [ "oa-cpu-limits" "oa-gpu-limits" ] [ ];
      vmm = mkSubPkg "vmm" [ "oa-vmm" "oa-egress-proxy" "oa-vsockd" ] [ ];
      media = mkSubPkg "media" [
        "oa-camera-serve"
        "oa-hands"
        "oa-screen-record"
        "oa-recording-hud"
        "oa-presentation-mode"
        "oa-dictate"
      ] [ ];
      bpf = mkSubPkg "bpf" [ "oa-bpf-loader" ] [
        "oa_sched_ext.bpf.o"
        "oa_lsm.bpf.o"
        "lsm-policy.kv"
      ];
    };

    meta = {
      description = "OpenAgents OS complete Linux workstation binary, BPF, and keymap package set";
      platforms = [ "x86_64-linux" ];
    };
  };
in
bundle
