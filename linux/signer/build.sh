#!/usr/bin/env bash
# Firm reason: 5 (thin build wrapper invoking ./coax/bin/coax c and host C11 compiler for oa-signer and oa-signer-ctl)
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
plat="$repo/coax/platform"
out_dir="${OA_SIGNER_BUILD_DIR:-$repo/build}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax compiler at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

mkdir -p "$out_dir"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

if [[ "$(uname -s)" == Darwin ]]; then
  cc=(/usr/bin/clang -D_DARWIN_C_SOURCE)
  libs=(-framework Security -framework CoreFoundation -lm)
else
  cc=("${CC:-cc}" -D_DEFAULT_SOURCE -D_GNU_SOURCE)
  libs=(-lpthread -lm)
fi

pkgs=(--pkg "coax=$repo/coax/lib" --pkg "os=$repo/core")
cflags=(-std=c11 -O2 -ffp-contract=off -fno-fast-math -fno-builtin-pow)

echo "==> emitting C for entropy policy"
"$coax" c "$repo/coax/lib/crypto/entropy.coax" --library --header "$work/entropy-policy.h" > "$work/entropy.c"

echo "==> emitting C for oa-signer"
"$coax" c "$here/oa-signer.coax" --library "${pkgs[@]}" --run-steps 100000000 > "$work/oa-signer.c"

echo "==> emitting C for oa-signer-ctl"
"$coax" c "$here/oa-signer-ctl.coax" --library "${pkgs[@]}" --run-steps 100000000 > "$work/oa-signer-ctl.c"

echo "==> compiling $out_dir/oa-signer"
"${cc[@]}" "${cflags[@]}" -I"$work" -I"$plat" -I"$here" \
  -o "$out_dir/oa-signer" \
  "$work/oa-signer.c" \
  "$work/entropy.c" \
  "$plat/tool-native.c" \
  "$plat/entropy-native.c" \
  "$plat/entropy-foreign.c" \
  "$here/tpm2_boundary.c" \
  "${libs[@]}"

echo "==> compiling $out_dir/oa-signer-ctl"
"${cc[@]}" "${cflags[@]}" -I"$work" -I"$plat" -I"$here" \
  -o "$out_dir/oa-signer-ctl" \
  "$work/oa-signer-ctl.c" \
  "$plat/tool-native.c" \
  "$here/tpm2_boundary.c" \
  "${libs[@]}"

echo "built: $out_dir/oa-signer and $out_dir/oa-signer-ctl"
