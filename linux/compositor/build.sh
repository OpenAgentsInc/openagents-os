#!/usr/bin/env bash
# Firm reason: 5 (thin build wrapper invoking ./coax/bin/coax c and host C11 compiler for oa-compositor with Linux DRM/KMS headers)
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
plat="$repo/coax/platform"
out_dir="${OA_COMPOSITOR_BUILD_DIR:-$repo/build}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax compiler at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

mkdir -p "$out_dir"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cflags=(-std=c11 -O2 -ffp-contract=off -fno-fast-math -fno-builtin-pow)
if [[ "$(uname -s)" == Darwin ]]; then
  cc=(/usr/bin/clang -D_DARWIN_C_SOURCE)
  libs=(-lm)
else
  cc=("${CC:-cc}" -D_DEFAULT_SOURCE -D_GNU_SOURCE)
  libs=(-lpthread -lm)
  if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libdrm 2>/dev/null; then
    # shellcheck disable=SC2207
    cflags+=($(pkg-config --cflags libdrm))
  fi
fi

pkgs=(--pkg "coax=$repo/coax/lib" --pkg "os=$repo/core")

echo "==> emitting C for oa-compositor"
"$coax" c "$here/oa-compositor.coax" --library "${pkgs[@]}" --run-steps 100000000 > "$work/oa-compositor.c"

echo "==> compiling $out_dir/oa-compositor"
"${cc[@]}" "${cflags[@]}" -I"$work" -I"$plat" -I"$here" \
  -o "$out_dir/oa-compositor" \
  "$work/oa-compositor.c" \
  "$plat/tool-native.c" \
  "$here/compositor_boundary.c" \
  "${libs[@]}"

chmod +x "$here/oa-session.sh"
echo "built: $out_dir/oa-compositor"
