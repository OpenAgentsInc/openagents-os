#!/usr/bin/env bash
# Firm reason: 5 (thin native build wrapper compiling bare/tools/pack_coaxgpu.coax via ./coax/bin/coax lib --release and linking platform shims)
set -euo pipefail

repo="$(cd "$(dirname "$0")/../.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
plat="$repo/coax/platform"
out_dir="${OUT_DIR:-$repo/build}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

mkdir -p "$out_dir"

if [[ "$(uname -s)" == Darwin ]]; then
  cc=("${CC:-/usr/bin/clang}" -D_DARWIN_C_SOURCE)
  libs=(-framework Security -framework CoreFoundation -lm)
else
  cc=("${CC:-gcc}" -D_DEFAULT_SOURCE)
  libs=(-lpthread -lm)
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

echo "==> building pack-coaxgpu (bare/tools/pack_coaxgpu.coax)"
(
  cd "$repo"
  "$coax" lib bare/tools/pack_coaxgpu.coax -o "$work/pack-coaxgpu.o" --release
)
"${cc[@]}" -std=c11 -O2 -I"$plat" -o "$out_dir/pack-coaxgpu" \
  "$work/pack-coaxgpu.o" "$plat/tool-native.c" "$plat/store-file-native.c" "${libs[@]}"

echo "Built $out_dir/pack-coaxgpu"
