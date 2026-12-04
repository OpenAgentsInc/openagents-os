#!/usr/bin/env bash
# Firm reason: 5 (thin native build wrapper compiling Coax daemons via ./coax/bin/coax lib --release and linking coax/platform/*-native.c shims)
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

build_daemon() {
  local name="$1"
  local src="$2"
  shift 2
  local shims=("$@")

  echo "==> building $name ($src)"
  (
    cd "$repo"
    "$coax" lib "$src" -o "$work/$name.o" --release
  )
  "${cc[@]}" -std=c11 -O2 -I"$plat" -o "$out_dir/$name" \
    "$work/$name.o" "${shims[@]}" "${libs[@]}"
}

build_daemon oa-cpu-limits linux/daemons/oa-cpu-limits.coax \
  "$plat/tool-native.c" "$plat/store-file-native.c"

build_daemon oa-gpu-limits linux/daemons/oa-gpu-limits.coax \
  "$plat/tool-native.c" "$plat/store-file-native.c" "$plat/process-native.c"

build_daemon oa-update linux/daemons/oa-update.coax \
  "$plat/tool-native.c" "$plat/store-file-native.c" "$plat/process-native.c"

echo "Built daemons in $out_dir:"
ls -lh "$out_dir/oa-cpu-limits" "$out_dir/oa-gpu-limits" "$out_dir/oa-update"
