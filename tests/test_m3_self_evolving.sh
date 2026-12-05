#!/usr/bin/env bash
# Firm reason: 5 (end-to-end M3 self-evolving OS verification harness: Gate 1 repo+mutation checks, Gate 2 freestanding 0-libc PE32+/ELF cross-compile, Gate 3 native self-evolving loop tests, Gate 4 live QEMU Q35+OVMF Ring-0 e1000 HTTP/SSE & patch_web_ui curl proof)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
COAX="${COAX:-$ROOT/coax/bin/coax}"
BUILD_DIR="${OUT_DIR:-$ROOT/bare/drivers/net/build}"

[[ -x "$COAX" ]] || { echo "test_m3_self_evolving.sh: missing coax compiler at $COAX" >&2; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oaos-m3os-test.XXXXXXXX")"
trap 'rm -rf "$WORK"' EXIT

echo "================================================================"
echo " Gate 1: Repo checks + #authority 0-mutant gates"
echo "================================================================"
(cd "$ROOT" && ./scripts/check.sh)

for pol in core/policy/script-vm-policy.coax core/agent/tool_harness.coax; do
  MUT_LOG="$WORK/$(basename "$pol").mut.log"
  (cd "$ROOT" && "$COAX" mutate "$pol") | tee "$MUT_LOG"
  if ! grep -Eq '0 survived' "$MUT_LOG"; then
    echo "FAIL(Gate 1): $pol did not report 0 survived" >&2
    exit 1
  fi
done
echo "PASS(Gate 1): scripts/check.sh + script-vm-policy.coax + tool_harness.coax (0 surviving mutants)."

echo "================================================================"
echo " Gate 2: Freestanding --no-float 0-libc ELF/PE32+ & BOOTX64_M3_OS.EFI"
echo "================================================================"
OUT_DIR="$BUILD_DIR" "$ROOT/bare/drivers/net/build.sh"
[[ -f "$BUILD_DIR/BOOTX64_M3_OS.EFI" ]] || { echo "FAIL(Gate 2): missing BOOTX64_M3_OS.EFI" >&2; exit 1; }
echo "PASS(Gate 2): 0-libc ELF/PE32+ cross-compile & BOOTX64_M3_OS.EFI verified."

echo "================================================================"
echo " Gate 3: Self-evolving OS loop E2E unit & protocol checks"
echo "================================================================"
(cd "$ROOT" && "$COAX" test core/apps/os_api.coax --only "os_api")
(cd "$ROOT" && "$COAX" test bare/vm/script_vm.coax --only "script_vm")
(cd "$ROOT" && "$COAX" test core/apps/app_registry.coax --only "app_registry")
(cd "$ROOT" && "$COAX" test core/wm/split_wm.coax --only "split_wm")
(cd "$ROOT" && "$COAX" test bare/drivers/net/net_stack.coax --only "net_stack")
echo "PASS(Gate 3): JSON+XML tools, sysmon, #script VM, coax compat hot-reload, fault isolation, split WM, and net stack passed."

echo "================================================================"
echo " Gate 4: Live QEMU Q35 + OVMF Ring-0 Networking & Live curl Proof"
echo "================================================================"

find_ovmf_code() {
  if [[ -n "${OVMF_CODE:-}" && -f "$OVMF_CODE" ]]; then
    echo "$OVMF_CODE"; return 0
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
    if [[ -f "$c" ]]; then echo "$c"; return 0; fi
  done
  if [[ -n "${NIX_PROFILES:-}" || -d /nix/store ]]; then
    local nix_fd
    nix_fd="$(ls /nix/store/*-OVMF-*-fd/FV/OVMF_CODE.fd 2>/dev/null | head -n 1 || true)"
    if [[ -n "$nix_fd" && -f "$nix_fd" ]]; then echo "$nix_fd"; return 0; fi
  fi
  return 1
}

run_live_qemu_harness() {
  local efi_path="$1"
  local ovmf_path="$2"
  local run_dir="$3"
  local port="$4"

  mkdir -p "$run_dir/esp/EFI/BOOT"
  cp "$efi_path" "$run_dir/esp/EFI/BOOT/BOOTX64.EFI"
  local log="$run_dir/m3os.serial.log"
  : > "$log"

  local qpid=""
  cleanup_qemu() {
    if [[ -n "$qpid" ]]; then
      kill "$qpid" 2>/dev/null || true
      sleep 0.2
      kill -9 "$qpid" 2>/dev/null || true
      wait "$qpid" 2>/dev/null || true
    fi
  }
  trap cleanup_qemu RETURN

  timeout 45 qemu-system-x86_64 \
    -machine q35 \
    -m 512M \
    -display none \
    -vga std \
    -no-reboot \
    -serial "file:$log" \
    -monitor none \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:${port}-:8080" \
    -device "e1000,netdev=n0" \
    -drive "if=pflash,format=raw,readonly=on,file=$ovmf_path" \
    -drive "format=raw,file=fat:rw:$run_dir/esp" &
  qpid=$!

  local ready=0
  local i
  for i in $(seq 1 100); do
    if grep -Fq "RING0_HTTP_READY" "$log" 2>/dev/null; then
      ready=1
      break
    fi
    if ! kill -0 "$qpid" 2>/dev/null; then
      break
    fi
    sleep 0.2
  done
  if [[ "$ready" -ne 1 ]]; then
    echo "FAIL(Gate 4): Ring-0 HTTP server did not reach RING0_HTTP_READY" >&2
    cat "$log" >&2 || true
    return 1
  fi

  echo "--- [curl 1] GET /health ---"
  local h_out
  h_out="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${port}/health")"
  echo "$h_out"
  grep -Fq '"status":"ok"' <<<"$h_out"
  grep -Fq '"profile":"bare-ring0"' <<<"$h_out"

  echo "--- [curl 2] GET /v1/models ---"
  local m_out
  m_out="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${port}/v1/models")"
  echo "$m_out"
  grep -Fq '"id":"qwen4-35b-a3b"' <<<"$m_out"

  echo "--- [curl 3] GET / (initial Ring-0 Web UI HTML) ---"
  local ui_before
  ui_before="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${port}/")"
  echo "$ui_before"
  grep -Fq 'OpenAgents OS Ring-0 Console' <<<"$ui_before"

  echo "--- [curl 4] GET /apps/pong (live #script source from Ring-0 RAM) ---"
  local app_out
  app_out="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${port}/apps/pong")"
  echo "$app_out" | head -n 6
  grep -Fq 'combo: s32 = 5;' <<<"$app_out"

  echo "--- [curl 5] POST /v1/chat/completions (live Ring-0 SSE streaming tokens) ---"
  local sse_out
  sse_out="$(timeout 10 curl -sfN --max-time 8 -X POST "http://127.0.0.1:${port}/v1/chat/completions" \
    -H 'Content-Type: application/json' \
    -d '{"model":"qwen4-35b-a3b","stream":true,"messages":[{"role":"user","content":"Hello Ring-0"}]}')"
  echo "$sse_out"
  grep -Fq 'data: {"id":"oaos-m3"' <<<"$sse_out"
  grep -Fq 'OpenAgents' <<<"$sse_out"
  grep -Fq 'data: [DONE]' <<<"$sse_out"

  echo "--- [curl 6] POST /v1/chat/completions (trigger live Ring-0 patch_web_ui via Qwen XML tool call) ---"
  local patch_sse
  patch_sse="$(timeout 10 curl -sfN --max-time 8 -X POST "http://127.0.0.1:${port}/v1/chat/completions" \
    -H 'Content-Type: application/json' \
    -d '{"model":"qwen4-35b-a3b","stream":true,"messages":[{"role":"user","content":"Please execute patch_web_ui now"}]}')"
  echo "$patch_sse"
  grep -Fq 'OK: web_ui patched' <<<"$patch_sse"
  grep -Fq 'data: [DONE]' <<<"$patch_sse"

  echo "--- [curl 7] GET / (verify live-patched HTML returned from Ring-0!) ---"
  local ui_after
  ui_after="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${port}/")"
  echo "$ui_after"
  grep -Fq 'OpenAgents OS Ring-0 (Live Self-Patched!)' <<<"$ui_after"

  # Request clean Ring-0 ACPI S5 shutdown and wait briefly for COM1 flush
  timeout 6 curl -sf --max-time 4 -X POST "http://127.0.0.1:${port}/shutdown" >/dev/null || true
  for i in $(seq 1 25); do
    if ! kill -0 "$qpid" 2>/dev/null; then break; fi
    sleep 0.1
  done
  cleanup_qemu
  trap - RETURN

  echo "--- QEMU COM1 serial log ---"
  cat "$log"
  echo "--- end serial log ---"
}

QEMU_BIN="${QEMU_BIN:-$(command -v qemu-system-x86_64 || true)}"
OVMF_CODE_PATH="$(find_ovmf_code || true)"
TRANSCRIPT="$WORK/gate4.transcript.log"
HOST_PORT=$((18080 + ($$ % 1000)))

if [[ -n "$QEMU_BIN" && -n "$OVMF_CODE_PATH" ]]; then
  run_live_qemu_harness "$BUILD_DIR/BOOTX64_M3_OS.EFI" "$OVMF_CODE_PATH" "$WORK/qemu_local" "$HOST_PORT" | tee "$TRANSCRIPT"
elif [[ -n "${QEMU_SSH_HOST:-}" ]]; then
  echo "  (running live QEMU Q35 + OVMF + e1000 + curl remotely on QEMU_SSH_HOST=$QEMU_SSH_HOST)"
  cp "$BUILD_DIR/BOOTX64_M3_OS.EFI" "$WORK/BOOTX64_M3_OS.EFI"
  cat > "$WORK/remote_gate4.sh" <<'REMOTE_EOF'
#!/usr/bin/env bash
set -euo pipefail
TD="$(cd "$(dirname "$0")" && pwd -P)"
mkdir -p "$TD/esp/EFI/BOOT"
cp "$TD/BOOTX64_M3_OS.EFI" "$TD/esp/EFI/BOOT/BOOTX64.EFI"
LOG="$TD/m3os.serial.log"
: > "$LOG"

run_with_qemu() {
  local qemu_bin="$1"
  local ovmf_path="$2"
  local qpid=""
  cleanup_q() {
    if [[ -n "$qpid" ]]; then
      kill "$qpid" 2>/dev/null || true
      sleep 0.2
      kill -9 "$qpid" 2>/dev/null || true
      wait "$qpid" 2>/dev/null || true
    fi
  }
  trap cleanup_q EXIT

  timeout 45 "$qemu_bin" \
    -machine q35 -m 512M -display none -vga std -no-reboot \
    -serial "file:$LOG" -monitor none \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:${PORT}-:8080" \
    -device "e1000,netdev=n0" \
    -drive "if=pflash,format=raw,readonly=on,file=$ovmf_path" \
    -drive "format=raw,file=fat:rw:$TD/esp" &
  qpid=$!

  local ready=0
  for _ in $(seq 1 100); do
    if grep -Fq "RING0_HTTP_READY" "$LOG" 2>/dev/null; then ready=1; break; fi
    if ! kill -0 "$qpid" 2>/dev/null; then break; fi
    sleep 0.2
  done
  if [[ "$ready" -ne 1 ]]; then
    echo "FAIL(Gate 4): Ring-0 HTTP server did not reach RING0_HTTP_READY" >&2
    cat "$LOG" >&2 || true
    exit 1
  fi

  echo "--- [curl 1] GET /health ---"
  local h_out
  h_out="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/health")"
  echo "$h_out"
  grep -Fq '"status":"ok"' <<<"$h_out"
  grep -Fq '"profile":"bare-ring0"' <<<"$h_out"

  echo "--- [curl 2] GET /v1/models ---"
  local m_out
  m_out="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/v1/models")"
  echo "$m_out"
  grep -Fq '"id":"qwen4-35b-a3b"' <<<"$m_out"

  echo "--- [curl 3] GET / (initial Ring-0 Web UI HTML) ---"
  local ui_before
  ui_before="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/")"
  echo "$ui_before"
  grep -Fq 'OpenAgents OS Ring-0 Console' <<<"$ui_before"

  echo "--- [curl 4] GET /apps/pong (live #script source from Ring-0 RAM) ---"
  local app_out
  app_out="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/apps/pong")"
  echo "$app_out" | head -n 6
  grep -Fq 'combo: s32 = 5;' <<<"$app_out"

  echo "--- [curl 5] POST /v1/chat/completions (live Ring-0 SSE streaming tokens) ---"
  local sse_out
  sse_out="$(timeout 10 curl -sfN --max-time 8 -X POST "http://127.0.0.1:${PORT}/v1/chat/completions" \
    -H 'Content-Type: application/json' \
    -d '{"model":"qwen4-35b-a3b","stream":true,"messages":[{"role":"user","content":"Hello Ring-0"}]}')"
  echo "$sse_out"
  grep -Fq 'data: {"id":"oaos-m3"' <<<"$sse_out"
  grep -Fq 'OpenAgents' <<<"$sse_out"
  grep -Fq 'data: [DONE]' <<<"$sse_out"

  echo "--- [curl 6] POST /v1/chat/completions (trigger live Ring-0 patch_web_ui via Qwen XML tool call) ---"
  local patch_sse
  patch_sse="$(timeout 10 curl -sfN --max-time 8 -X POST "http://127.0.0.1:${PORT}/v1/chat/completions" \
    -H 'Content-Type: application/json' \
    -d '{"model":"qwen4-35b-a3b","stream":true,"messages":[{"role":"user","content":"Please execute patch_web_ui now"}]}')"
  echo "$patch_sse"
  grep -Fq 'OK: web_ui patched' <<<"$patch_sse"
  grep -Fq 'data: [DONE]' <<<"$patch_sse"

  echo "--- [curl 7] GET / (verify live-patched HTML returned from Ring-0!) ---"
  local ui_after
  ui_after="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/")"
  echo "$ui_after"
  grep -Fq 'OpenAgents OS Ring-0 (Live Self-Patched!)' <<<"$ui_after"

  timeout 6 curl -sf --max-time 4 -X POST "http://127.0.0.1:${PORT}/shutdown" >/dev/null || true
  for _ in $(seq 1 25); do
    if ! kill -0 "$qpid" 2>/dev/null; then break; fi
    sleep 0.1
  done
  cleanup_q
  qpid=""
  trap - EXIT

  echo "--- QEMU COM1 serial log ---"
  cat "$LOG"
  echo "--- end serial log ---"
}

QEMU_FOUND="$(command -v qemu-system-x86_64 || ls /nix/store/*-qemu-*/bin/qemu-system-x86_64 2>/dev/null | head -n 1 || true)"
OVMF="$(ls /usr/share/OVMF/OVMF_CODE*.fd /usr/share/edk2/ovmf/OVMF_CODE.fd /nix/store/*-OVMF-*-fd/FV/OVMF_CODE.fd 2>/dev/null | head -n 1 || true)"
if [[ -n "$QEMU_FOUND" && -n "$OVMF" ]]; then
  run_with_qemu "$QEMU_FOUND" "$OVMF"
else
  timeout 65 nix-shell -p qemu OVMF --run "PORT=$PORT bash '$TD/remote_gate4.sh'"
fi
REMOTE_EOF
  chmod +x "$WORK/remote_gate4.sh"
  COPYFILE_DISABLE=1 tar -C "$WORK" -cf - BOOTX64_M3_OS.EFI remote_gate4.sh | \
    timeout 80 ssh -o BatchMode=yes -o ConnectTimeout=10 "$QEMU_SSH_HOST" "
set -euo pipefail
TD=\"\$(mktemp -d /tmp/oaos-m3os.XXXXXXXX)\"
trap 'rm -rf \"\$TD\"' EXIT
tar -C \"\$TD\" -xf -
PORT=$HOST_PORT bash \"\$TD/remote_gate4.sh\"
" | tee "$TRANSCRIPT"
else
  echo "FAIL(Gate 4): qemu-system-x86_64 or OVMF not found locally (install qemu+OVMF or set QEMU_SSH_HOST)" >&2
  exit 1
fi

REQUIRED_MARKERS=(
  "OPENAGENTS_OS_M3_SELF_EVOLVING"
  "UEFI_RING0:"
  "GOP: 1280x800"
  "THEME_SWITCH: PASS json=amber xml=emerald changes=3"
  "COOP_LOOP: PASS sysmon=1 pong_slot=1 llm_steps=6 app_ticks=6 score=6"
  "HOT_RELOAD_PERSIST: PASS compat=preserve_additive prior_score=6 combo=5 new_score=11"
  "FAULT_ISOLATION: PASS kept_prior=1 syntax=E0100 recursion=E0983 bounds=OK gas=500000 pong_alive=1"
  "GOP_SPLIT_PANE: PASS 1280x800 readback=OK"
  "RING0_NET: PASS nic=e1000"
  "RING0_HTTP_READY"
  "HTTP_SSE_DONE: PASS"
  "HTTP_PATCH_WEB_UI: PASS"
  "M3_SELF_EVOLVING_OS_PASS"
)
for marker in "${REQUIRED_MARKERS[@]}"; do
  if ! grep -Fq "$marker" "$TRANSCRIPT"; then
    echo "FAIL(Gate 4): missing required marker: $marker" >&2
    exit 1
  fi
done
if grep -Eq 'M3_SELF_EVOLVING_OS_FAIL|COAX_OS_TRAP|CPU_EXCEPTION|EFI_M3OS_ENTRY: ExitBootServices FAILED' "$TRANSCRIPT"; then
  echo "FAIL(Gate 4): failure/trap marker detected in Ring-0 log" >&2
  exit 1
fi

echo "PASS(Gate 4): live QEMU Q35 + OVMF Ring-0 e1000 HTTP/SSE + live patch_web_ui + 1280x800 GOP verified!"

echo "================================================================"
echo " Gate 5: Optional physical VFIO GPU live Qwen4-35B-A3B OS + SSE"
echo "================================================================"
if [[ "${OA_M3_OS_VFIO:-0}" == "1" ]]; then
  VFIO_PCI="${OA_VFIO_PCI:-01:00.0}"
  VFIO_AUDIO="${OA_VFIO_AUDIO:-01:00.1}"
  VFIO_MEM="${OA_VFIO_MEM:-48G}"
  VFIO_GSP="${OA_VFIO_GSP:-}"
  VFIO_BOOTER="${OA_VFIO_BOOTER:-}"
  VFIO_MODEL_IMG="${OA_VFIO_MODEL_IMG:-}"
  VFIO_ARCH="${OA_VFIO_ARCH:-ad10x}"
  VFIO_PORT=$((19080 + ($$ % 900)))
  [[ -n "$VFIO_GSP" && -n "$VFIO_BOOTER" && -n "$VFIO_MODEL_IMG" ]] || {
    echo "FAIL(Gate 5): OA_M3_OS_VFIO=1 requires OA_VFIO_GSP, OA_VFIO_BOOTER, and OA_VFIO_MODEL_IMG" >&2
    exit 1
  }
  VFIO_OUT="$WORK/gate5.silicon.log"
  cat > "$WORK/run_gate5_vfio.sh" <<'G5_EOF'
#!/usr/bin/env bash
set -euo pipefail
TD="$(cd "$(dirname "$0")" && pwd -P)"
printf 'CXGPU1' > "$TD/smoke.bin"
bash "$TD/mk_vfio_esp.sh" \
  --arch "$VFIO_ARCH" \
  --efi "$TD/BOOTX64_M3_OS.EFI" \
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
[[ -n "$QEMU" && -n "$OVMF" ]] || { echo "FAIL(Gate 5): missing QEMU or OVMF" >&2; exit 1; }
LOG="$TD/m3os_silicon.serial.log"
: > "$LOG"
QPID=""
cleanup_v() {
  if [[ -n "$QPID" ]]; then
    sudo kill "$QPID" 2>/dev/null || true
    sleep 0.3
    sudo kill -9 "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
  fi
}
trap cleanup_v EXIT

sudo timeout 180 "$QEMU" \
  -machine q35,accel=kvm -cpu host -smp 4 -m "$VFIO_MEM" \
  -fw_cfg opt/ovmf/X-PciMmio64Mb,string=65536 \
  -display none -vga std -no-reboot -monitor none \
  -serial "file:$LOG" \
  -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:${VFIO_PORT}-:8080" \
  -device "e1000,netdev=n0" \
  -drive "if=pflash,format=raw,readonly=on,file=$OVMF" \
  -drive "id=esp,if=none,format=raw,readonly=on,file=$TD/esp.img" \
  -device virtio-blk-pci,drive=esp \
  -drive "id=model,if=none,format=raw,readonly=on,file=$VFIO_MODEL_IMG" \
  -device virtio-blk-pci,drive=model \
  -device pcie-root-port,id=rp0,slot=1,chassis=1,bus=pcie.0,addr=0x6 \
  -device "vfio-pci,host=$VFIO_PCI,bus=rp0,addr=0x0,multifunction=on,rombar=0" \
  -device "vfio-pci,host=$VFIO_AUDIO,bus=rp0,addr=0x0.1" &
QPID=$!

READY=0
for _ in $(seq 1 300); do
  if grep -Fq "RING0_HTTP_READY" "$LOG" 2>/dev/null; then READY=1; break; fi
  if ! sudo kill -0 "$QPID" 2>/dev/null; then break; fi
  sleep 0.5
done
if [[ "$READY" -ne 1 ]]; then
  echo "FAIL(Gate 5): did not reach RING0_HTTP_READY" >&2
  cat "$LOG" >&2 || true
  exit 1
fi

H1="$(timeout 10 curl -sf --max-time 8 "http://127.0.0.1:${VFIO_PORT}/health")"
echo "HEALTH_BEFORE=$H1"
grep -Fq '"live_gpu":true' <<<"$H1"

SSE1="$(timeout 30 curl -sfN --max-time 25 -X POST "http://127.0.0.1:${VFIO_PORT}/v1/chat/completions" \
  -H 'Content-Type: application/json' \
  -d '{"model":"qwen4-35b-a3b","stream":true,"messages":[{"role":"user","content":"The capital of France is"}]}')"
echo "$SSE1"
grep -Fq 'Paris' <<<"$SSE1"
grep -Fq 'data: [DONE]' <<<"$SSE1"

SSE2="$(timeout 15 curl -sfN --max-time 12 -X POST "http://127.0.0.1:${VFIO_PORT}/v1/chat/completions" \
  -H 'Content-Type: application/json' \
  -d '{"model":"qwen4-35b-a3b","stream":true,"messages":[{"role":"user","content":"Please execute patch_web_ui now"}]}')"
echo "$SSE2"
grep -Fq 'OK: web_ui patched' <<<"$SSE2"

UI_AFTER="$(timeout 10 curl -sf --max-time 8 "http://127.0.0.1:${VFIO_PORT}/")"
grep -Fq 'OpenAgents OS Ring-0 (Live Self-Patched!)' <<<"$UI_AFTER"

timeout 8 curl -sf --max-time 6 -X POST "http://127.0.0.1:${VFIO_PORT}/shutdown" >/dev/null || true
for _ in $(seq 1 30); do
  if ! sudo kill -0 "$QPID" 2>/dev/null; then break; fi
  sleep 0.2
done
cleanup_v
QPID=""
trap - EXIT
cat "$LOG"
G5_EOF
  chmod +x "$WORK/run_gate5_vfio.sh"
  cp "$BUILD_DIR/BOOTX64_M3_OS.EFI" "$WORK/BOOTX64_M3_OS.EFI"
  cp "$ROOT/bare/drivers/nvidia_gsp/mk_vfio_esp.sh" "$WORK/mk_vfio_esp.sh"
  if [[ -n "$QEMU_BIN" && -n "$OVMF_CODE_PATH" ]]; then
    VFIO_PCI="$VFIO_PCI" VFIO_AUDIO="$VFIO_AUDIO" VFIO_MEM="$VFIO_MEM" \
    VFIO_GSP="$VFIO_GSP" VFIO_BOOTER="$VFIO_BOOTER" VFIO_MODEL_IMG="$VFIO_MODEL_IMG" \
    VFIO_ARCH="$VFIO_ARCH" VFIO_PORT="$VFIO_PORT" \
      bash "$WORK/run_gate5_vfio.sh" | tee "$VFIO_OUT"
  elif [[ -n "${QEMU_SSH_HOST:-}" ]]; then
    COPYFILE_DISABLE=1 tar -C "$WORK" -cf - BOOTX64_M3_OS.EFI mk_vfio_esp.sh run_gate5_vfio.sh | \
      timeout 210 ssh -o BatchMode=yes -o ConnectTimeout=10 "$QEMU_SSH_HOST" \
        "VFIO_PCI=$(printf '%q' "$VFIO_PCI") VFIO_AUDIO=$(printf '%q' "$VFIO_AUDIO") VFIO_MEM=$(printf '%q' "$VFIO_MEM") VFIO_GSP=$(printf '%q' "$VFIO_GSP") VFIO_BOOTER=$(printf '%q' "$VFIO_BOOTER") VFIO_MODEL_IMG=$(printf '%q' "$VFIO_MODEL_IMG") VFIO_ARCH=$(printf '%q' "$VFIO_ARCH") VFIO_PORT=$(printf '%q' "$VFIO_PORT") bash -c '
set -euo pipefail
TD=\"\$(mktemp -d /tmp/oaos-m3os-vfio.XXXXXXXX)\"
trap \"rm -rf \\\"\$TD\\\"\" EXIT
tar -C \"\$TD\" -xf -
bash \"\$TD/run_gate5_vfio.sh\"
'" | tee "$VFIO_OUT"
  else
    echo "FAIL(Gate 5): QEMU/OVMF not found locally and QEMU_SSH_HOST is unset" >&2
    exit 1
  fi
  for m in "OPENAGENTS_OS_M3_SILICON_BOOT" "GSP_INIT_DONE: RECEIVED FROM SILICON" "QWEN4_SILICON_MODEL:" "GPU_TELEMETRY_LIVE:" "GOP_SPLIT_PANE: PASS 1280x800 readback=OK" "HTTP_LIVE_QWEN4_PREFILL:" "M3_SELF_EVOLVING_SILICON_PASS"; do
    if ! grep -Fq "$m" "$VFIO_OUT"; then
      echo "FAIL(Gate 5): missing silicon OS marker: $m" >&2
      exit 1
    fi
  done
  echo "PASS(Gate 5): physical VFIO GPU live Qwen4-35B-A3B self-evolving OS + Ring-0 HTTP/SSE verified (M3_SELF_EVOLVING_SILICON_PASS)!"
else
  echo "SKIP(Gate 5): set OA_M3_OS_VFIO=1 (with OA_VFIO_GSP, OA_VFIO_BOOTER, OA_VFIO_MODEL_IMG) to run physical GPU silicon OS gate."
fi

echo "================================================================"
echo " ALL M3 SELF-EVOLVING OS GATES PASSED"
echo "================================================================"
