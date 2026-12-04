#!/usr/bin/env bash
# Firm reason: 5 (thin native build wrapper compiling the 6 M5 media & input Coax daemons via ./coax/bin/coax c and host C11 compiler)
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
plat="$repo/coax/platform"
out_dir="${OA_MEDIA_BUILD_DIR:-$repo/build}"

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

build_media() {
  local name="$1"
  local src="$here/$name.coax"
  echo "==> emitting C for $name"
  "$coax" c "$src" --library "${pkgs[@]}" --run-steps 100000000 > "$work/$name.c"
  echo "==> compiling $out_dir/$name"
  "${cc[@]}" "${cflags[@]}" -I"$work" -I"$plat" -I"$here" \
    -o "$out_dir/$name" \
    "$work/$name.c" \
    "$plat/tool-native.c" \
    "$here/oa_media_boundary.c" \
    "${libs[@]}"
}

for d in oa-camera-serve oa-hands oa-screen-record oa-recording-hud oa-presentation-mode oa-dictate; do
  build_media "$d"
done

echo "Built 6 M5 media daemons in $out_dir"
