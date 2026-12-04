#!/usr/bin/env bash
# Firm reason: 5 (cross-compile driver for M7 seL4 Microkit prototype: coax --freestanding --no-float, aarch64-none-elf clang, llvm-nm 0-libc check, ld.lld, and microkit loader.img)
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd -P)"
ROOT="$(cd "$DIR/../.." && pwd -P)"
OUT_DIR="${OUT_DIR:-$DIR/build}"
COAX="${COAX:-$ROOT/coax/bin/coax}"
MICROKIT_VERSION="${MICROKIT_VERSION:-2.4.0}"
MICROKIT_BOARD="${MICROKIT_BOARD:-qemu_virt_aarch64}"
MICROKIT_CONFIG="${MICROKIT_CONFIG:-debug}"

# Official seL4 Foundation Microkit 2.4.0 release SHA-256 digests.
SDK_SHA256_LINUX_X86_64="10bc305713965a01e52b6c7567cea4952b0cc4dde4befa2e6e72b8dce2715f6b"
SDK_SHA256_MACOS_AARCH64=""

find_tool() {
  local preferred="$1"
  shift
  if [[ -n "$preferred" && -x "$preferred" ]]; then
    echo "$preferred"
    return 0
  fi
  local p
  for p in "$@"; do
    if [[ -x "$p" ]]; then
      echo "$p"
      return 0
    fi
  done
  return 1
}

CLANG="$(find_tool "${CLANG:-}" /opt/homebrew/opt/llvm/bin/clang "$(command -v clang || true)")" || {
  echo "research/sel4/build.sh: missing clang" >&2
  exit 1
}
LLD="$(find_tool "${LLD:-}" /opt/homebrew/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld "$(command -v ld.lld || true)")" || {
  echo "research/sel4/build.sh: missing ld.lld" >&2
  exit 1
}
NM="$(find_tool "${NM:-}" /opt/homebrew/opt/llvm/bin/llvm-nm "$(command -v llvm-nm || true)" "$(command -v nm || true)")" || {
  echo "research/sel4/build.sh: missing llvm-nm" >&2
  exit 1
}
SIZE_BIN="$(find_tool "${LLVM_SIZE:-}" /opt/homebrew/opt/llvm/bin/llvm-size "$(command -v llvm-size || true)" "$(command -v size || true)" || true)"

mkdir -p "$OUT_DIR"

# ---- Step 1: Emit & verify freestanding Coax C11 (zero libc, zero float) ----
# Supports SKIP_COAX=1 when pre-emitted freestanding C sources are supplied in OUT_DIR
# (e.g., cross-building on a Linux host whose Coax binary is built separately).
if [[ "${SKIP_COAX:-0}" != "1" ]]; then
  [[ -x "$COAX" ]] || { echo "research/sel4/build.sh: missing coax compiler at $COAX" >&2; exit 1; }

  echo "==> [1/5] Coax check & unit tests on oa_signer_core.coax and oa_virtio_pd.coax"
  (cd "$ROOT" && "$COAX" check research/sel4/oa_signer_core.coax)
  (cd "$ROOT" && "$COAX" test research/sel4/oa_signer_core.coax --only "freestanding seL4")
  (cd "$ROOT" && "$COAX" check research/sel4/oa_virtio_pd.coax)
  (cd "$ROOT" && "$COAX" test research/sel4/oa_virtio_pd.coax)

  echo "==> [2/5] Emitting freestanding C11 (--freestanding --no-float)"
  (cd "$ROOT" && "$COAX" c research/sel4/oa_signer_core.coax --freestanding --no-float) > "$OUT_DIR/oa_signer_core.c"
  (cd "$ROOT" && "$COAX" c research/sel4/oa_virtio_pd.coax --freestanding --no-float) > "$OUT_DIR/oa_virtio_pd.c"
else
  [[ -f "$OUT_DIR/oa_signer_core.c" ]] || { echo "SKIP_COAX=1 requires $OUT_DIR/oa_signer_core.c" >&2; exit 1; }
  [[ -f "$OUT_DIR/oa_virtio_pd.c" ]] || { echo "SKIP_COAX=1 requires $OUT_DIR/oa_virtio_pd.c" >&2; exit 1; }
fi

# Verify emitted C uses strictly ISO C11 freestanding headers (<stddef.h>, <stdint.h>, <stdbool.h>) and 0 libc calls.
for cf in "$OUT_DIR/oa_signer_core.c" "$OUT_DIR/oa_virtio_pd.c"; do
  BAD_INC="$(grep -E '^#include ' "$cf" | grep -Ev '^#include <(stddef|stdint|stdbool)\.h>$' || true)"
  if [[ -n "$BAD_INC" ]]; then
    echo "research/sel4/build.sh: forbidden non-freestanding #include in $cf:" >&2
    printf '  %s\n' "$BAD_INC" >&2
    exit 1
  fi
done

# ---- Step 2: Locate (or fetch verified official) seL4 Microkit SDK ----
TMP_SDK_DIR=""
cleanup_tmp_sdk() {
  if [[ -n "$TMP_SDK_DIR" && -d "$TMP_SDK_DIR" ]]; then
    rm -rf "$TMP_SDK_DIR"
  fi
}
trap cleanup_tmp_sdk EXIT

resolve_microkit_sdk() {
  if [[ -n "${MICROKIT_SDK:-}" && -d "$MICROKIT_SDK/board/$MICROKIT_BOARD/$MICROKIT_CONFIG" ]]; then
    echo "$MICROKIT_SDK"
    return 0
  fi

  local os arch asset expected_sha=""
  os="$(uname -s)"
  arch="$(uname -m)"
  if [[ "$os" == "Linux" && "$arch" == "x86_64" ]]; then
    asset="microkit-sdk-${MICROKIT_VERSION}-linux-x86-64.tar.gz"
    expected_sha="$SDK_SHA256_LINUX_X86_64"
  elif [[ "$os" == "Linux" && ("$arch" == "aarch64" || "$arch" == "arm64") ]]; then
    asset="microkit-sdk-${MICROKIT_VERSION}-linux-aarch64.tar.gz"
  elif [[ "$os" == "Darwin" && "$arch" == "arm64" ]]; then
    asset="microkit-sdk-${MICROKIT_VERSION}-macos-aarch64.tar.gz"
    expected_sha="$SDK_SHA256_MACOS_AARCH64"
  elif [[ "$os" == "Darwin" && "$arch" == "x86_64" ]]; then
    asset="microkit-sdk-${MICROKIT_VERSION}-macos-x86-64.tar.gz"
  else
    echo "research/sel4/build.sh: unsupported host $os/$arch (set MICROKIT_SDK manually)" >&2
    return 1
  fi

  local cache_root="${MICROKIT_CACHE_DIR:-}"
  if [[ -n "$cache_root" && -d "$cache_root/microkit-sdk-${MICROKIT_VERSION}/board/$MICROKIT_BOARD/$MICROKIT_CONFIG" ]]; then
    echo "$cache_root/microkit-sdk-${MICROKIT_VERSION}"
    return 0
  fi

  local work_dir
  if [[ -n "$cache_root" ]]; then
    mkdir -p "$cache_root"
    work_dir="$cache_root"
  else
    TMP_SDK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/oaos-m7-sdk.XXXXXX")"
    work_dir="$TMP_SDK_DIR"
  fi

  local url="https://github.com/seL4/microkit/releases/download/${MICROKIT_VERSION}/${asset}"
  local tgz="$work_dir/${asset}"
  echo "==> Downloading official seL4 Microkit SDK ${MICROKIT_VERSION} (${asset})" >&2
  curl -fsSL --max-time 60 "$url" -o "$tgz"

  if [[ -n "$expected_sha" ]]; then
    local got_sha
    if command -v sha256sum >/dev/null 2>&1; then
      got_sha="$(sha256sum "$tgz" | awk '{print $1}')"
    else
      got_sha="$(shasum -a 256 "$tgz" | awk '{print $1}')"
    fi
    if [[ "$got_sha" != "$expected_sha" ]]; then
      echo "research/sel4/build.sh: SHA-256 mismatch for $asset: got $got_sha, want $expected_sha" >&2
      return 1
    fi
  fi

  tar -xzf "$tgz" -C "$work_dir"
  rm -f "$tgz"
  echo "$work_dir/microkit-sdk-${MICROKIT_VERSION}"
}

SDK_DIR="$(resolve_microkit_sdk)"
BOARD_DIR="$SDK_DIR/board/$MICROKIT_BOARD/$MICROKIT_CONFIG"
MICROKIT_TOOL="$SDK_DIR/bin/microkit"

[[ -x "$MICROKIT_TOOL" ]] || { echo "research/sel4/build.sh: missing microkit binary at $MICROKIT_TOOL" >&2; exit 1; }
[[ -d "$BOARD_DIR/include" && -f "$BOARD_DIR/lib/libmicrokit.a" ]] || {
  echo "research/sel4/build.sh: invalid Microkit board dir $BOARD_DIR" >&2
  exit 1
}

# ---- Step 3: Cross-compile Coax freestanding C & Microkit PD shims to aarch64-none-elf ----
echo "==> [3/5] Cross-compiling freestanding Coax & PD shims to aarch64-none-elf"
CFLAGS_COAX=(
  -target aarch64-none-elf
  -mstrict-align
  -std=c11
  -nostdlib
  -ffreestanding
  -fno-stack-protector
  -fno-builtin
  -O2
)

CFLAGS_PD=(
  -target aarch64-none-elf
  -mstrict-align
  -std=gnu11
  -nostdlib
  -ffreestanding
  -fno-stack-protector
  -fno-builtin
  -O2
  -Wall
  -Wextra
  -Wno-unused-function
  -Werror
  -isystem "$BOARD_DIR/include"
  "-I$DIR"
)

"$CLANG" "${CFLAGS_COAX[@]}" -c "$OUT_DIR/oa_signer_core.c" -o "$OUT_DIR/oa_signer_core.o"
"$CLANG" "${CFLAGS_COAX[@]}" -c "$OUT_DIR/oa_virtio_pd.c" -o "$OUT_DIR/oa_virtio_pd.o"

# Verify 0 libc undefined symbols in freestanding Coax objects via llvm-nm -u.
# Only coax_os_trap and ISO-C11 freestanding compiler-rt mem* lowering symbols are allowed.
ALLOWED_COAX_RE='^(coax_os_trap|memcpy|memset|memmove|memcmp)$'
for obj in "$OUT_DIR/oa_signer_core.o" "$OUT_DIR/oa_virtio_pd.o"; do
  UNDEF="$("$NM" -u "$obj" | awk '{print $NF}' | sort -u)"
  BAD="$(printf '%s\n' "$UNDEF" | grep -Ev "$ALLOWED_COAX_RE" | sed '/^$/d' || true)"
  if [[ -n "$BAD" ]]; then
    echo "research/sel4/build.sh: unexpected libc/undefined symbols in $obj:" >&2
    printf '  %s\n' $BAD >&2
    exit 1
  fi
  echo "  0-libc verified ($(basename "$obj")): $(printf '%s ' $UNDEF)"
done

"$CLANG" "${CFLAGS_PD[@]}" -c "$DIR/signer_pd.c" -o "$OUT_DIR/signer_pd.o"
"$CLANG" "${CFLAGS_PD[@]}" -c "$DIR/virtio_pd.c" -o "$OUT_DIR/virtio_pd.o"
"$CLANG" "${CFLAGS_PD[@]}" -c "$DIR/guest_client_pd.c" -o "$OUT_DIR/guest_client_pd.o"

# ---- Step 4: Link all 3 seL4 Protection Domain ELFs (zero libc, -nostdlib) ----
echo "==> [4/5] Linking oa_signer.elf, oa_virtio.elf, guest_client.elf against libmicrokit.a"
LDFLAGS=("-L$BOARD_DIR/lib" "-lmicrokit" "-Tmicrokit.ld")

"$LLD" "$OUT_DIR/signer_pd.o" "$OUT_DIR/oa_signer_core.o" "${LDFLAGS[@]}" -o "$OUT_DIR/oa_signer.elf"
"$LLD" "$OUT_DIR/virtio_pd.o" "$OUT_DIR/oa_virtio_pd.o" "${LDFLAGS[@]}" -o "$OUT_DIR/oa_virtio.elf"
"$LLD" "$OUT_DIR/guest_client_pd.o" "${LDFLAGS[@]}" -o "$OUT_DIR/guest_client.elf"

for elf in "$OUT_DIR/oa_signer.elf" "$OUT_DIR/oa_virtio.elf" "$OUT_DIR/guest_client.elf"; do
  UNDEF_ELF="$("$NM" -u "$elf" | sed '/^$/d' || true)"
  if [[ -n "$UNDEF_ELF" ]]; then
    echo "research/sel4/build.sh: linked ELF $elf has unresolved symbols:" >&2
    printf '%s\n' "$UNDEF_ELF" >&2
    exit 1
  fi
done
echo "  all 3 linked PD ELFs verified: 0 unresolved symbols, 0 libc"

if [[ -n "$SIZE_BIN" ]]; then
  "$SIZE_BIN" "$OUT_DIR/oa_signer.elf" "$OUT_DIR/oa_virtio.elf" "$OUT_DIR/guest_client.elf"
fi

# ---- Step 5: Build bootable seL4 Microkit loader.img & CapDL report.txt ----
echo "==> [5/5] Invoking microkit to generate seL4 loader.img ($MICROKIT_BOARD/$MICROKIT_CONFIG)"
"$MICROKIT_TOOL" "$DIR/openagents_sel4.system" \
  --search-path "$OUT_DIR" \
  --board "$MICROKIT_BOARD" \
  --config "$MICROKIT_CONFIG" \
  -o "$OUT_DIR/loader.img" \
  -r "$OUT_DIR/report.txt"

ls -lh "$OUT_DIR/oa_signer.elf" "$OUT_DIR/oa_virtio.elf" "$OUT_DIR/guest_client.elf" "$OUT_DIR/loader.img"
