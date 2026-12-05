#!/usr/bin/env bash
# Firm reason: 5 (reproducible Linux workstation bundle builder orchestrating Coax + pinned nixpkgs gcc/clang/libbpf/libdrm/bpftool across compositor, signer, daemons, media, VMM, and BPF targets)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd -P)"
REPO="$(cd "$HERE/../.." && pwd -P)"
COAX="${COAX:-$REPO/coax/bin/coax}"
OUT_DIR="${OA_BUNDLE_OUT:-$REPO/build/workstation-bundle}"

if [[ ! -x "$COAX" ]]; then
  echo "error: missing Coax compiler at $COAX; run ./coax/build.sh first" >&2
  exit 2
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oa-bundle-build.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

BIN_DIR="$OUT_DIR/bin"
SHARE_DIR="$OUT_DIR/share/openagents-os"
rm -rf "$OUT_DIR"
mkdir -p "$BIN_DIR" "$SHARE_DIR"

# Resolve pinned nixpkgs toolchain on Linux when Nix is available so every ELF binary
# and BPF object links deterministically against the flake's pinned nixpkgs revision.
if [[ "$(uname -s)" == "Linux" ]] && command -v nix >/dev/null 2>&1; then
  NIXPKGS_PATH="${OA_NIXPKGS_PATH:-$(timeout 60 nix eval --raw --impure --expr "(builtins.getFlake \"path:$HERE\").inputs.nixpkgs.outPath" 2>/dev/null || true)}"
  if [[ -n "$NIXPKGS_PATH" && -d "$NIXPKGS_PATH" ]]; then
    echo "==> Using pinned nixpkgs toolchain: $NIXPKGS_PATH"
    nix_out() {
      local expr="$1"
      timeout 300 nix build --no-link --print-out-paths --impure --expr "
        let pkgs = import $NIXPKGS_PATH { system = \"x86_64-linux\"; };
        in $expr
      " | tail -n 1
    }
    if [[ -z "${CC:-}" ]]; then
      cc_pkg="$(nix_out 'pkgs.lib.getBin pkgs.stdenv.cc')"
      export CC="$cc_pkg/bin/gcc"
    fi
    if [[ -z "${OA_BPF_CLANG:-}" ]]; then
      clang_pkg="$(nix_out 'pkgs.llvmPackages.clang-unwrapped')"
      export OA_BPF_CLANG="$clang_pkg/bin/clang"
    fi
    if [[ -z "${OA_BPFTOOL:-}" ]]; then
      bpftool_pkg="$(nix_out 'pkgs.bpftools')"
      export OA_BPFTOOL="$bpftool_pkg/bin/bpftool"
    fi
    if [[ -z "${OA_LIBBPF_LIB:-}" || -z "${OA_LIBBPF_INC:-}" ]]; then
      libbpf_pkg="$(nix_out 'pkgs.libbpf')"
      export OA_LIBBPF_LIB="${OA_LIBBPF_LIB:-$libbpf_pkg/lib}"
      export OA_LIBBPF_INC="${OA_LIBBPF_INC:-$libbpf_pkg/include}"
    fi
    libdrm_dev="$(nix_out 'pkgs.libdrm.dev')"
    if [[ -d "$libdrm_dev/lib/pkgconfig" ]]; then
      export PKG_CONFIG_PATH="$libdrm_dev/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    fi
  fi
fi

echo "==> [1/6] Building oa-compositor & oa-session"
OA_COMPOSITOR_BUILD_DIR="$WORK/compositor" COAX="$COAX" "$REPO/linux/compositor/build.sh"
install -m 0755 "$WORK/compositor/oa-compositor" "$BIN_DIR/oa-compositor"
install -m 0755 "$REPO/linux/compositor/oa-session.sh" "$BIN_DIR/oa-session"
install -m 0644 "$REPO/linux/compositor/compositor-us.xkb" "$SHARE_DIR/compositor-us.xkb"

echo "==> [2/6] Building oa-signer & oa-signer-ctl"
OA_SIGNER_BUILD_DIR="$WORK/signer" COAX="$COAX" "$REPO/linux/signer/build.sh"
install -m 0755 "$WORK/signer/oa-signer" "$BIN_DIR/oa-signer"
install -m 0755 "$WORK/signer/oa-signer-ctl" "$BIN_DIR/oa-signer-ctl"

echo "==> [3/6] Building core daemons (oa-cpu-limits, oa-gpu-limits, oa-update)"
OUT_DIR="$WORK/daemons" COAX="$COAX" "$REPO/linux/daemons/build.sh"
install -m 0755 "$WORK/daemons/oa-cpu-limits" "$BIN_DIR/oa-cpu-limits"
install -m 0755 "$WORK/daemons/oa-gpu-limits" "$BIN_DIR/oa-gpu-limits"
install -m 0755 "$WORK/daemons/oa-update" "$BIN_DIR/oa-update"

echo "==> [4/6] Building VMM & isolation tools (oa-vmm, oa-egress-proxy, oa-vsockd)"
OA_VMM_BUILD_DIR="$WORK/vmm" COAX="$COAX" "$REPO/linux/vmm/build.sh"
install -m 0755 "$WORK/vmm/oa-vmm" "$BIN_DIR/oa-vmm"
install -m 0755 "$WORK/vmm/oa-egress-proxy" "$BIN_DIR/oa-egress-proxy"
install -m 0755 "$WORK/vmm/oa-vsockd" "$BIN_DIR/oa-vsockd"

echo "==> [5/6] Building media & input daemons (6 binaries)"
OA_MEDIA_BUILD_DIR="$WORK/media" COAX="$COAX" "$REPO/linux/daemons/build_media.sh"
for b in oa-camera-serve oa-hands oa-screen-record oa-recording-hud oa-presentation-mode oa-dictate; do
  install -m 0755 "$WORK/media/$b" "$BIN_DIR/$b"
done

echo "==> [6/6] Building BPF objects & oa-bpf-loader"
OA_BPF_BUILD_DIR="$WORK/bpf" COAX="$COAX" "$REPO/linux/bpf/build.sh"
install -m 0644 "$WORK/bpf/lsm-policy.kv" "$SHARE_DIR/lsm-policy.kv"
if [[ "$(uname -s)" == "Linux" ]]; then
  install -m 0755 "$WORK/bpf/oa-bpf-loader" "$BIN_DIR/oa-bpf-loader"
  install -m 0644 "$WORK/bpf/oa_sched_ext.bpf.o" "$SHARE_DIR/oa_sched_ext.bpf.o"
  install -m 0644 "$WORK/bpf/oa_lsm.bpf.o" "$SHARE_DIR/oa_lsm.bpf.o"
fi

# Verify every expected workstation artifact is present.
expected_bins=(
  oa-compositor
  oa-session
  oa-signer
  oa-signer-ctl
  oa-cpu-limits
  oa-gpu-limits
  oa-update
  oa-vmm
  oa-egress-proxy
  oa-vsockd
  oa-camera-serve
  oa-hands
  oa-screen-record
  oa-recording-hud
  oa-presentation-mode
  oa-dictate
)
if [[ "$(uname -s)" == "Linux" ]]; then
  expected_bins+=(oa-bpf-loader)
fi

for b in "${expected_bins[@]}"; do
  if [[ ! -x "$BIN_DIR/$b" ]]; then
    echo "FAIL: missing executable $BIN_DIR/$b" >&2
    exit 1
  fi
done

expected_data=(compositor-us.xkb lsm-policy.kv)
if [[ "$(uname -s)" == "Linux" ]]; then
  expected_data+=(oa_sched_ext.bpf.o oa_lsm.bpf.o)
fi
for d in "${expected_data[@]}"; do
  if [[ ! -r "$SHARE_DIR/$d" ]]; then
    echo "FAIL: missing data artifact $SHARE_DIR/$d" >&2
    exit 1
  fi
done

# On Linux, ensure zero unresolved dynamic libraries across all ELF binaries.
if [[ "$(uname -s)" == "Linux" ]] && command -v ldd >/dev/null 2>&1; then
  for b in "${expected_bins[@]}"; do
    [[ "$b" == "oa-session" ]] && continue
    ldd_out="$(ldd "$BIN_DIR/$b" 2>&1 || true)"
    if grep -q "not found" <<< "$ldd_out"; then
      echo "FAIL: unresolved dynamic library in $BIN_DIR/$b:" >&2
      echo "$ldd_out" >&2
      exit 1
    fi
  done
fi

echo "==> Built OpenAgents OS workstation bundle in $OUT_DIR:"
ls -lh "$BIN_DIR" "$SHARE_DIR"
