#!/usr/bin/env bash
# Firm reason: 5 (freestanding cross-compile build script for M3 self-evolving OS modules + Ring-0 net stack, verifying 0 undefined libc symbols via llvm-nm and linking standalone BOOTX64_M3_OS.EFI)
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

[[ -x "$COAX" ]] || { echo "bare/drivers/net/build.sh: missing coax compiler at $COAX" >&2; exit 1; }
[[ -x "$CLANG" ]] || { echo "bare/drivers/net/build.sh: missing clang at $CLANG" >&2; exit 1; }
[[ -x "$LLD_LINK" ]] || { echo "bare/drivers/net/build.sh: missing lld-link at $LLD_LINK" >&2; exit 1; }

mkdir -p "$OUT_DIR"

COMMON_CFLAGS=(
  -std=c11
  -ffreestanding
  -fno-stack-protector
  -mno-red-zone
  -fno-builtin
  -O2
  -mllvm
  -max-store-memcpy=64
)

ELF_CFLAGS=(-target x86_64-unknown-none-elf "${COMMON_CFLAGS[@]}")
WIN_CFLAGS=(-target x86_64-unknown-windows "${COMMON_CFLAGS[@]}" -mno-stack-arg-probe)

ALLOWED_COAX_RE='^(coax_os_trap|com1_putc|gop_present_fb|gop_get_pixel|oa_nic_init|oa_nic_rx_poll|oa_nic_tx_send|oa_now_ms|oa_cpu_relax)$'

verify_undef_symbols() {
  local obj="$1"
  local allowed_re="$2"
  local undef bad
  undef="$("$NM" -u "$obj" | awk '{print $NF}' | sort -u)"
  bad="$(printf '%s\n' "$undef" | grep -Ev "$allowed_re" | sed '/^$/d' || true)"
  if [[ -n "$bad" ]]; then
    echo "bare/drivers/net/build.sh: FORBIDDEN undefined symbols (libc/runtime leak) in $obj:" >&2
    printf '  %s\n' $bad >&2
    exit 1
  fi
  echo "  [0 libc] $(basename "$obj"): $(printf '%s ' $undef)"
}

echo "==> 1. Running Coax #test checks on M3 self-evolving VM, app registry, split WM, and Ring-0 net stack"
(cd "$ROOT" && "$COAX" test core/policy/script-vm-policy.coax)
(cd "$ROOT" && "$COAX" test core/agent/tool_harness.coax)
(cd "$ROOT" && "$COAX" test core/apps/os_api.coax --only "os_api")
(cd "$ROOT" && "$COAX" test bare/vm/script_vm.coax --only "script_vm")
(cd "$ROOT" && "$COAX" test core/apps/app_registry.coax --only "app_registry")
(cd "$ROOT" && "$COAX" test core/wm/split_wm.coax --only "split_wm")
(cd "$ROOT" && "$COAX" test bare/drivers/net/net_stack.coax --only "net_stack")

echo "==> 2. Emitting freestanding C11 (--freestanding --no-float) and cross-compiling ELF + PE32+"
FREESTANDING_UNITS=(
  "script_vm_policy:core/policy/script-vm-policy.coax"
  "tool_harness:core/agent/tool_harness.coax"
  "os_api:core/apps/os_api.coax"
  "script_vm:bare/vm/script_vm.coax"
  "app_registry:core/apps/app_registry.coax"
  "split_wm:core/wm/split_wm.coax"
  "net_stack:bare/drivers/net/net_stack.coax"
  "m3_os_main:bare/drivers/net/m3_os_main.coax"
)
for spec in "${FREESTANDING_UNITS[@]}"; do
  name="${spec%%:*}"
  src="${spec#*:}"
  (cd "$ROOT" && COAX_SERVE=0 "$COAX" c "$src" \
    --freestanding --no-float --library \
    --header "$OUT_DIR/${name}.h") > "$OUT_DIR/${name}.c"

  "$CLANG" "${ELF_CFLAGS[@]}" -c "$OUT_DIR/${name}.c" -o "$OUT_DIR/${name}.elf.o"
  verify_undef_symbols "$OUT_DIR/${name}.elf.o" "$ALLOWED_COAX_RE"

  "$CLANG" "${WIN_CFLAGS[@]}" -c "$OUT_DIR/${name}.c" -o "$OUT_DIR/${name}.win.o"
  verify_undef_symbols "$OUT_DIR/${name}.win.o" "$ALLOWED_COAX_RE"
done

echo "==> 3. Compiling freestanding PCI NIC boundary + UEFI PE32+ entry and linking BOOTX64_M3_OS.EFI"
"$CLANG" "${WIN_CFLAGS[@]}" -c "$DIR/nic_boundary.c" -o "$OUT_DIR/nic_boundary.win.o"
verify_undef_symbols "$OUT_DIR/nic_boundary.win.o" '^$'

"$CLANG" "${WIN_CFLAGS[@]}" -I"$OUT_DIR" -I"$DIR" -c "$DIR/m3_os_efi.c" -o "$OUT_DIR/m3_os_efi.win.o"
verify_undef_symbols "$OUT_DIR/m3_os_efi.win.o" '^(oa_m3_os_main|nic_hw_init|nic_hw_rx_poll|nic_hw_tx_send|oa_time_calibrate)$'

"$LLD_LINK" /subsystem:efi_application /entry:efi_main /nodefaultlib \
  /out:"$OUT_DIR/BOOTX64_M3_OS.EFI" \
  "$OUT_DIR/m3_os_efi.win.o" \
  "$OUT_DIR/m3_os_main.win.o" \
  "$OUT_DIR/nic_boundary.win.o"

ls -lh "$OUT_DIR/BOOTX64_M3_OS.EFI"
echo "PASS: M3 self-evolving OS ELF + PE32+ (0 undefined libc symbols) & BOOTX64_M3_OS.EFI built cleanly."
