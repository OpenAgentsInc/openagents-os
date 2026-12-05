#!/usr/bin/env bash
# Firm reason: 5 (cross-compile toolchain wrapper building freestanding Coax NVIDIA GSP modules for ELF + PE32+, checking 0 undefined libc symbols via llvm-nm, and linking BOOTX64_M2.EFI)
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd -P)"
ROOT="$(cd "$DIR/../../.." && pwd -P)"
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

[[ -x "$COAX" ]] || { echo "nvidia_gsp/build.sh: missing coax compiler at $COAX" >&2; exit 1; }
[[ -x "$CLANG" ]] || { echo "nvidia_gsp/build.sh: missing clang at $CLANG" >&2; exit 1; }
[[ -x "$LLD_LINK" ]] || { echo "nvidia_gsp/build.sh: missing lld-link at $LLD_LINK" >&2; exit 1; }

mkdir -p "$OUT_DIR"

COMMON_CFLAGS=(
  -std=c11
  -ffreestanding
  -fno-stack-protector
  -mno-red-zone
  -fno-builtin
  -O2
)

ELF_CFLAGS=(-target x86_64-unknown-none-elf "${COMMON_CFLAGS[@]}")
WIN_CFLAGS=(-target x86_64-unknown-windows "${COMMON_CFLAGS[@]}" -mno-stack-arg-probe)

ALLOWED_COAX_RE='^(coax_os_trap|com1_putc|oa_mmio_rd32|oa_mmio_wr32|oa_mmio_rd64|oa_mmio_wr64|oa_dma_rd32|oa_dma_wr32|oa_dma_rd64|oa_dma_wr64|oa_pci_ecam_rd32|oa_pci_ecam_wr16|oa_fence_mfence|oa_fence_sfence|oa_fence_lfence|oa_cpu_pause|oa_rdtsc)$'

verify_undef_symbols() {
  local obj="$1"
  local allowed_re="$2"
  local undef bad
  undef="$("$NM" -u "$obj" | awk '{print $NF}' | sort -u)"
  bad="$(printf '%s\n' "$undef" | grep -Ev "$allowed_re" | sed '/^$/d' || true)"
  if [[ -n "$bad" ]]; then
    echo "nvidia_gsp/build.sh: FORBIDDEN undefined symbols (libc/runtime leak) in $obj:" >&2
    printf '  %s\n' $bad >&2
    exit 1
  fi
  echo "  [0 libc] $(basename "$obj"): $(printf '%s ' $undef)"
}

MODULES=(
  vbios_fwsec
  radix3
  r610_rpc
  gmmu_v2
  ga10x_ad10x
  m2_rehearsal
  hw_bringup
)

COAX_PKG_FLAGS=(
  --pkg "coax=$ROOT/vendor/coax/coax/lib"
  --pkg "os=$ROOT/core"
)

echo "==> 1. Running Coax #test checks on all NVIDIA GSP driver units"
for mod in "${MODULES[@]}"; do
  if [[ "$mod" == "hw_bringup" ]]; then
    (cd "$ROOT" && "$COAX" test "${COAX_PKG_FLAGS[@]}" "bare/drivers/nvidia_gsp/${mod}.coax" --only "hw_bringup")
  else
    (cd "$ROOT" && "$COAX" test "${COAX_PKG_FLAGS[@]}" "bare/drivers/nvidia_gsp/${mod}.coax")
  fi
done

echo "==> 2. Emitting freestanding C11 (--freestanding --no-float) and cross-compiling ELF + PE32+"
for mod in "${MODULES[@]}"; do
  (cd "$ROOT" && COAX_SERVE=0 "$COAX" c "${COAX_PKG_FLAGS[@]}" "bare/drivers/nvidia_gsp/${mod}.coax" \
    --freestanding --no-float --library \
    --header "$OUT_DIR/${mod}.h") > "$OUT_DIR/${mod}.c"

  "$CLANG" "${ELF_CFLAGS[@]}" -c "$OUT_DIR/${mod}.c" -o "$OUT_DIR/${mod}.elf.o"
  verify_undef_symbols "$OUT_DIR/${mod}.elf.o" "$ALLOWED_COAX_RE"

  "$CLANG" "${WIN_CFLAGS[@]}" -c "$OUT_DIR/${mod}.c" -o "$OUT_DIR/${mod}.win.o"
  verify_undef_symbols "$OUT_DIR/${mod}.win.o" "$ALLOWED_COAX_RE"
done

echo "==> 3. Compiling freestanding #boundary mmio_boundary.c (ELF + PE32+) and verifying 0 undefined symbols"
"$CLANG" "${ELF_CFLAGS[@]}" -c "$DIR/mmio_boundary.c" -o "$OUT_DIR/mmio_boundary.elf.o"
verify_undef_symbols "$OUT_DIR/mmio_boundary.elf.o" '^$'

"$CLANG" "${WIN_CFLAGS[@]}" -c "$DIR/mmio_boundary.c" -o "$OUT_DIR/mmio_boundary.win.o"
verify_undef_symbols "$OUT_DIR/mmio_boundary.win.o" '^$'

echo "==> 4. Compiling dual-mode UEFI PE32+ loader m2_hw_efi.c (0 libc) and linking BOOTX64_M2.EFI"
"$CLANG" "${WIN_CFLAGS[@]}" -I"$OUT_DIR" -c "$DIR/m2_hw_efi.c" -o "$OUT_DIR/m2_hw_efi.win.o"
verify_undef_symbols "$OUT_DIR/m2_hw_efi.win.o" '^(oa_m2_hw_run|oa_m2_rehearsal_run)$'

"$LLD_LINK" /subsystem:efi_application /entry:efi_main /nodefaultlib \
  /out:"$OUT_DIR/BOOTX64_M2.EFI" \
  "$OUT_DIR/m2_hw_efi.win.o" \
  "$OUT_DIR/hw_bringup.win.o" \
  "$OUT_DIR/mmio_boundary.win.o"

ls -lh "$OUT_DIR/BOOTX64_M2.EFI"
echo "PASS: all NVIDIA GSP driver units built for x86_64-unknown-none-elf & PE32+ with 0 undefined libc symbols."
