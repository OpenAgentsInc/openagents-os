#!/usr/bin/env bash
# Firm reason: 5 (freestanding cross-compile build script for M3 Qwen4 bare-metal LLM modules, verifying 0 libc undefined symbols via llvm-nm and linking BOOTX64_M3.EFI + host inspection tool)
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

[[ -x "$COAX" ]] || { echo "bare/llm/build.sh: missing coax compiler at $COAX" >&2; exit 1; }
[[ -x "$CLANG" ]] || { echo "bare/llm/build.sh: missing clang at $CLANG" >&2; exit 1; }
[[ -x "$LLD_LINK" ]] || { echo "bare/llm/build.sh: missing lld-link at $LLD_LINK" >&2; exit 1; }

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

ALLOWED_COAX_RE='^(coax_os_trap|com1_putc|oa_efi_block_info|oa_efi_block_read|oa_mmio_rd32|oa_mmio_wr32|oa_mmio_rd64|oa_mmio_wr64|oa_dma_rd32|oa_dma_wr32|oa_dma_rd64|oa_dma_wr64|oa_pci_ecam_rd32|oa_pci_ecam_wr16|oa_fence_mfence|oa_fence_sfence|oa_fence_lfence|oa_cpu_pause|oa_rdtsc)$'

verify_undef_symbols() {
  local obj="$1"
  local allowed_re="$2"
  local undef bad
  undef="$("$NM" -u "$obj" | awk '{print $NF}' | sort -u)"
  bad="$(printf '%s\n' "$undef" | grep -Ev "$allowed_re" | sed '/^$/d' || true)"
  if [[ -n "$bad" ]]; then
    echo "bare/llm/build.sh: FORBIDDEN undefined symbols (libc/runtime leak) in $obj:" >&2
    printf '  %s\n' $bad >&2
    exit 1
  fi
  echo "  [0 libc] $(basename "$obj"): $(printf '%s ' $undef)"
}

echo "==> 1. Running Coax #test checks on M3 LLM HAL, BlockIO GGUF, Qwen4 bare runner, and IEEE-754 parity"
(cd "$ROOT" && "$COAX" test core/hal/llm_ops.coax)
(cd "$ROOT" && "$COAX" test bare/boot/blockio_gguf.coax)
(cd "$ROOT" && "$COAX" test bare/llm/qwen4_bare.coax)
(cd "$ROOT" && "$COAX" test bare/llm/qwen4_parity_f32.coax)
(cd "$ROOT" && "$COAX" test bare/llm/m3_rehearsal.coax)
(cd "$ROOT" && "$COAX" test bare/llm/oaci_bare_security.coax)

echo "==> 2. Emitting freestanding C11 (--freestanding --no-float) and cross-compiling ELF + PE32+"
FREESTANDING_UNITS=(
  "llm_ops:core/hal/llm_ops.coax"
  "residency_policy:core/policy/residency-policy.coax"
  "blockio_gguf:bare/boot/blockio_gguf.coax"
  "qwen4_bare:bare/llm/qwen4_bare.coax"
  "m3_rehearsal:bare/llm/m3_rehearsal.coax"
  "m3_silicon_root:bare/llm/m3_silicon_root.coax"
  "oaci_bare_security:bare/llm/oaci_bare_security.coax"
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

echo "==> 3. Compiling freestanding UEFI dual-mode silicon entry + Qwen4 runtime + MMIO boundary and linking BOOTX64_M3.EFI"
"$CLANG" "${WIN_CFLAGS[@]}" -c "$ROOT/bare/drivers/nvidia_gsp/mmio_boundary.c" -o "$OUT_DIR/mmio_boundary.win.o"
verify_undef_symbols "$OUT_DIR/mmio_boundary.win.o" '^$'

ALLOWED_Q4RT_RE='^(_fltused|com1_putc|oa_mmio_rd32|oa_mmio_wr32|oa_dma_wr32|oa_dma_wr64|oa_fence_mfence|oa_fence_sfence|oa_fence_lfence|oa_cpu_pause|oa_rdtsc|oa_hw_audit_coaxgpu|oa_hw_gmmu_map_2m|oa_hw_tlb_inv|oa_hw_query_telemetry)$'
"$CLANG" "${WIN_CFLAGS[@]}" -c "$DIR/qwen4_silicon_rt.c" -o "$OUT_DIR/qwen4_silicon_rt.win.o"
verify_undef_symbols "$OUT_DIR/qwen4_silicon_rt.win.o" "$ALLOWED_Q4RT_RE"

ALLOWED_M3EFI_RE='^(_fltused|oa_rdtsc|oa_m3_blockio_ingest|oa_m3_rehearsal_run|oa_hw_gpu_boot|q4_silicon_init|q4_silicon_reset|q4_silicon_tokenize|q4_silicon_decode_token|q4_silicon_prefill|q4_silicon_step|q4_silicon_argmax|q4_silicon_top3_logits|q4_silicon_telemetry)$'
"$CLANG" "${WIN_CFLAGS[@]}" -I"$OUT_DIR" -c "$DIR/m3_efi_entry.c" -o "$OUT_DIR/m3_efi_entry.win.o"
verify_undef_symbols "$OUT_DIR/m3_efi_entry.win.o" "$ALLOWED_M3EFI_RE"

"$LLD_LINK" /subsystem:efi_application /entry:efi_main /nodefaultlib \
  /out:"$OUT_DIR/BOOTX64_M3.EFI" \
  "$OUT_DIR/m3_efi_entry.win.o" \
  "$OUT_DIR/m3_silicon_root.win.o" \
  "$OUT_DIR/qwen4_silicon_rt.win.o" \
  "$OUT_DIR/mmio_boundary.win.o"

echo "==> 4. Building native host tool (mkdisk + real multi-GiB GGUF inspector)"
"$CLANG" -std=c11 -O2 -Wall -Wextra \
  -I"$OUT_DIR" \
  "$DIR/m3_host_tools.c" \
  "$OUT_DIR/m3_rehearsal.c" \
  -o "$OUT_DIR/m3_host_tools"

ls -lh "$OUT_DIR/BOOTX64_M3.EFI" "$OUT_DIR/m3_host_tools"
echo "PASS: M3 Qwen4 bare-metal ELF + PE32+ (0 undefined libc symbols) & BOOTX64_M3.EFI built cleanly."
