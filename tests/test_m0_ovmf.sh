#!/usr/bin/env bash
# Firm reason: 2 (end-to-end QEMU/OVMF UEFI boot and COM1 serial assertion test harness for M0)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
BOOT_DIR="$ROOT/bare/boot"
BUILD_DIR="${OUT_DIR:-$BOOT_DIR/build}"

# Build BOOTX64.EFI and BOOTX64_TRAP.EFI unless SKIP_BUILD=1 (for cross-host QEMU verification).
if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
  OUT_DIR="$BUILD_DIR" "$BOOT_DIR/build.sh"
fi

[[ -f "$BUILD_DIR/BOOTX64.EFI" ]] || { echo "test_m0_ovmf.sh: missing $BUILD_DIR/BOOTX64.EFI" >&2; exit 1; }
[[ -f "$BUILD_DIR/BOOTX64_TRAP.EFI" ]] || { echo "test_m0_ovmf.sh: missing $BUILD_DIR/BOOTX64_TRAP.EFI" >&2; exit 1; }

QEMU="${QEMU_BIN:-$(command -v qemu-system-x86_64 || true)}"
if [[ -z "$QEMU" ]]; then
  echo "test_m0_ovmf.sh: qemu-system-x86_64 not found on PATH (set QEMU_BIN or run in an environment with QEMU + OVMF)" >&2
  exit 1
fi

find_ovmf_code() {
  if [[ -n "${OVMF_CODE:-}" && -f "$OVMF_CODE" ]]; then
    echo "$OVMF_CODE"
    return 0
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
  if [[ -n "${OVMF_FD_DIR:-}" && -f "$OVMF_FD_DIR/OVMF_CODE.fd" ]]; then
    echo "$OVMF_FD_DIR/OVMF_CODE.fd"
    return 0
  fi
  return 1
}

OVMF_CODE_PATH="$(find_ovmf_code || true)"
if [[ -z "$OVMF_CODE_PATH" ]]; then
  echo "test_m0_ovmf.sh: OVMF firmware image not found (set OVMF_CODE=/path/to/OVMF_CODE.fd)" >&2
  exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oaos-m0-ovmf.XXXXXXXX")"
trap 'rm -rf "$WORK"' EXIT

run_efi_image() {
  local efi_path="$1"
  local log_path="$2"
  local esp="$WORK/esp-$(basename "$efi_path")"
  mkdir -p "$esp/EFI/BOOT"
  cp "$efi_path" "$esp/EFI/BOOT/BOOTX64.EFI"

  local timeout_cmd=()
  if command -v timeout >/dev/null 2>&1; then
    timeout_cmd=(timeout 30)
  fi

  local rc=0
  "${timeout_cmd[@]}" "$QEMU" \
    -machine q35 \
    -m 256M \
    -display none \
    -vga std \
    -no-reboot \
    -serial "file:$log_path" \
    -monitor none \
    -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE_PATH" \
    -drive "format=raw,file=fat:rw:$esp" >/dev/null 2>&1 || rc=$?

  if [[ $rc -ne 0 && $rc -ne 124 ]]; then
    echo "test_m0_ovmf.sh: QEMU exited with status $rc for $efi_path" >&2
  fi
}

assert_grep() {
  local pattern="$1"
  local file="$2"
  local label="$3"
  if ! grep -Eq "$pattern" "$file"; then
    echo "FAIL [$label]: missing pattern '$pattern' in $file" >&2
    echo "--- serial log ---" >&2
    cat "$file" >&2
    exit 1
  fi
}

echo "== Booting BOOTX64.EFI under QEMU/OVMF ($OVMF_CODE_PATH)"
NORMAL_LOG="$WORK/normal.serial.log"
run_efi_image "$BUILD_DIR/BOOTX64.EFI" "$NORMAL_LOG"
cat "$NORMAL_LOG"

assert_grep "OPENAGENTS_OS_M0_BOOT" "$NORMAL_LOG" "boot banner"
assert_grep "GOP: [1-9][0-9]*x[1-9][0-9]* stride=[1-9][0-9]* fmt=[0-2] base=0x[0-9a-f]{16}" "$NORMAL_LOG" "GOP mode"
assert_grep "ACPI: rsdp_xsdt=PASS mcfg=PASS pcie_funcs=[1-9][0-9]*" "$NORMAL_LOG" "ACPI/MCFG/PCIe"
assert_grep "CPU: cr3=0x[0-9a-f]{16} ia32_pat=0x[0-9a-f]{16}" "$NORMAL_LOG" "CR3 and IA32_PAT"
assert_grep "GOP_READBACK: PASS pixels=[1-9][0-9]*" "$NORMAL_LOG" "GOP framebuffer readback"
assert_grep "OPENAGENTS_OS_M0_DONE" "$NORMAL_LOG" "clean completion"

echo "== Booting BOOTX64_TRAP.EFI under QEMU/OVMF (bounds trap self-test)"
TRAP_LOG="$WORK/trap.serial.log"
run_efi_image "$BUILD_DIR/BOOTX64_TRAP.EFI" "$TRAP_LOG"
cat "$TRAP_LOG"

assert_grep "OPENAGENTS_OS_M0_BOOT" "$TRAP_LOG" "trap boot banner"
assert_grep "TRAP_SELFTEST: TRIGGER" "$TRAP_LOG" "trap trigger"
assert_grep "COAX_TRAP bare/boot/main\.coax:[0-9]+: index out of bounds" "$TRAP_LOG" "COAX_TRAP exact file/line/reason"

echo "PASS: M0 QEMU/OVMF boot, GOP readback, ACPI/ECAM PCIe, CR3/IA32_PAT, and Coax trap verified."
