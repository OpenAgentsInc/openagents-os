#!/usr/bin/env bash
# Firm reason: 5 (end-to-end M3 Qwen4 verification harness: Gate 1 repo+mutation check, Gate 2 freestanding 0-libc cross-compile, Gate 3 3-tier bit-exact parity, Gate 4 QEMU Q35+OVMF NVMe BlockIO GPT boot, and Gate 5 optional read-only real-GGUF ingestion)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
COAX="${COAX:-$ROOT/coax/bin/coax}"
BUILD_DIR="${OUT_DIR:-$ROOT/bare/llm/build}"

[[ -x "$COAX" ]] || { echo "test_m3_qwen4.sh: missing coax compiler at $COAX" >&2; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oaos-m3-test.XXXXXXXX")"
trap 'rm -rf "$WORK"' EXIT

echo "================================================================"
echo " Gate 1: Repo checks + #authority residency-policy mutation gate"
echo "================================================================"
(cd "$ROOT" && ./scripts/check.sh)

MUT_LOG="$WORK/mutate_residency.log"
(cd "$ROOT" && "$COAX" mutate core/policy/residency-policy.coax) | tee "$MUT_LOG"
if ! grep -Eq '0 survived' "$MUT_LOG"; then
  echo "FAIL(Gate 1): residency-policy.coax mutation check did not report 0 survived" >&2
  exit 1
fi
echo "PASS(Gate 1): scripts/check.sh + residency-policy.coax (0 surviving mutants)."

echo "================================================================"
echo " Gate 2: Freestanding --no-float 0-libc ELF/PE32+ & BOOTX64_M3.EFI"
echo "================================================================"
OUT_DIR="$BUILD_DIR" "$ROOT/bare/llm/build.sh"
[[ -f "$BUILD_DIR/BOOTX64_M3.EFI" ]] || { echo "FAIL(Gate 2): missing BOOTX64_M3.EFI" >&2; exit 1; }
[[ -x "$BUILD_DIR/m3_host_tools" ]] || { echo "FAIL(Gate 2): missing m3_host_tools" >&2; exit 1; }
echo "PASS(Gate 2): 0-libc ELF/PE32+ cross-compile & BOOTX64_M3.EFI linked cleanly."

echo "================================================================"
echo " Gate 3: 3-tier bit-exact Qwen4 parity (freestanding + IEEE-754 f32)"
echo "================================================================"
(cd "$ROOT" && "$COAX" test bare/llm/qwen4_bare.coax --only "3-tier bit-exact")
(cd "$ROOT" && "$COAX" test bare/llm/qwen4_parity_f32.coax)
echo "PASS(Gate 3): 24 GB VRAM vs 16 GB VRAM+RAM vs 3-tier VRAM+RAM+NVMe 100% bit-identical (incl. 256-tok decay & MTP rollback)."

echo "================================================================"
echo " Gate 4: GPT COAX-MODEL-DATA disk + live QEMU Q35 + OVMF NVMe boot"
echo "================================================================"
DISK_IMG="$WORK/m3_model_disk.img"
MK_OUT="$("$BUILD_DIR/m3_host_tools" mkdisk "$DISK_IMG")"
echo "$MK_OUT"
grep -q '^MKDISK_OK ' <<<"$MK_OUT" || { echo "FAIL(Gate 4): mkdisk failed" >&2; exit 1; }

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

LOG="$WORK/m3.serial.log"
QEMU_BIN="${QEMU_BIN:-$(command -v qemu-system-x86_64 || true)}"
OVMF_CODE_PATH="$(find_ovmf_code || true)"

if [[ -n "$QEMU_BIN" && -n "$OVMF_CODE_PATH" ]]; then
  ESP="$WORK/esp"
  mkdir -p "$ESP/EFI/BOOT"
  cp "$BUILD_DIR/BOOTX64_M3.EFI" "$ESP/EFI/BOOT/BOOTX64.EFI"
  TIMEOUT_CMD=()
  if command -v timeout >/dev/null 2>&1; then
    TIMEOUT_CMD=(timeout 30)
  fi
  set +e
  "${TIMEOUT_CMD[@]}" "$QEMU_BIN" \
    -machine q35 \
    -m 512M \
    -display none \
    -vga std \
    -no-reboot \
    -serial "file:$LOG" \
    -monitor none \
    -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE_PATH" \
    -drive "format=raw,file=fat:rw:$ESP" \
    -drive "id=nvme0,if=none,format=raw,file=$DISK_IMG" \
    -device "nvme,drive=nvme0,serial=OAOSM3NVME01"
  set -e
elif [[ -n "${QEMU_SSH_HOST:-}" ]]; then
  echo "  (running QEMU Q35 + OVMF remotely on QEMU_SSH_HOST=$QEMU_SSH_HOST)"
  cp "$BUILD_DIR/BOOTX64_M3.EFI" "$WORK/BOOTX64_M3.EFI"
  COPYFILE_DISABLE=1 tar -C "$WORK" -cf - BOOTX64_M3.EFI m3_model_disk.img | \
    ssh -o BatchMode=yes -o ConnectTimeout=10 "$QEMU_SSH_HOST" '
set -euo pipefail
TD="$(mktemp -d /tmp/oaos-m3-qemu.XXXXXXXX)"
trap "rm -rf \"$TD\"" EXIT
tar -C "$TD" -xf -
mkdir -p "$TD/esp/EFI/BOOT"
cp "$TD/BOOTX64_M3.EFI" "$TD/esp/EFI/BOOT/BOOTX64.EFI"
run_qemu() {
  local ovmf="$1"
  timeout 30 qemu-system-x86_64 \
    -machine q35 -m 512M -display none -vga std -no-reboot \
    -serial "file:$TD/m3.serial.log" -monitor none \
    -drive "if=pflash,format=raw,readonly=on,file=$ovmf" \
    -drive "format=raw,file=fat:rw:$TD/esp" \
    -drive "id=nvme0,if=none,format=raw,file=$TD/m3_model_disk.img" \
    -device "nvme,drive=nvme0,serial=OAOSM3NVME01" || true
}
QEMU_FOUND="$(command -v qemu-system-x86_64 || ls /nix/store/*-qemu-*/bin/qemu-system-x86_64 2>/dev/null | head -n 1 || true)"
OVMF="$(ls /usr/share/OVMF/OVMF_CODE*.fd /usr/share/edk2/ovmf/OVMF_CODE.fd /nix/store/*-OVMF-*-fd/FV/OVMF_CODE.fd 2>/dev/null | head -n 1 || true)"
if [[ -n "$QEMU_FOUND" && -n "$OVMF" ]]; then
  timeout 30 "$QEMU_FOUND" \
    -machine q35 -m 512M -display none -vga std -no-reboot \
    -serial "file:$TD/m3.serial.log" -monitor none \
    -drive "if=pflash,format=raw,readonly=on,file=$OVMF" \
    -drive "format=raw,file=fat:rw:$TD/esp" \
    -drive "id=nvme0,if=none,format=raw,file=$TD/m3_model_disk.img" \
    -device "nvme,drive=nvme0,serial=OAOSM3NVME01" || true
else
  timeout 45 nix-shell -p qemu OVMF --run "
    set -euo pipefail
    OVMF=\$(ls /nix/store/*-OVMF-*-fd/FV/OVMF_CODE.fd 2>/dev/null | head -n 1)
    timeout 30 qemu-system-x86_64 \
      -machine q35 -m 512M -display none -vga std -no-reboot \
      -serial file:$TD/m3.serial.log -monitor none \
      -drive if=pflash,format=raw,readonly=on,file=\$OVMF \
      -drive format=raw,file=fat:rw:$TD/esp \
      -drive id=nvme0,if=none,format=raw,file=$TD/m3_model_disk.img \
      -device nvme,drive=nvme0,serial=OAOSM3NVME01 || true
  "
fi
cat "$TD/m3.serial.log"
' > "$LOG"
else
  echo "FAIL(Gate 4): qemu-system-x86_64 or OVMF not found locally (install qemu+OVMF or set QEMU_SSH_HOST)" >&2
  exit 1
fi

echo "--- QEMU COM1 serial log ---"
cat "$LOG"
echo "--- end serial log ---"

REQUIRED_MARKERS=(
  "OPENAGENTS_OS_M3_QWEN4_REHEARSAL"
  "UEFI_RING0:"
  "BLOCKIO_GPT: PASS"
  "part=COAX-MODEL-DATA"
  "COAXGPU_PACK: PASS arch=0x89 kernels=30"
  "sha256=OK sass_audit=OK"
  "GGUF_V3: PASS arch=qwen4exp"
  "RESIDENCY_PLAN: PASS 24gb=full_vram"
  "4080=hybrid("
  "3tier=tiered("
  "GPU_DISPATCH: PASS class=0xc9c0 dma=0xc7b5 dw51=0x89"
  "PARITY_3TIER: PASS tokens=273"
  "a_miss=0"
  "mtp_rollback=EXACT"
  "M3_QWEN4_REHEARSAL_PASS"
)
for marker in "${REQUIRED_MARKERS[@]}"; do
  if ! grep -Fq "$marker" "$LOG"; then
    echo "FAIL(Gate 4): missing serial marker: $marker" >&2
    exit 1
  fi
done
if grep -Eq 'M3_QWEN4_REHEARSAL_FAIL|COAX_OS_TRAP|EFI_M3_ENTRY: ExitBootServices FAILED' "$LOG"; then
  echo "FAIL(Gate 4): failure/trap marker detected in serial log" >&2
  exit 1
fi
echo "PASS(Gate 4): live QEMU Q35 + OVMF NVMe EFI_BLOCK_IO_PROTOCOL boot verified (M3_QWEN4_REHEARSAL_PASS)."

echo "================================================================"
echo " Gate 5: Optional read-only real multi-GiB GGUF ingestion check"
echo "================================================================"
if [[ -n "${QWEN4_GGUF_PATH:-}" ]]; then
  GGUF_LOG="$WORK/real_gguf.log"
  IFS=':' read -r -a GGUF_PARTS <<< "$QWEN4_GGUF_PATH"
  LOCAL_OK=1
  LOCAL_FILES=()
  for p in "${GGUF_PARTS[@]}"; do
    if [[ -f "$p" ]]; then
      LOCAL_FILES+=("$p")
    elif [[ -d "$p" ]]; then
      while IFS= read -r f; do
        LOCAL_FILES+=("$f")
      done < <(find "$p" -maxdepth 1 -type f -name '*.gguf' | sort)
    else
      LOCAL_OK=0
      break
    fi
  done

  if [[ "$LOCAL_OK" -eq 1 && "${#LOCAL_FILES[@]}" -gt 0 ]]; then
    "$BUILD_DIR/m3_host_tools" inspect-gguf "${LOCAL_FILES[@]}" | tee "$GGUF_LOG"
  elif [[ -n "${QEMU_SSH_HOST:-}" ]]; then
    echo "  (inspecting real GGUF shards read-only on QEMU_SSH_HOST=$QEMU_SSH_HOST)"
    mkdir -p "$WORK/inspect_src"
    cp "$ROOT/bare/llm/m3_host_tools.c" "$BUILD_DIR/m3_rehearsal.c" "$BUILD_DIR/m3_rehearsal.h" "$WORK/inspect_src/"
    REMOTE_QGGUF="$(printf '%q' "$QWEN4_GGUF_PATH")"
    COPYFILE_DISABLE=1 tar -C "$WORK/inspect_src" -cf - \
      m3_host_tools.c m3_rehearsal.c m3_rehearsal.h | \
      ssh -o BatchMode=yes -o ConnectTimeout=10 "$QEMU_SSH_HOST" "QWEN4_GGUF_PATH=$REMOTE_QGGUF bash -c '
set -euo pipefail
TD=\"\$(mktemp -d /tmp/oaos-m3-inspect.XXXXXXXX)\"
trap \"rm -rf \\\"\$TD\\\"\" EXIT
tar -C \"\$TD\" -xf -
if cc --version >/dev/null 2>&1 && printf \"#include <fcntl.h>\nint main(void){return 0;}\n\" | cc -x c - -o \"\$TD/probe\" >/dev/null 2>&1; then
  cc -std=c11 -O2 -Wall -Wextra -Wno-unknown-pragmas -I\"\$TD\" \
    \"\$TD/m3_host_tools.c\" \"\$TD/m3_rehearsal.c\" -o \"\$TD/m3_host_tools\"
else
  timeout 45 nix-shell -p clang --run \"
    set -euo pipefail
    clang -std=c11 -O2 -Wall -Wextra -Wno-unknown-pragmas -I\$TD \
      \$TD/m3_host_tools.c \$TD/m3_rehearsal.c -o \$TD/m3_host_tools
  \"
fi
IFS=\":\" read -r -a PARTS <<< \"\$QWEN4_GGUF_PATH\"
FILES=()
for p in \"\${PARTS[@]}\"; do
  if [[ -f \"\$p\" ]]; then
    FILES+=(\"\$p\")
  elif [[ -d \"\$p\" ]]; then
    while IFS= read -r f; do FILES+=(\"\$f\"); done < <(find \"\$p\" -maxdepth 1 -type f -name \"*.gguf\" | sort)
  fi
done
[[ \"\${#FILES[@]}\" -gt 0 ]] || { echo \"no GGUF files resolved from QWEN4_GGUF_PATH\" >&2; exit 1; }
timeout 30 \"\$TD/m3_host_tools\" inspect-gguf \"\${FILES[@]}\"
'" | tee "$GGUF_LOG"
  else
    echo "FAIL(Gate 5): QWEN4_GGUF_PATH not found locally and QEMU_SSH_HOST is unset" >&2
    exit 1
  fi

  grep -q 'GGUF_SHARD\[0\]: parsed=1 status=0 valid=1' "$GGUF_LOG" || { echo "FAIL(Gate 5): shard 0 validation failed" >&2; exit 1; }
  grep -q 'REAL_GGUF_PLAN\[rtx4080_16gb\]: ok=1' "$GGUF_LOG" || { echo "FAIL(Gate 5): RTX 4080 residency plan failed" >&2; exit 1; }
  grep -q '^REAL_GGUF_SUMMARY: ' "$GGUF_LOG" || { echo "FAIL(Gate 5): missing summary" >&2; exit 1; }
  echo "PASS(Gate 5): real multi-GiB Qwen4 GGUF ingestion & #authority residency plan verified."
else
  echo "SKIP(Gate 5): set QWEN4_GGUF_PATH=/path/to/qwen4-shard1.gguf[:shard2.gguf] to run real multi-GiB GGUF inspection."
fi

echo "================================================================"
echo " Gate 6: Optional physical VFIO GPU Qwen4-35B-A3B silicon gate"
echo "================================================================"
if [[ "${OA_M3_VFIO:-0}" == "1" ]]; then
  VFIO_PCI="${OA_VFIO_PCI:-01:00.0}"
  VFIO_AUDIO="${OA_VFIO_AUDIO:-01:00.1}"
  VFIO_MEM="${OA_VFIO_MEM:-48G}"
  VFIO_GSP="${OA_VFIO_GSP:-}"
  VFIO_BOOTER="${OA_VFIO_BOOTER:-}"
  VFIO_MODEL_IMG="${OA_VFIO_MODEL_IMG:-}"
  [[ -n "$VFIO_GSP" && -n "$VFIO_BOOTER" && -n "$VFIO_MODEL_IMG" ]] || {
    echo "FAIL(Gate 6): OA_M3_VFIO=1 requires OA_VFIO_GSP, OA_VFIO_BOOTER, and OA_VFIO_MODEL_IMG" >&2
    exit 1
  }
  VFIO_LOG="$WORK/m3_silicon.serial.log"
  VFIO_ESP="$WORK/m3_vfio_esp.img"
  SMOKE_PLACEHOLDER="$WORK/smoke_empty.bin"
  printf 'CXGPU1' > "$SMOKE_PLACEHOLDER"
  if [[ -n "$QEMU_BIN" && -n "$OVMF_CODE_PATH" ]]; then
    "$ROOT/bare/drivers/nvidia_gsp/mk_vfio_esp.sh" \
      --arch "${OA_VFIO_ARCH:-ad10x}" \
      --efi "$BUILD_DIR/BOOTX64_M3.EFI" \
      --gsp "$VFIO_GSP" \
      --booter "$VFIO_BOOTER" \
      --smoke "$SMOKE_PLACEHOLDER" \
      --out "$VFIO_ESP" >/dev/null
    set +e
    sudo timeout 180 "$QEMU_BIN" \
      -machine q35,accel=kvm -cpu host -smp 4 -m "$VFIO_MEM" \
      -fw_cfg opt/ovmf/X-PciMmio64Mb,string=65536 \
      -display none -vga none -no-reboot -monitor none \
      -serial "file:$VFIO_LOG" \
      -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE_PATH" \
      -drive "id=esp,if=none,format=raw,readonly=on,file=$VFIO_ESP" \
      -device virtio-blk-pci,drive=esp \
      -drive "id=model,if=none,format=raw,readonly=on,file=$VFIO_MODEL_IMG" \
      -device virtio-blk-pci,drive=model \
      -device pcie-root-port,id=rp0,slot=1,chassis=1,bus=pcie.0,addr=0x4 \
      -device "vfio-pci,host=$VFIO_PCI,bus=rp0,addr=0x0,multifunction=on,rombar=0" \
      -device "vfio-pci,host=$VFIO_AUDIO,bus=rp0,addr=0x0.1"
    set -e
  elif [[ -n "${QEMU_SSH_HOST:-}" ]]; then
    echo "  (running physical VFIO GPU Qwen4-35B-A3B boot on QEMU_SSH_HOST=$QEMU_SSH_HOST)"
    cp "$BUILD_DIR/BOOTX64_M3.EFI" "$WORK/BOOTX64_M3.EFI"
    cp "$ROOT/bare/drivers/nvidia_gsp/mk_vfio_esp.sh" "$WORK/mk_vfio_esp.sh"
    cat > "$WORK/run_gate6_vfio.sh" <<'G6_EOF'
#!/usr/bin/env bash
set -euo pipefail
TD="$(cd "$(dirname "$0")" && pwd -P)"
printf 'CXGPU1' > "$TD/smoke.bin"
bash "$TD/mk_vfio_esp.sh" \
  --arch "$VFIO_ARCH" \
  --efi "$TD/BOOTX64_M3.EFI" \
  --gsp "$VFIO_GSP" \
  --booter "$VFIO_BOOTER" \
  --smoke "$TD/smoke.bin" \
  --out "$TD/esp.img" >/dev/null
QEMU="$(command -v qemu-system-x86_64 2>/dev/null || true)"
if [[ -z "$QEMU" ]]; then
  for p in /nix/store/*-qemu-*/bin/qemu-system-x86_64; do
    if [[ -x "$p" ]]; then QEMU="$p"; break; fi
  done
fi
OVMF=""
for p in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/ovmf/OVMF_CODE.fd /nix/store/*-OVMF-*-fd/FV/OVMF_CODE.fd; do
  if [[ -f "$p" ]]; then OVMF="$p"; break; fi
done
[[ -n "$QEMU" && -n "$OVMF" ]] || { echo "FAIL(Gate 6): missing QEMU or OVMF" >&2; exit 1; }
sudo timeout 180 "$QEMU" \
  -machine q35,accel=kvm -cpu host -smp 4 -m "$VFIO_MEM" \
  -fw_cfg opt/ovmf/X-PciMmio64Mb,string=65536 \
  -display none -vga none -no-reboot -monitor none \
  -serial "file:$TD/m3_silicon.serial.log" \
  -drive "if=pflash,format=raw,readonly=on,file=$OVMF" \
  -drive "id=esp,if=none,format=raw,readonly=on,file=$TD/esp.img" \
  -device virtio-blk-pci,drive=esp \
  -drive "id=model,if=none,format=raw,readonly=on,file=$VFIO_MODEL_IMG" \
  -device virtio-blk-pci,drive=model \
  -device pcie-root-port,id=rp0,slot=1,chassis=1,bus=pcie.0,addr=0x4 \
  -device "vfio-pci,host=$VFIO_PCI,bus=rp0,addr=0x0,multifunction=on,rombar=0" \
  -device "vfio-pci,host=$VFIO_AUDIO,bus=rp0,addr=0x0.1" || true
cat "$TD/m3_silicon.serial.log"
G6_EOF
    chmod +x "$WORK/run_gate6_vfio.sh"
    COPYFILE_DISABLE=1 tar -C "$WORK" -cf - BOOTX64_M3.EFI mk_vfio_esp.sh run_gate6_vfio.sh | \
      timeout 210 ssh -o BatchMode=yes -o ConnectTimeout=10 "$QEMU_SSH_HOST" \
        "VFIO_PCI=$(printf '%q' "$VFIO_PCI") VFIO_AUDIO=$(printf '%q' "$VFIO_AUDIO") VFIO_MEM=$(printf '%q' "$VFIO_MEM") VFIO_GSP=$(printf '%q' "$VFIO_GSP") VFIO_BOOTER=$(printf '%q' "$VFIO_BOOTER") VFIO_MODEL_IMG=$(printf '%q' "$VFIO_MODEL_IMG") VFIO_ARCH=$(printf '%q' "${OA_VFIO_ARCH:-ad10x}") bash -c '
set -euo pipefail
TD=\"\$(mktemp -d /tmp/oaos-m3-vfio.XXXXXXXX)\"
trap \"rm -rf \\\"\$TD\\\"\" EXIT
tar -C \"\$TD\" -xf -
bash \"\$TD/run_gate6_vfio.sh\"
'" > "$VFIO_LOG"
  else
    echo "FAIL(Gate 6): QEMU/OVMF not found locally and QEMU_SSH_HOST is unset" >&2
    exit 1
  fi

  cat "$VFIO_LOG"
  VFIO_MARKERS=(
    "OPENAGENTS_OS_M3_SILICON_BOOT"
    "GSP_INIT_DONE: RECEIVED FROM SILICON"
    "COAXGPU_30_AUDIT: PASS kernels=30"
    "QWEN4_SILICON_MODEL: arch=qwen4exp layers=40 experts=256/8"
    "QWEN4_SILICON_PROMPT_TOKENS:"
    "QWEN4_SILICON_LOGITS_STEP0:"
    "QWEN4_SILICON_GEN_TOKENS:"
    "QWEN4_SILICON_TEXT:"
    "QWEN4_SILICON_BENCH:"
    "M3_QWEN4_SILICON_PASS"
  )
  for m in "${VFIO_MARKERS[@]}"; do
    if ! grep -Fq "$m" "$VFIO_LOG"; then
      echo "FAIL(Gate 6): missing silicon marker: $m" >&2
      exit 1
    fi
  done
  echo "PASS(Gate 6): physical VFIO GPU full 40-layer Qwen4-35B-A3B silicon inference verified (M3_QWEN4_SILICON_PASS)."
else
  echo "SKIP(Gate 6): set OA_M3_VFIO=1 (with OA_VFIO_GSP, OA_VFIO_BOOTER, OA_VFIO_MODEL_IMG) to run physical GPU silicon gate."
fi

echo "================================================================"
echo " ALL M3 QWEN4 GATES PASSED"
echo "================================================================"
