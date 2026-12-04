#!/usr/bin/env bash
# Firm reason: 3 (cross-compile toolchain driver invoking coax --freestanding, clang PE32+, lld-link, and llvm-nm symbol verification)
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd -P)"
ROOT="$(cd "$DIR/../.." && pwd -P)"
OUT_DIR="${OUT_DIR:-$DIR/build}"
COAX="${COAX:-$ROOT/coax/bin/coax}"

if [[ -x /opt/homebrew/opt/llvm/bin/clang ]]; then
  CLANG="${CLANG:-/opt/homebrew/opt/llvm/bin/clang}"
else
  CLANG="${CLANG:-$(command -v clang)}"
fi

if [[ -x /opt/homebrew/bin/lld-link ]]; then
  LLD_LINK="${LLD_LINK:-/opt/homebrew/bin/lld-link}"
elif [[ -x /opt/homebrew/opt/lld/bin/lld-link ]]; then
  LLD_LINK="${LLD_LINK:-/opt/homebrew/opt/lld/bin/lld-link}"
else
  LLD_LINK="${LLD_LINK:-$(command -v lld-link)}"
fi

if [[ -x /opt/homebrew/opt/llvm/bin/llvm-nm ]]; then
  NM="${NM:-/opt/homebrew/opt/llvm/bin/llvm-nm}"
else
  NM="${NM:-$(command -v llvm-nm || command -v nm)}"
fi

[[ -x "$COAX" ]] || { echo "bare/boot/build.sh: missing coax compiler at $COAX" >&2; exit 1; }
[[ -x "$CLANG" ]] || { echo "bare/boot/build.sh: missing clang at $CLANG" >&2; exit 1; }
[[ -x "$LLD_LINK" ]] || { echo "bare/boot/build.sh: missing lld-link at $LLD_LINK" >&2; exit 1; }

mkdir -p "$OUT_DIR"

# 1. Run Coax #test checks on bare/boot/main.coax first.
(cd "$ROOT" && "$COAX" test bare/boot/main.coax)

# 2. Emit freestanding C11 (zero libc, zero float) using repo-relative path for reproducible trap locations.
(cd "$ROOT" && "$COAX" c bare/boot/main.coax --freestanding --no-float) > "$OUT_DIR/main.c"

CFLAGS=(
  -target x86_64-unknown-windows
  -std=c11
  -ffreestanding
  -fno-stack-protector
  -mno-red-zone
  -mno-stack-arg-probe
  -fno-builtin
  -O2
)

# 3. Compile Coax freestanding C and verify 0 undefined libc symbols.
"$CLANG" "${CFLAGS[@]}" -c "$OUT_DIR/main.c" -o "$OUT_DIR/main.o"
UNDEF_COAX="$("$NM" -u "$OUT_DIR/main.o" | awk '{print $NF}' | sort -u)"
ALLOWED_RE='^(coax_os_trap|com1_putc|gop_put_pixel|gop_get_pixel)$'
BAD_COAX="$(printf '%s\n' "$UNDEF_COAX" | grep -Ev "$ALLOWED_RE" | sed '/^$/d' || true)"
if [[ -n "$BAD_COAX" ]]; then
  echo "bare/boot/build.sh: unexpected undefined symbols in main.o:" >&2
  printf '  %s\n' $BAD_COAX >&2
  exit 1
fi
echo "bare/boot/build.sh: main.o undefined symbols verified (0 libc):"
printf '  %s\n' $UNDEF_COAX

# 4. Compile UEFI entry (normal and trap self-test variants) and verify 0 undefined libc symbols.
"$CLANG" "${CFLAGS[@]}" -DOA_BARE_TEST_TRAP=0 -c "$DIR/efi_entry.c" -o "$OUT_DIR/efi_entry.o"
"$CLANG" "${CFLAGS[@]}" -DOA_BARE_TEST_TRAP=1 -c "$DIR/efi_entry.c" -o "$OUT_DIR/efi_entry_trap.o"

UNDEF_EFI="$("$NM" -u "$OUT_DIR/efi_entry.o" | awk '{print $NF}' | sort -u)"
BAD_EFI="$(printf '%s\n' "$UNDEF_EFI" | grep -Ev '^oa_bare_main$' | sed '/^$/d' || true)"
if [[ -n "$BAD_EFI" ]]; then
  echo "bare/boot/build.sh: unexpected undefined symbols in efi_entry.o:" >&2
  printf '  %s\n' $BAD_EFI >&2
  exit 1
fi
echo "bare/boot/build.sh: efi_entry.o undefined symbols verified (0 libc): $UNDEF_EFI"

# 5. Link PE32+ UEFI applications.
"$LLD_LINK" /subsystem:efi_application /entry:efi_main /nodefaultlib \
  /out:"$OUT_DIR/BOOTX64.EFI" "$OUT_DIR/efi_entry.o" "$OUT_DIR/main.o"

"$LLD_LINK" /subsystem:efi_application /entry:efi_main /nodefaultlib \
  /out:"$OUT_DIR/BOOTX64_TRAP.EFI" "$OUT_DIR/efi_entry_trap.o" "$OUT_DIR/main.o"

ls -lh "$OUT_DIR/BOOTX64.EFI" "$OUT_DIR/BOOTX64_TRAP.EFI"
