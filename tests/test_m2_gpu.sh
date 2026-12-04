#!/usr/bin/env bash
# Firm reason: 5 (end-to-end M2 verification harness: Coax #authority mutate gate, freestanding ELF+PE32+ 0-libc build, Clang R610 byte-for-byte oracle, and QEMU/OVMF BOOTX64_M2.EFI boot)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
DRV_DIR="$ROOT/bare/drivers/nvidia_gsp"
BUILD_DIR="${OUT_DIR:-$DRV_DIR/build}"
COAX="${COAX:-$ROOT/coax/bin/coax}"

if [[ -x /opt/homebrew/opt/llvm/bin/clang ]]; then
  CLANG="${CLANG:-/opt/homebrew/opt/llvm/bin/clang}"
else
  CLANG="${CLANG:-$(command -v clang || true)}"
fi

# 1-3. Policy mutation gate, freestanding build (ELF + PE32+, 0 libc), and Clang R610 oracle.
if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
  [[ -x "$COAX" ]] || { echo "test_m2_gpu.sh: missing coax compiler at $COAX" >&2; exit 1; }
  [[ -n "$CLANG" && -x "$CLANG" ]] || { echo "test_m2_gpu.sh: missing clang" >&2; exit 1; }

  echo "==> [1/4] Checking, testing, and mutating #authority core/policy/gsp-boot-policy.coax"
  (cd "$ROOT" && "$COAX" check core/policy/gsp-boot-policy.coax)
  (cd "$ROOT" && "$COAX" test core/policy/gsp-boot-policy.coax)
  (cd "$ROOT" && "$COAX" mutate core/policy/gsp-boot-policy.coax)

  echo "==> [1b/4] Checking and testing core/hal/gpu_ops.coax"
  (cd "$ROOT" && "$COAX" check core/hal/gpu_ops.coax)
  (cd "$ROOT" && "$COAX" test core/hal/gpu_ops.coax)

  echo "==> [2/4] Building freestanding NVIDIA GSP driver (ELF + PE32+, 0 libc) & BOOTX64_M2.EFI"
  OUT_DIR="$BUILD_DIR" "$DRV_DIR/build.sh"

  echo "==> [3/4] Compiling and running Clang C11 R610 byte-for-byte oracle"
  ORACLE_BIN="$BUILD_DIR/r610_oracle"
  "$CLANG" -std=c11 -Wall -Wextra -Werror -O2 \
    -I"$BUILD_DIR" \
    "$ROOT/tests/r610_oracle/r610_oracle.c" \
    "$BUILD_DIR/ga10x_ad10x.c" \
    -o "$ORACLE_BIN"
  ORACLE_OUT="$("$ORACLE_BIN")"
  printf '%s\n' "$ORACLE_OUT"
  if ! printf '%s\n' "$ORACLE_OUT" | grep -Eq 'R610_ORACLE_PASS: .*byte_mismatches=0$'; then
    echo "FAIL [r610_oracle]: expected R610_ORACLE_PASS with byte_mismatches=0" >&2
    exit 1
  fi
fi

if [[ "${SKIP_QEMU:-0}" == "1" ]]; then
  echo "SKIP [4/4] QEMU/OVMF boot skipped because SKIP_QEMU=1"
  exit 0
fi

# 4. Boot BOOTX64_M2.EFI in real QEMU Q35 + OVMF and assert COM1 markers.
[[ -f "$BUILD_DIR/BOOTX64_M2.EFI" ]] || { echo "test_m2_gpu.sh: missing $BUILD_DIR/BOOTX64_M2.EFI" >&2; exit 1; }

QEMU="${QEMU_BIN:-$(command -v qemu-system-x86_64 || true)}"
if [[ -z "$QEMU" ]]; then
  echo "test_m2_gpu.sh: qemu-system-x86_64 not found on PATH (set QEMU_BIN or run under nix-shell -p qemu OVMF)" >&2
  exit 1
fi

find_ovmf_code() {
  if [[ -n "${OVMF_CODE:-}" && -f "$OVMF_CODE" ]]; then
    echo "$OVMF_CODE"
    return 0
  fi
  if [[ -n "${OVMF_FD_DIR:-}" ]]; then
    for f in "$OVMF_FD_DIR/OVMF_CODE.fd" "$OVMF_FD_DIR/OVMF.fd"; do
      if [[ -f "$f" ]]; then
        echo "$f"
        return 0
      fi
    done
  fi
  local candidates=(
    /usr/share/OVMF/OVMF_CODE_4M.fd
    /usr/share/OVMF/OVMF_CODE.fd
    /usr/share/edk2/ovmf/OVMF_CODE.fd
    /usr/share/qemu/OVMF.fd
    /opt/homebrew/share/qemu/edk2-x86_64-code.fd
    /usr/local/share/qemu/edk2-x86_64-code.fd
  )
  local c
  for c in "${candidates[@]}"; do
    if [[ -f "$c" ]]; then
      echo "$c"
      return 0
    fi
  done
  # Nix store fallback when invoked inside `nix-shell -p qemu OVMF`
  if [[ -n "${NIX_PROFILES:-}" || -d /nix/store ]]; then
    local nix_fd
    nix_fd="$(ls /nix/store/*-OVMF-*-fd/FV/OVMF_CODE.fd 2>/dev/null | head -n 1 || true)"
    if [[ -n "$nix_fd" && -f "$nix_fd" ]]; then
      echo "$nix_fd"
      return 0
    fi
  fi
  return 1
}

OVMF_CODE_PATH="$(find_ovmf_code || true)"
if [[ -z "$OVMF_CODE_PATH" ]]; then
  echo "test_m2_gpu.sh: OVMF firmware image not found (set OVMF_CODE=/path/to/OVMF_CODE.fd)" >&2
  exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oaos-m2-gpu.XXXXXXXX")"
trap 'rm -rf "$WORK"' EXIT

ESP="$WORK/esp"
LOG="$WORK/m2.serial.log"
mkdir -p "$ESP/EFI/BOOT"
cp "$BUILD_DIR/BOOTX64_M2.EFI" "$ESP/EFI/BOOT/BOOTX64.EFI"

TIMEOUT_CMD=()
if command -v timeout >/dev/null 2>&1; then
  TIMEOUT_CMD=(timeout 30)
fi

echo "==> [4/4] Booting BOOTX64_M2.EFI in QEMU Q35 + OVMF ($OVMF_CODE_PATH)"
rc=0
"${TIMEOUT_CMD[@]}" "$QEMU" \
  -machine q35 \
  -m 256M \
  -display none \
  -vga std \
  -no-reboot \
  -serial "file:$LOG" \
  -monitor none \
  -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE_PATH" \
  -drive "format=raw,file=fat:rw:$ESP" >/dev/null 2>&1 || rc=$?

if [[ $rc -ne 0 && $rc -ne 124 ]]; then
  echo "test_m2_gpu.sh: QEMU exited with status $rc" >&2
fi

cat "$LOG"

assert_grep() {
  local pattern="$1"
  local label="$2"
  if ! grep -Eq "$pattern" "$LOG"; then
    echo "FAIL [$label]: missing pattern '$pattern' in serial log" >&2
    exit 1
  fi
}

assert_grep "OPENAGENTS_OS_M2_GPU_REHEARSAL" "M2 banner"
assert_grep "UEFI_RING0: cr3=0x[0-9a-f]{16} ia32_pat=0x[0-9a-f]{16} pcie_funcs=[1-9][0-9]*" "Ring 0 CR3/PAT/PCIe"
assert_grep "SKU_PROBE: 10de:2204 compute=0xc7c0 sass=0x86 \| 10de:2704 compute=0xc9c0 sass=0x89 dma=0xc7b5" "GA10x+AD10x SKU probe"
assert_grep "VBIOS_FWSEC: PASS bit=96 desc=1280 dmem=1964 frts=0x5ffe00000 wpr_start=0x5f2b00000" "VBIOS FWSEC + WPR2"
assert_grep "RADIX3: PASS frames=513 bytes=16384 walk=513/513" "Radix3 build+walk"
assert_grep "R610_RPC: PASS spsc=63slots xor=OK frag71=3recs wrap=OK" "R610 SPSC + XOR + frag"
assert_grep "GMMU_V2: PASS leaves=4K\+2M policies=0\+1 conflicts=REJECTED" "GMMU v2 4K+2M + conflicts"
assert_grep "QMD_V03: PASS dw51_sm86=0x86 dw51_sm89=0x89 pushbuf=OK" "QMD v03_00 SM86+SM89"
assert_grep "M2_REHEARSAL_PASS" "M2 rehearsal pass marker"

echo "PASS: M2 NVIDIA GA10x/AD10x Ring-0 UEFI QEMU/OVMF rehearsal verified."
