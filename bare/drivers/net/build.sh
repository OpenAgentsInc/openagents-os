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

ALLOWED_COAX_RE='^(coax_os_trap|com1_putc|gop_present_fb|gop_get_pixel|oa_nic_init|oa_nic_rx_poll|oa_nic_tx_send|oa_xhci_init|oa_xhci_poll|oa_nvme_init|oa_nvme_state_load|oa_nvme_state_save|oa_now_ms|oa_cpu_relax|oa_live_gpu_tel|oa_live_llm_prefill|oa_live_llm_decode_tok|oa_mmio_rd32|oa_mmio_wr32|oa_mmio_rd64|oa_mmio_wr64|oa_dma_rd32|oa_dma_wr32|oa_dma_rd64|oa_dma_wr64|oa_pci_ecam_rd32|oa_pci_ecam_wr16|oa_fence_mfence|oa_fence_sfence|oa_fence_lfence|oa_cpu_pause|oa_rdtsc)$'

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

echo "==> 1. Running Coax #test checks on M3 self-evolving VM, app registry, split WM, bare I/O policy, and Ring-0 net stack"
(cd "$ROOT" && "$COAX" test core/policy/script-vm-policy.coax)
(cd "$ROOT" && "$COAX" test core/policy/bare-io-policy.coax)
(cd "$ROOT" && "$COAX" test core/agent/tool_harness.coax)
(cd "$ROOT" && "$COAX" test core/apps/os_api.coax --only "os_api")
(cd "$ROOT" && "$COAX" test bare/vm/script_vm.coax --only "script_vm")
(cd "$ROOT" && "$COAX" test core/apps/app_registry.coax --only "app_registry")
(cd "$ROOT" && "$COAX" test core/wm/split_wm.coax --only "split_wm")
(cd "$ROOT" && "$COAX" test bare/drivers/net/net_stack.coax --only "net_stack")

echo "==> 2. Emitting freestanding C11 (--freestanding --no-float) and cross-compiling ELF + PE32+"
FREESTANDING_UNITS=(
  "script_vm_policy:core/policy/script-vm-policy.coax"
  "bare_io_policy:core/policy/bare-io-policy.coax"
  "tool_harness:core/agent/tool_harness.coax"
  "os_api:core/apps/os_api.coax"
  "script_vm:bare/vm/script_vm.coax"
  "app_registry:core/apps/app_registry.coax"
  "split_wm:core/wm/split_wm.coax"
  "net_stack:bare/drivers/net/net_stack.coax"
  "m3_os_main:bare/drivers/net/m3_os_main.coax"
  "m3_os_silicon_root:bare/drivers/net/m3_os_silicon_root.coax"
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

echo "==> 3. Compiling freestanding PCI NIC (e1000/virtio/RTL8125) + xHCI + NVMe + MMIO + Qwen4 silicon runtime + UEFI PE32+ entry and linking BOOTX64_M3_OS.EFI"
"$CLANG" "${WIN_CFLAGS[@]}" -c "$ROOT/bare/drivers/net_rtl8125/rtl8125_driver.c" -o "$OUT_DIR/rtl8125_driver.win.o"
verify_undef_symbols "$OUT_DIR/rtl8125_driver.win.o" '^$'

"$CLANG" "${WIN_CFLAGS[@]}" -c "$ROOT/bare/drivers/xhci/xhci_driver.c" -o "$OUT_DIR/xhci_driver.win.o"
verify_undef_symbols "$OUT_DIR/xhci_driver.win.o" '^$'

"$CLANG" "${WIN_CFLAGS[@]}" -c "$ROOT/bare/drivers/nvme/nvme_driver.c" -o "$OUT_DIR/nvme_driver.win.o"
verify_undef_symbols "$OUT_DIR/nvme_driver.win.o" '^$'

ALLOWED_NIC_RE='^(rtl8125_init_mmio|rtl8125_rx_poll|rtl8125_tx_send)$'
"$CLANG" "${WIN_CFLAGS[@]}" -c "$DIR/nic_boundary.c" -o "$OUT_DIR/nic_boundary.win.o"
verify_undef_symbols "$OUT_DIR/nic_boundary.win.o" "$ALLOWED_NIC_RE"

"$CLANG" "${WIN_CFLAGS[@]}" -c "$ROOT/bare/drivers/nvidia_gsp/mmio_boundary.c" -o "$OUT_DIR/mmio_boundary.win.o"
verify_undef_symbols "$OUT_DIR/mmio_boundary.win.o" '^$'

ALLOWED_Q4RT_RE='^(_fltused|com1_putc|oa_mmio_rd32|oa_mmio_wr32|oa_dma_wr32|oa_dma_wr64|oa_fence_mfence|oa_fence_sfence|oa_fence_lfence|oa_cpu_pause|oa_rdtsc|oa_hw_audit_coaxgpu|oa_hw_gmmu_map_2m|oa_hw_tlb_inv|oa_hw_query_telemetry)$'
"$CLANG" "${WIN_CFLAGS[@]}" -c "$ROOT/bare/llm/qwen4_silicon_rt.c" -o "$OUT_DIR/qwen4_silicon_rt.win.o"
verify_undef_symbols "$OUT_DIR/qwen4_silicon_rt.win.o" "$ALLOWED_Q4RT_RE"

ALLOWED_OSEFI_RE='^(_fltused|oa_rdtsc|oa_m3_os_main|oa_hw_gpu_boot|nic_hw_init|nic_hw_rx_poll|nic_hw_tx_send|xhci_hw_init|xhci_hw_poll_event|nvme_hw_init|nvme_state_load|nvme_state_save|oa_time_calibrate|q4_silicon_init|q4_silicon_reset|q4_silicon_tokenize|q4_silicon_decode_token|q4_silicon_prefill|q4_silicon_step|q4_silicon_argmax|q4_silicon_telemetry)$'
"$CLANG" "${WIN_CFLAGS[@]}" -I"$OUT_DIR" -I"$DIR" -c "$DIR/m3_os_efi.c" -o "$OUT_DIR/m3_os_efi.win.o"
verify_undef_symbols "$OUT_DIR/m3_os_efi.win.o" "$ALLOWED_OSEFI_RE"

"$LLD_LINK" /subsystem:efi_application /entry:efi_main /nodefaultlib \
  /out:"$OUT_DIR/BOOTX64_M3_OS.EFI" \
  "$OUT_DIR/m3_os_efi.win.o" \
  "$OUT_DIR/m3_os_silicon_root.win.o" \
  "$OUT_DIR/qwen4_silicon_rt.win.o" \
  "$OUT_DIR/mmio_boundary.win.o" \
  "$OUT_DIR/nic_boundary.win.o" \
  "$OUT_DIR/rtl8125_driver.win.o" \
  "$OUT_DIR/xhci_driver.win.o" \
  "$OUT_DIR/nvme_driver.win.o"

ls -lh "$OUT_DIR/BOOTX64_M3_OS.EFI"
echo "PASS: M3 self-evolving OS ELF + PE32+ (0 undefined libc symbols) & BOOTX64_M3_OS.EFI built cleanly."
