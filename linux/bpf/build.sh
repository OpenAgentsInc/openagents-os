#!/usr/bin/env bash
# Firm reason: 5 (thin BPF build orchestrator invoking ./coax/bin/coax c --bpf, Clang -target bpf, bpftool vmlinux.h dump, and libbpf loader compilation)
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
out_dir="${OA_BPF_BUILD_DIR:-$repo/build/bpf}"
mkdir -p "$out_dir"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

find_clang() {
  if [[ -n "${OA_BPF_CLANG:-}" && -x "${OA_BPF_CLANG}" ]]; then
    echo "$OA_BPF_CLANG"
    return 0
  fi
  if [[ -x "/opt/homebrew/opt/llvm/bin/clang" ]]; then
    echo "/opt/homebrew/opt/llvm/bin/clang"
    return 0
  fi
  if command -v clang >/dev/null 2>&1; then
    command -v clang
    return 0
  fi
  local nix_clang
  nix_clang="$(ls -1 /nix/store/*-clang-*/bin/clang 2>/dev/null | head -n 1 || true)"
  if [[ -n "$nix_clang" && -x "$nix_clang" ]]; then
    echo "$nix_clang"
    return 0
  fi
  echo "error: clang with BPF target support not found" >&2
  exit 2
}

clang_bin="$(find_clang)"
cd "$repo"

echo "==> [1/4] Coax --bpf policy & hook C emission"
"$coax" c core/policy/sched-ext-policy.coax --bpf > "$out_dir/sched_ext_policy_bpf.c"
"$coax" c core/policy/lsm-policy.coax --bpf > "$out_dir/lsm_policy_bpf.c"
"$coax" c linux/bpf/oa-sched-ext.coax --bpf > "$out_dir/oa_sched_ext_coax.c"
"$coax" c linux/bpf/oa-lsm.coax --bpf > "$out_dir/oa_lsm_coax.c"

echo "==> [2/4] Standalone Coax --bpf -> ELF64-BPF object compilation (-Wall -Wextra -Werror)"
"$clang_bin" -target bpf -O2 -g -Wall -Wextra -Werror -c "$out_dir/sched_ext_policy_bpf.c" -o "$out_dir/sched_ext_policy_bpf.o"
"$clang_bin" -target bpf -O2 -g -Wall -Wextra -Werror -c "$out_dir/lsm_policy_bpf.c" -o "$out_dir/lsm_policy_bpf.o"
"$clang_bin" -target bpf -O2 -g -Wall -Wextra -Werror -c "$out_dir/oa_sched_ext_coax.c" -o "$out_dir/oa_sched_ext_coax.bpf.o"
"$clang_bin" -target bpf -O2 -g -Wall -Wextra -Werror -c "$out_dir/oa_lsm_coax.c" -o "$out_dir/oa_lsm_coax.bpf.o"

echo "==> [3/4] Generating host.coax -> oa-lsm policy map table"
"$coax" run linux/bpf/gen_lsm_policy.coax > "$out_dir/lsm-policy.kv"
cat "$out_dir/lsm-policy.kv"

if [[ "$(uname -s)" != Linux ]]; then
  echo "==> [4/4] Skipping Linux vmlinux.h / libbpf kernel object link on $(uname -s)"
  echo "BUILT standalone Coax --bpf objects in $out_dir"
  exit 0
fi

echo "==> [4/4] Building Linux BTF-typed oa_sched_ext.bpf.o, oa_lsm.bpf.o, and oa-bpf-loader"
bpftool_bin="${OA_BPFTOOL:-$(command -v bpftool || ls -1 /nix/store/*bpftools*/bin/bpftool 2>/dev/null | head -n 1 || true)}"
if [[ -z "$bpftool_bin" || ! -x "$bpftool_bin" ]]; then
  echo "error: bpftool not found on Linux host (set OA_BPFTOOL or use nix-shell -p bpftools)" >&2
  exit 2
fi
btf_vmlinux="${OA_VMLINUX_BTF:-/sys/kernel/btf/vmlinux}"
if [[ ! -r "$btf_vmlinux" ]]; then
  echo "error: kernel BTF not readable at $btf_vmlinux" >&2
  exit 2
fi

"$bpftool_bin" btf dump file "$btf_vmlinux" format c > "$out_dir/vmlinux.h"

libbpf_inc="${OA_LIBBPF_INC:-}"
libbpf_lib="${OA_LIBBPF_LIB:-}"
if [[ -z "$libbpf_inc" || -z "$libbpf_lib" ]]; then
  if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libbpf 2>/dev/null; then
    [[ -z "$libbpf_inc" ]] && libbpf_inc="$(pkg-config --variable=includedir libbpf)"
    [[ -z "$libbpf_lib" ]] && libbpf_lib="$(pkg-config --variable=libdir libbpf)"
  fi
fi
if [[ -z "$libbpf_lib" ]]; then
  for cand in /nix/store/*-libbpf-*/lib/libbpf.so; do
    [[ -f "$cand" ]] || continue
    if command -v readelf >/dev/null 2>&1; then
      readelf -h "$cand" 2>/dev/null | grep -q "ELF64" || continue
    fi
    libbpf_lib="$(dirname "$cand")"
    [[ -z "$libbpf_inc" ]] && libbpf_inc="$(dirname "$libbpf_lib")/include"
    break
  done
fi
if [[ -z "$libbpf_inc" ]]; then
  if [[ -f /usr/include/bpf/libbpf.h ]]; then
    libbpf_inc="/usr/include"
  else
    libbpf_inc="$(ls -1d /nix/store/*-libbpf-*/include 2>/dev/null | head -n 1 || true)"
  fi
fi
if [[ -z "$libbpf_inc" || ! -f "$libbpf_inc/bpf/libbpf.h" ]]; then
  echo "error: libbpf headers not found (set OA_LIBBPF_INC)" >&2
  exit 2
fi

arch_flag="-D__TARGET_ARCH_x86"
case "$(uname -m)" in
  aarch64|arm64) arch_flag="-D__TARGET_ARCH_arm64" ;;
esac

"$clang_bin" -target bpf -O2 -g "$arch_flag" -DOA_BPF_TARGET_SCHED_EXT \
  -Wall -Wextra -Werror -Wno-unused-parameter \
  -I"$here/vmlinux_compat" -I"$out_dir" -I"$here" -I"$libbpf_inc" \
  -c "$here/oa_bpf_glue.c" -o "$out_dir/oa_sched_ext.bpf.o"

"$clang_bin" -target bpf -O2 -g "$arch_flag" -DOA_BPF_TARGET_LSM \
  -Wall -Wextra -Werror -Wno-unused-parameter \
  -I"$here/vmlinux_compat" -I"$out_dir" -I"$here" -I"$libbpf_inc" \
  -c "$here/oa_bpf_glue.c" -o "$out_dir/oa_lsm.bpf.o"

host_cc="${CC:-cc}"
extra_ld=()
if [[ -n "$libbpf_lib" && -d "$libbpf_lib" ]]; then
  extra_ld+=(-L"$libbpf_lib" -Wl,-rpath,"$libbpf_lib")
fi
"$host_cc" -std=c11 -O2 -Wall -Wextra -Werror \
  -I"$here" -I"$libbpf_inc" \
  "$here/oa-bpf-loader.c" \
  "${extra_ld[@]}" -lbpf -lpthread \
  -o "$out_dir/oa-bpf-loader"

echo "BUILT Linux BPF objects & loader in $out_dir:"
ls -lh "$out_dir/oa_sched_ext.bpf.o" "$out_dir/oa_lsm.bpf.o" "$out_dir/oa-bpf-loader" "$out_dir/lsm-policy.kv"
