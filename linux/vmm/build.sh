#!/usr/bin/env bash
# Firm reason: 5 (thin build wrapper invoking ./coax/bin/coax c and host C11 compiler for oa-vmm, oa-egress-proxy, and guest oa-vsockd)
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
plat="$repo/coax/platform"
out_dir="${OA_VMM_BUILD_DIR:-$repo/build}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax compiler at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

mkdir -p "$out_dir"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

if [[ "$(uname -s)" == Darwin ]]; then
  cc=(/usr/bin/clang -D_DARWIN_C_SOURCE)
  libs=(-lm)
else
  cc=("${CC:-cc}" -D_DEFAULT_SOURCE -D_GNU_SOURCE)
  libs=(-lpthread -lm)
fi

pkgs=(--pkg "coax=$repo/coax/lib" --pkg "os=$repo/core")
cflags=(-std=c11 -O2 -ffp-contract=off -fno-fast-math -fno-builtin-pow)

echo "==> emitting C for oa-vmm"
"$coax" c "$here/oa-vmm.coax" --library "${pkgs[@]}" --run-steps 100000000 > "$work/oa-vmm.c"

echo "==> emitting C for oa-egress-proxy"
"$coax" c "$here/oa-egress-proxy.coax" --library "${pkgs[@]}" --run-steps 100000000 > "$work/oa-egress-proxy.c"

echo "==> compiling $out_dir/oa-vmm"
"${cc[@]}" "${cflags[@]}" -I"$work" -I"$plat" -I"$here" \
  -o "$out_dir/oa-vmm" \
  "$work/oa-vmm.c" \
  "$plat/tool-native.c" \
  "$here/vmm_boundary.c" \
  "${libs[@]}"

echo "==> compiling $out_dir/oa-egress-proxy"
"${cc[@]}" "${cflags[@]}" -I"$work" -I"$plat" -I"$here" \
  -o "$out_dir/oa-egress-proxy" \
  "$work/oa-egress-proxy.c" \
  "$plat/tool-native.c" \
  "$here/vmm_boundary.c" \
  "${libs[@]}"

echo "==> compiling $out_dir/oa-vsockd"
if [[ "$(uname -s)" == Linux ]]; then
  if command -v musl-gcc >/dev/null 2>&1; then
    musl-gcc -std=c11 -O2 -static -o "$out_dir/oa-vsockd" "$here/oa-vsockd.c"
  elif "${cc[@]}" -std=c11 -O2 -static -o "$out_dir/oa-vsockd" "$here/oa-vsockd.c" 2>/dev/null; then
    :
  else
    "${cc[@]}" -std=c11 -O2 -o "$out_dir/oa-vsockd" "$here/oa-vsockd.c"
  fi
else
  "${cc[@]}" -std=c11 -O2 -o "$out_dir/oa-vsockd" "$here/oa-vsockd.c"
fi

echo "built: $out_dir/oa-vmm, $out_dir/oa-egress-proxy, $out_dir/oa-vsockd"
