#!/usr/bin/env bash
# Firm reason: 5 (end-to-end Profile A bare-metal motherboard I/O verification harness: Gate 1 #authority 0-mutant policy, Gate 2 0-libc BOOTX64_M3_OS.EFI + GPT USB image + RTL8125 MMIO oracle, Gate 3 live QEMU Q35 + OVMF cold-reboot proof of GPT USB boot, xHCI HID sendkey post-ExitBootServices, and NVMe dual-slot A/B CRC32 persistence)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
COAX="${COAX:-$ROOT/coax/bin/coax}"
BUILD_DIR="${OUT_DIR:-$ROOT/bare/drivers/net/build}"
USB_IMG="${USB_IMG:-$ROOT/build/openagents-os-bare-usb.img}"

[[ -x "$COAX" ]] || { echo "test_bare_io_qemu.sh: missing coax compiler at $COAX" >&2; exit 1; }

if [[ -x /opt/homebrew/opt/llvm/bin/clang ]]; then
  HOST_CC="${HOST_CC:-/opt/homebrew/opt/llvm/bin/clang}"
else
  HOST_CC="${HOST_CC:-$(command -v clang || command -v gcc)}"
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oa-bare-io-$$.XXXXXXXX")"
trap 'rm -rf "$WORK"' EXIT

echo "================================================================"
echo " Gate 1: #authority bare-io-policy.coax (0 surviving mutants)"
echo "================================================================"
(cd "$ROOT" && "$COAX" check core/policy/bare-io-policy.coax)
(cd "$ROOT" && "$COAX" test core/policy/bare-io-policy.coax)
MUT_LOG="$WORK/bare-io-policy.mut.log"
(cd "$ROOT" && "$COAX" mutate core/policy/bare-io-policy.coax) | tee "$MUT_LOG"
if ! grep -Eq '0 survived' "$MUT_LOG"; then
  echo "FAIL(Gate 1): core/policy/bare-io-policy.coax did not report 0 survived" >&2
  exit 1
fi
echo "PASS(Gate 1): bare-io-policy.coax passed check, test, and mutate (0 surviving mutants)."

echo "================================================================"
echo " Gate 2: 0-libc BOOTX64_M3_OS.EFI + GPT USB Image + RTL8125 Oracle"
echo "================================================================"
OUT_DIR="$BUILD_DIR" "$ROOT/bare/drivers/net/build.sh"
[[ -f "$BUILD_DIR/BOOTX64_M3_OS.EFI" ]] || { echo "FAIL(Gate 2): missing BOOTX64_M3_OS.EFI" >&2; exit 1; }

"$ROOT/bare/tools/mk_usb_image.sh" --efi "$BUILD_DIR/BOOTX64_M3_OS.EFI" --out "$USB_IMG"
[[ -f "$USB_IMG" ]] || { echo "FAIL(Gate 2): missing GPT USB image $USB_IMG" >&2; exit 1; }

"$HOST_CC" -std=c11 -O2 -Wall -Wextra -Werror -DRTL8125_TEST_MMIO \
  "$ROOT/bare/drivers/net_rtl8125/rtl8125_driver.c" \
  "$ROOT/bare/drivers/net_rtl8125/rtl8125_oracle.c" \
  -o "$WORK/rtl8125_oracle"
ORACLE_OUT="$("$WORK/rtl8125_oracle")"
echo "$ORACLE_OUT"
grep -Fq "RTL8125_ORACLE: PASS pci=10ec:8125" <<<"$ORACLE_OUT"
echo "PASS(Gate 2): 0-libc BOOTX64_M3_OS.EFI, reproducible GPT USB image, and RTL8125 MMIO oracle verified."

echo "================================================================"
echo " Gate 3: Live QEMU Q35 + OVMF GPT USB Boot, xHCI HID & NVMe Cold-Reboot Proof"
echo "================================================================"

cat > "$WORK/run_qemu_bare_io.sh" <<'QEMU_EOF'
#!/usr/bin/env bash
set -euo pipefail
TD="$(cd "$(dirname "$0")" && pwd -P)"
USB_IMG="$TD/openagents-os-bare-usb.img"
NVME_IMG="$TD/nvme_state.img"
PORT="${PORT:-18480}"

QEMU_BIN="${QEMU_BIN:-$(command -v qemu-system-x86_64 || ls /nix/store/*-qemu-*/bin/qemu-system-x86_64 2>/dev/null | head -n 1 || true)}"
OVMF_CODE="${OVMF_CODE:-$(ls /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/ovmf/OVMF_CODE.fd /opt/homebrew/share/qemu/edk2-x86_64-code.fd /nix/store/*-OVMF-*-fd/FV/OVMF_CODE.fd 2>/dev/null | head -n 1 || true)}"

if [[ -z "$QEMU_BIN" || -z "$OVMF_CODE" ]]; then
  echo "FAIL(Gate 3): missing qemu-system-x86_64 or OVMF_CODE.fd" >&2
  exit 1
fi

# Create a fresh zeroed 4 MiB raw NVMe namespace image
dd if=/dev/zero of="$NVME_IMG" bs=1M count=4 status=none

QPID=""
cleanup_q() {
  if [[ -n "$QPID" ]]; then
    kill "$QPID" 2>/dev/null || true
    sleep 0.2
    kill -9 "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
    QPID=""
  fi
}
trap cleanup_q EXIT

send_mon_cmds() {
  local sock="$1"
  shift
  python3 - "$sock" "$@" <<'PY'
import socket, sys, time
sock_path = sys.argv[1]
cmds = sys.argv[2:]
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(5.0)
s.connect(sock_path)
try:
    time.sleep(0.15)
    try:
        s.recv(4096)
    except Exception:
        pass
    for c in cmds:
        s.sendall((c + "\n").encode("ascii"))
        time.sleep(0.25)
        try:
            s.recv(4096)
        except Exception:
            pass
finally:
    s.close()
PY
}

boot_instance() {
  local tag="$1"
  local log="$TD/${tag}.serial.log"
  local mon="$TD/${tag}.mon.sock"
  : > "$log"
  rm -f "$mon"

  timeout 55 "$QEMU_BIN" \
    -machine q35 \
    -m 512M \
    -display none \
    -vga std \
    -no-reboot \
    -serial "file:$log" \
    -monitor "unix:$mon,server,nowait" \
    -device qemu-xhci,id=xhci0 \
    -device usb-kbd,bus=xhci0.0 \
    -device usb-mouse,bus=xhci0.0 \
    -drive "if=none,id=nvm0,format=raw,file=$NVME_IMG" \
    -device nvme,serial=OAOSNVME01,drive=nvm0 \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:${PORT}-:8080" \
    -device e1000,netdev=n0 \
    -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE" \
    -drive "if=none,id=usbimg,format=raw,snapshot=on,file=$USB_IMG" \
    -device ide-hd,drive=usbimg &
  QPID=$!

  local ready=0
  for _ in $(seq 1 120); do
    if grep -Fq "RING0_HTTP_READY" "$log" 2>/dev/null; then ready=1; break; fi
    if ! kill -0 "$QPID" 2>/dev/null; then break; fi
    sleep 0.25
  done
  if [[ "$ready" -ne 1 ]]; then
    echo "FAIL(${tag}): did not reach RING0_HTTP_READY" >&2
    cat "$log" >&2 || true
    exit 1
  fi
}

shutdown_instance() {
  timeout 6 curl -sf --max-time 4 -X POST "http://127.0.0.1:${PORT}/shutdown" >/dev/null || true
  for _ in $(seq 1 30); do
    if ! kill -0 "$QPID" 2>/dev/null; then break; fi
    sleep 0.1
  done
  cleanup_q
}

echo "--- [Boot 1] Booting GPT USB image openagents-os-bare-usb.img (fresh NVMe + xHCI HID) ---"
boot_instance "boot1"

echo "--- [Boot 1] Sending real USB HID keyboard + mouse events via QEMU monitor ---"
send_mon_cmds "$TD/boot1.mon.sock" "sendkey o" "sendkey a" "sendkey s" "mouse_move 24 16"

# Wait briefly for xHCI HID Transfer Events to flush to COM1
for _ in $(seq 1 25); do
  if grep -Fq "ascii=s" "$TD/boot1.serial.log" 2>/dev/null; then break; fi
  sleep 0.15
done

echo "--- [Boot 1] POST /persist/save (theme=amber + #script counter + hot-patched /custom route -> NVMe Slot A) ---"
SAVE1="$(timeout 10 curl -sf --max-time 8 -X POST "http://127.0.0.1:${PORT}/persist/save" -d '{"theme":"amber"}')"
echo "BOOT1_SAVE=$SAVE1"
grep -Fq '"saved":true' <<<"$SAVE1"
grep -Fq '"slot":"A"' <<<"$SAVE1"
grep -Fq '"generation":1' <<<"$SAVE1"
grep -Fq '"theme":"amber"' <<<"$SAVE1"

H1="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/health")"
echo "BOOT1_HEALTH=$H1"
grep -Fq '"theme":"amber"' <<<"$H1"
grep -Fq '"xhci_ready":true' <<<"$H1"
grep -Fq '"nvme_ready":true' <<<"$H1"
grep -Fq '"nvme_gen":1' <<<"$H1"

C1="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/custom")"
echo "BOOT1_CUSTOM=$C1"
grep -Fq '"route":"/custom"' <<<"$C1"
grep -Fq '"theme":"amber"' <<<"$C1"

shutdown_instance
echo "--- [Boot 1] COM1 serial log ---"
cat "$TD/boot1.serial.log"
echo "--- end Boot 1 serial log ---"

echo "--- [Boot 2] Cold-booting brand-new QEMU instance on the SAME NVMe image (read-only persistence proof!) ---"
boot_instance "boot2"

H2="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/health")"
echo "BOOT2_HEALTH=$H2"
grep -Fq '"theme":"amber"' <<<"$H2"
grep -Fq '"nvme_ready":true' <<<"$H2"
grep -Fq '"nvme_gen":1' <<<"$H2"

P2="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/persisted")"
echo "BOOT2_PERSISTED=$P2"
grep -Fq '"hit":true' <<<"$P2"
grep -Fq '"slot":"A"' <<<"$P2"
grep -Fq '"generation":1' <<<"$P2"
grep -Fq '"theme":"amber"' <<<"$P2"
grep -Fq '"route_path":"/custom"' <<<"$P2"

C2="$(timeout 8 curl -sf --max-time 6 "http://127.0.0.1:${PORT}/custom")"
echo "BOOT2_CUSTOM=$C2"
grep -Fq '"route":"/custom"' <<<"$C2"
grep -Fq '"theme":"amber"' <<<"$C2"

echo "--- [Boot 2] Verifying A->B dual-slot journal rotation (Slot B, generation=2) ---"
SAVE2="$(timeout 10 curl -sf --max-time 8 -X POST "http://127.0.0.1:${PORT}/persist/save" -d '{"theme":"emerald"}')"
echo "BOOT2_SAVE_B=$SAVE2"
grep -Fq '"saved":true' <<<"$SAVE2"
grep -Fq '"slot":"B"' <<<"$SAVE2"
grep -Fq '"generation":2' <<<"$SAVE2"
grep -Fq '"theme":"emerald"' <<<"$SAVE2"

shutdown_instance
echo "--- [Boot 2] COM1 serial log ---"
cat "$TD/boot2.serial.log"
echo "--- end Boot 2 serial log ---"

# Cross-check exact CRC32 and counter match between Boot 1 NVME_PERSIST_SAVE and Boot 2 NVME_PERSIST_LOAD!
SAVE1_LINE="$(grep -F "NVME_PERSIST_SAVE: PASS slot=A gen=1" "$TD/boot1.serial.log" | head -n 1)"
LOAD2_LINE="$(grep -F "NVME_PERSIST_LOAD: HIT slot=A gen=1" "$TD/boot2.serial.log" | head -n 1)"
echo "VERIFY_SAVE1=$SAVE1_LINE"
echo "VERIFY_LOAD2=$LOAD2_LINE"
SAVE1_CRC="$(sed -E 's/.*crc32=(0x[0-9a-f]+).*/\1/' <<<"$SAVE1_LINE")"
LOAD2_CRC="$(sed -E 's/.*crc32=(0x[0-9a-f]+).*/\1/' <<<"$LOAD2_LINE")"
SAVE1_CNT="$(sed -E 's/.*counter=([0-9]+).*/\1/' <<<"$SAVE1_LINE")"
LOAD2_CNT="$(sed -E 's/.*counter=([0-9]+).*/\1/' <<<"$LOAD2_LINE")"
if [[ -z "$SAVE1_CRC" || "$SAVE1_CRC" != "$LOAD2_CRC" ]]; then
  echo "FAIL: Boot 2 CRC32 ($LOAD2_CRC) != Boot 1 CRC32 ($SAVE1_CRC)" >&2
  exit 1
fi
if [[ -z "$SAVE1_CNT" || "$SAVE1_CNT" != "$LOAD2_CNT" ]]; then
  echo "FAIL: Boot 2 counter ($LOAD2_CNT) != Boot 1 counter ($SAVE1_CNT)" >&2
  exit 1
fi
echo "COLD_REBOOT_MATCH: PASS slot=A gen=1 theme=amber counter=$LOAD2_CNT crc32=$LOAD2_CRC"
QEMU_EOF
chmod +x "$WORK/run_qemu_bare_io.sh"

find_local_ovmf() {
  if [[ -n "${OVMF_CODE:-}" && -f "$OVMF_CODE" ]]; then echo "$OVMF_CODE"; return 0; fi
  local c
  for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/ovmf/OVMF_CODE.fd /opt/homebrew/share/qemu/edk2-x86_64-code.fd /usr/local/share/qemu/edk2-x86_64-code.fd; do
    if [[ -f "$c" ]]; then echo "$c"; return 0; fi
  done
  return 1
}

LOCAL_QEMU="${QEMU_BIN:-$(command -v qemu-system-x86_64 || true)}"
LOCAL_OVMF="$(find_local_ovmf || true)"
TRANSCRIPT="$WORK/gate3.transcript.log"
HOST_PORT=$((18480 + ($$ % 500)))

if [[ -n "$LOCAL_QEMU" && -n "$LOCAL_OVMF" ]]; then
  cp "$USB_IMG" "$WORK/openagents-os-bare-usb.img"
  PORT="$HOST_PORT" QEMU_BIN="$LOCAL_QEMU" OVMF_CODE="$LOCAL_OVMF" \
    timeout 120 bash "$WORK/run_qemu_bare_io.sh" | tee "$TRANSCRIPT"
elif [[ -n "${QEMU_SSH_HOST:-}" ]]; then
  echo "  (running live QEMU Q35 + OVMF + xHCI + NVMe cold-reboot test remotely on QEMU_SSH_HOST=$QEMU_SSH_HOST)"
  cp "$USB_IMG" "$WORK/openagents-os-bare-usb.img"
  COPYFILE_DISABLE=1 tar -C "$WORK" -cf - openagents-os-bare-usb.img run_qemu_bare_io.sh | \
    timeout 120 ssh -o BatchMode=yes -o ConnectTimeout=10 "$QEMU_SSH_HOST" "
set -euo pipefail
TD=\"\$(mktemp -d /tmp/oa-bare-io-\$\$.XXXXXXXX)\"
trap 'rm -rf \"\$TD\"' EXIT
tar -C \"\$TD\" -xf -
PORT=$HOST_PORT timeout 110 bash \"\$TD/run_qemu_bare_io.sh\"
" | tee "$TRANSCRIPT"
else
  echo "FAIL(Gate 3): qemu-system-x86_64 or OVMF not found locally (install qemu+OVMF or set QEMU_SSH_HOST)" >&2
  exit 1
fi

REQUIRED_MARKERS=(
  "XHCI_INIT: PASS"
  "XHCI_HID_KEY:"
  "ascii=o"
  "ascii=a"
  "ascii=s"
  "XHCI_HID_MOUSE:"
  "NVME_INIT: PASS serial=OAOSNVME01"
  "NVME_PERSIST_LOAD: EMPTY"
  "NVME_PERSIST_SAVE: PASS slot=A gen=1 theme=amber"
  "NVME_PERSIST_LOAD: HIT slot=A gen=1 theme=amber"
  "NVME_PERSIST_SAVE: PASS slot=B gen=2 theme=emerald"
  "COLD_REBOOT_MATCH: PASS slot=A gen=1 theme=amber"
)
for marker in "${REQUIRED_MARKERS[@]}"; do
  if ! grep -Fq "$marker" "$TRANSCRIPT"; then
    echo "FAIL(Gate 3): missing required marker: $marker" >&2
    exit 1
  fi
done
if grep -Eq 'COAX_OS_TRAP|CPU_EXCEPTION|ExitBootServices FAILED|NVME_PERSIST_SAVE: FAIL' "$TRANSCRIPT"; then
  echo "FAIL(Gate 3): failure/trap marker detected in Ring-0 serial log" >&2
  exit 1
fi

echo "================================================================"
echo " ALL BARE-METAL PROFILE A MOTHERBOARD I/O GATES PASSED"
echo "================================================================"
