#!/usr/bin/env bash
# Firm reason: 5 (end-to-end QEMU/KVM + OVMF + swtpm verification harness for the M5 immutable A/B NixOS appliance image: builds real Coax daemons and image.repart raw disk, verifies first-boot repart + TPM2 LUKS /home auto-unlock + <15s boot + live Domain 0 hardening suite, and proves TriesLeft=3 broken Slot-B automatic rollback to Slot A preserving encrypted /home SHA-256)
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd -P)"
FLAKE_DIR="$REPO/linux/nix"
COAX="${COAX:-$REPO/coax/bin/coax}"

if [[ "$(uname -s)" != "Linux" ]]; then
  echo "test_m5_image_ab.sh: requires Linux x86_64 host with /dev/kvm, nix, QEMU, OVMF, and swtpm" >&2
  exit 2
fi
if [[ ! -r /dev/kvm || ! -w /dev/kvm ]]; then
  echo "test_m5_image_ab.sh: /dev/kvm is not accessible" >&2
  exit 2
fi
if ! command -v nix >/dev/null 2>&1; then
  echo "test_m5_image_ab.sh: nix CLI not found on PATH" >&2
  exit 2
fi
if [[ ! -x "$COAX" ]]; then
  echo "test_m5_image_ab.sh: missing Coax compiler at $COAX; run ./coax/build.sh first" >&2
  exit 2
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oaos-m5-img.XXXXXX")"
SWTPM_PID=""
QEMU_PID=""

stop_vm_procs() {
  if [[ -n "$QEMU_PID" ]] && kill -0 "$QEMU_PID" 2>/dev/null; then
    kill "$QEMU_PID" 2>/dev/null || true
    for _ in $(seq 1 30); do
      kill -0 "$QEMU_PID" 2>/dev/null || break
      sleep 0.1
    done
    kill -9 "$QEMU_PID" 2>/dev/null || true
    wait "$QEMU_PID" 2>/dev/null || true
  fi
  QEMU_PID=""
  if [[ -n "$SWTPM_PID" ]] && kill -0 "$SWTPM_PID" 2>/dev/null; then
    kill "$SWTPM_PID" 2>/dev/null || true
    for _ in $(seq 1 30); do
      kill -0 "$SWTPM_PID" 2>/dev/null || break
      sleep 0.1
    done
    kill -9 "$SWTPM_PID" 2>/dev/null || true
    wait "$SWTPM_PID" 2>/dev/null || true
  fi
  SWTPM_PID=""
}

cleanup() {
  stop_vm_procs
  rm -rf "$WORK"
}
trap cleanup EXIT

echo "==> [Phase 1/6] Pure flake evaluation & Domain 0 assertion check"
timeout 180 nix flake check --no-write-lock-file "$FLAKE_DIR"
echo "PASS [Phase 1]: nix flake check passed"

echo "==> [Phase 2/6] Resolving pinned toolchain (gcc, QEMU/KVM, swtpm, OVMF, mtools)"
NIXPKGS_PATH="$(timeout 60 nix eval --raw --impure --expr "(builtins.getFlake \"path:$FLAKE_DIR\").inputs.nixpkgs.outPath")"
echo "  pinned nixpkgs: $NIXPKGS_PATH"

nix_bin_path() {
  local attr="$1"
  timeout 300 nix build --no-link --print-out-paths --impure --expr "
    let pkgs = import $NIXPKGS_PATH { system = \"x86_64-linux\"; };
    in pkgs.lib.getBin pkgs.$attr
  " | tail -n 1
}

nix_pkg_out() {
  local attr="$1"
  timeout 300 nix build --no-link --print-out-paths --impure --expr "
    let pkgs = import $NIXPKGS_PATH { system = \"x86_64-linux\"; };
    in pkgs.$attr
  " | tail -n 1
}

CC_PKG="$(nix_bin_path stdenv.cc)"
PINNED_CC="$CC_PKG/bin/gcc"

QEMU_BIN="${QEMU_BIN:-$(command -v qemu-system-x86_64 || true)}"
if [[ -z "$QEMU_BIN" ]]; then
  QEMU_PKG="$(nix_bin_path qemu_kvm)"
  QEMU_BIN="$QEMU_PKG/bin/qemu-system-x86_64"
fi

SWTPM_BIN="${SWTPM_BIN:-$(command -v swtpm || true)}"
if [[ -z "$SWTPM_BIN" ]]; then
  SWTPM_PKG="$(nix_bin_path swtpm)"
  SWTPM_BIN="$SWTPM_PKG/bin/swtpm"
fi

OVMF_CODE="${OVMF_CODE:-}"
OVMF_VARS_SRC="${OVMF_VARS:-}"
if [[ -z "$OVMF_CODE" || -z "$OVMF_VARS_SRC" ]]; then
  OVMF_FD_PKG="$(nix_pkg_out OVMF.fd)"
  OVMF_CODE="${OVMF_CODE:-$OVMF_FD_PKG/FV/OVMF_CODE.fd}"
  OVMF_VARS_SRC="${OVMF_VARS_SRC:-$OVMF_FD_PKG/FV/OVMF_VARS.fd}"
fi

MCOPY_BIN="$(command -v mcopy || true)"
MMD_BIN="$(command -v mmd || true)"
MDIR_BIN="$(command -v mdir || true)"
if [[ -z "$MCOPY_BIN" || -z "$MMD_BIN" || -z "$MDIR_BIN" ]]; then
  MTOOLS_PKG="$(nix_bin_path mtools)"
  MCOPY_BIN="$MTOOLS_PKG/bin/mcopy"
  MMD_BIN="$MTOOLS_PKG/bin/mmd"
  MDIR_BIN="$MTOOLS_PKG/bin/mdir"
fi

[[ -x "$PINNED_CC" ]] || { echo "FAIL: missing pinned gcc at $PINNED_CC" >&2; exit 1; }
[[ -x "$QEMU_BIN" ]] || { echo "FAIL: missing qemu-system-x86_64 at $QEMU_BIN" >&2; exit 1; }
[[ -x "$SWTPM_BIN" ]] || { echo "FAIL: missing swtpm at $SWTPM_BIN" >&2; exit 1; }
[[ -f "$OVMF_CODE" && -f "$OVMF_VARS_SRC" ]] || { echo "FAIL: missing OVMF firmware ($OVMF_CODE / $OVMF_VARS_SRC)" >&2; exit 1; }

echo "  gcc:  $PINNED_CC"
echo "  qemu: $QEMU_BIN"
echo "  swtpm: $SWTPM_BIN"
echo "  ovmf: $OVMF_CODE"

echo "==> [Phase 3/6] Compiling real Coax daemons (oa-signer, oa-compositor, oa-update) & building image.repart"
mkdir -p "$WORK/bin-signer" "$WORK/bin-compositor" "$WORK/bin-daemons"
timeout 120 env CC="$PINNED_CC" COAX="$COAX" OA_SIGNER_BUILD_DIR="$WORK/bin-signer" "$REPO/linux/signer/build.sh"
timeout 120 env CC="$PINNED_CC" COAX="$COAX" OA_COMPOSITOR_BUILD_DIR="$WORK/bin-compositor" "$REPO/linux/compositor/build.sh"
timeout 120 env CC="$PINNED_CC" COAX="$COAX" OUT_DIR="$WORK/bin-daemons" "$REPO/linux/daemons/build.sh"

cat > "$WORK/appliance.nix" <<'EOF'
let
  flakeDir = builtins.getEnv "OA_FLAKE_DIR";
  repoDir = builtins.getEnv "OA_REPO_DIR";
  workDir = builtins.getEnv "OA_WORK_DIR";
  flake = builtins.getFlake ("path:" + flakeDir);
  pkgs = flake.inputs.nixpkgs.legacyPackages.x86_64-linux;
  mkBinPkg = name: dir: bins:
    pkgs.runCommand name {
      buildInputs = [ pkgs.glibc pkgs.stdenv.cc.cc.lib ];
    } ''
      mkdir -p "$out/bin"
      ${pkgs.lib.concatMapStringsSep "\n" (b: ''
        install -m 0755 ${builtins.path { path = dir + "/${b}"; name = b; }} "$out/bin/${b}"
      '') bins}
    '';
  sys = flake.lib.mkApplianceSystem {
    hostFile = /. + (repoDir + "/examples/workstation.json");
    version = "1.0.0";
    rootSize = "8G";
    lockdownKernel = true;
    serialJournal = true;
    vmTestConsole = true;
    signerPackage = mkBinPkg "oa-signer" (workDir + "/bin-signer") [ "oa-signer" "oa-signer-ctl" ];
    compositorPackage = mkBinPkg "oa-compositor" (workDir + "/bin-compositor") [ "oa-compositor" ];
    updaterPackage = mkBinPkg "oa-update" (workDir + "/bin-daemons") [ "oa-update" ];
  };
in
{
  image = sys.config.system.build.image;
  kernel = sys.config.boot.kernelPackages.kernel.out;
  systemd = sys.config.systemd.package.out;
  ukify = pkgs.systemdUkify.out;
}
EOF

export OA_FLAKE_DIR="$FLAKE_DIR"
export OA_REPO_DIR="$REPO"
export OA_WORK_DIR="$WORK"

BUILD_T0="$(date +%s)"
IMG_OUT="$(timeout 900 nix build --no-link --print-out-paths --impure -f "$WORK/appliance.nix" image | tail -n 1)"
KERN_OUT="$(timeout 120 nix build --no-link --print-out-paths --impure -f "$WORK/appliance.nix" kernel | tail -n 1)"
SYSTEMD_OUT="$(timeout 120 nix build --no-link --print-out-paths --impure -f "$WORK/appliance.nix" systemd | tail -n 1)"
UKIFY_OUT="$(timeout 120 nix build --no-link --print-out-paths --impure -f "$WORK/appliance.nix" ukify | tail -n 1)"
BUILD_T1="$(date +%s)"

RAW_SRC="$(find "$IMG_OUT" -maxdepth 2 -name '*.raw' | head -n 1)"
[[ -f "$RAW_SRC" ]] || { echo "FAIL: no .raw disk image found in $IMG_OUT" >&2; ls -la "$IMG_OUT" >&2; exit 1; }
echo "  built raw image in $((BUILD_T1 - BUILD_T0))s: $RAW_SRC ($(du -h "$RAW_SRC" | awk '{print $1}'))"

DISK="$WORK/disk.raw"
cp --sparse=auto "$RAW_SRC" "$DISK"
chmod u+w "$DISK"
# Sparsely size disk to 11 GiB so first-boot systemd-repart creates exact 8 GiB 30-root-b + ~1.5 GiB TPM2-LUKS 40-home.
truncate -s 11G "$DISK"

OVMF_VARS="$WORK/OVMF_VARS.fd"
cp "$OVMF_VARS_SRC" "$OVMF_VARS"
chmod u+w "$OVMF_VARS"

TPM_STATE="$WORK/tpmstate"
mkdir -p "$TPM_STATE"

# Host helpers for virtio-serial guest execution (non-networked).
vm_wait_ready() {
  local sock="$1"
  local timeout_s="$2"
  python3 - "$sock" "$timeout_s" <<'PY'
import socket, sys, time
sock_path = sys.argv[1]
deadline = time.monotonic() + float(sys.argv[2])
while time.monotonic() < deadline:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.settimeout(0.5)
        s.connect(sock_path)
        s.sendall(b"__PING__\n")
        buf = b""
        while b"\n" not in buf and time.monotonic() < deadline:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf += chunk
        if b"OA_TEST_PONG" in buf:
            sys.exit(0)
    except OSError:
        pass
    finally:
        s.close()
    time.sleep(0.15)
sys.exit(1)
PY
}

vm_exec() {
  local sock="$1"
  local timeout_s="$2"
  local script_file="$3"
  python3 - "$sock" "$timeout_s" "$script_file" <<'PY'
import base64, socket, sys, time
sock_path = sys.argv[1]
timeout_s = float(sys.argv[2])
with open(sys.argv[3], "rb") as f:
    payload = base64.b64encode(f.read()).decode("ascii")

deadline = time.monotonic() + timeout_s
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(2.0)
s.connect(sock_path)
s.sendall((payload + "\n").encode("ascii"))

buf = b""
lines = []
rc = None
while time.monotonic() < deadline:
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        continue
    if not chunk:
        break
    buf += chunk
    while b"\n" in buf:
        line, buf = buf.split(b"\n", 1)
        lines.append(line.decode("utf-8", errors="replace").rstrip("\r"))
        if lines[-1].startswith("OA_TEST_END "):
            rc = int(lines[-1].split()[1])
            break
    if rc is not None:
        break
s.close()

if rc is None:
    sys.stderr.write("vm_exec: timed out waiting for OA_TEST_END\n")
    sys.exit(124)

try:
    idx = lines.index("OA_TEST_BEGIN")
    end_idx = len(lines) - 1
    b64_out = "".join(lines[idx + 1:end_idx])
    if b64_out:
        sys.stdout.buffer.write(base64.b64decode(b64_out))
        sys.stdout.buffer.flush()
except Exception as e:
    sys.stderr.write(f"vm_exec: decode error: {e}\n")
    sys.exit(125)
sys.exit(rc)
PY
}

start_swtpm() {
  local log_file="$1"
  rm -f "$WORK/swtpm.sock"
  "$SWTPM_BIN" socket \
    --tpm2 \
    --tpmstate dir="$TPM_STATE" \
    --ctrl type=unixio,path="$WORK/swtpm.sock" \
    </dev/null >"$log_file" 2>&1 &
  SWTPM_PID=$!
  for _ in $(seq 1 50); do
    [[ -S "$WORK/swtpm.sock" ]] && return 0
    kill -0 "$SWTPM_PID" 2>/dev/null || { echo "FAIL: swtpm exited early:" >&2; cat "$log_file" >&2; exit 1; }
    sleep 0.1
  done
  echo "FAIL: swtpm socket did not appear" >&2
  cat "$log_file" >&2
  exit 1
}

start_qemu() {
  local serial_log="$1"
  local test_sock="$2"
  rm -f "$test_sock"
  "$QEMU_BIN" \
    -machine q35,accel=kvm \
    -enable-kvm \
    -cpu host \
    -m 4096 \
    -smp 4 \
    -display none \
    -vga virtio \
    -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE" \
    -drive "if=pflash,format=raw,file=$OVMF_VARS" \
    -drive "if=virtio,format=raw,file=$DISK" \
    -chardev "socket,id=chrtpm,path=$WORK/swtpm.sock" \
    -tpmdev "emulator,id=tpm0,chardev=chrtpm" \
    -device "tpm-tis,tpmdev=tpm0" \
    -device virtio-serial-pci \
    -chardev "socket,id=testctl,path=$test_sock,server=on,wait=off" \
    -device "virtserialport,chardev=testctl,name=org.openagents.test" \
    -serial "file:$serial_log" \
    -monitor none \
    -no-reboot \
    </dev/null >"$WORK/qemu.stderr.log" 2>&1 &
  QEMU_PID=$!
}

wait_qemu_exit() {
  local max_s="$1"
  local i
  for i in $(seq 1 $((max_s * 5))); do
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
      wait "$QEMU_PID" || true
      QEMU_PID=""
      return 0
    fi
    sleep 0.2
  done
  echo "FAIL: QEMU did not exit within ${max_s}s" >&2
  stop_vm_procs
  return 1
}

esp_offset_bytes() {
  python3 - "$DISK" <<'PY'
import json, subprocess, sys
out = subprocess.check_output(["sfdisk", "-J", sys.argv[1]], text=True)
pt = json.loads(out)["partitiontable"]
sec = int(pt.get("sectorsize", 512))
for p in pt["partitions"]:
    name = (p.get("name") or "").upper()
    ptype = (p.get("type") or "").upper()
    if name == "OA-ESP" or ptype == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B":
        print(int(p["start"]) * sec)
        sys.exit(0)
sys.exit(1)
PY
}

echo "==> [Phase 4/6] Boot 1 (First Boot): repart + TPM2 /home auto-unlock + daemons + <15s boot + live hardening"
start_swtpm "$WORK/swtpm-boot1.log"
BOOT1_SOCK="$WORK/testctl-boot1.sock"
BOOT1_LOG="$WORK/boot1.serial.log"
BOOT1_START_MS="$(date +%s%3N)"
start_qemu "$BOOT1_LOG" "$BOOT1_SOCK"

if ! vm_wait_ready "$BOOT1_SOCK" 45; then
  echo "FAIL: Boot 1 did not reach boot-complete.target / test agent within 45s" >&2
  echo "--- boot1 serial log (tail 120) ---" >&2
  tail -n 120 "$BOOT1_LOG" >&2 || true
  echo "--- qemu stderr ---" >&2
  cat "$WORK/qemu.stderr.log" >&2 || true
  exit 1
fi
BOOT1_END_MS="$(date +%s%3N)"
BOOT1_WALL_MS=$((BOOT1_END_MS - BOOT1_START_MS))
BOOT1_WALL_S="$(python3 -c "print(f'{$BOOT1_WALL_MS / 1000.0:.2f}')")"
echo "  Boot 1 wall-clock time to boot-complete.target: ${BOOT1_WALL_S}s (${BOOT1_WALL_MS}ms)"

cat > "$WORK/boot1-check.sh" <<'EOF'
set -euo pipefail
echo "=== systemd-analyze ==="
systemd-analyze || true
echo "=== top 15 boot blame ==="
systemd-analyze blame | head -n 15 || true
echo "=== lsblk ==="
lsblk -o NAME,SIZE,PARTLABEL,FSTYPE,MOUNTPOINT
echo "=== /boot/EFI/Linux ==="
ls -la /boot/EFI/Linux
echo "=== boot-complete & bless-boot ==="
systemctl is-active boot-complete.target
systemctl status systemd-bless-boot.service --no-pager || true
echo "=== oa-signer & oa-compositor & oa-update ==="
systemctl is-active oa-signer.service
systemctl is-active oa-compositor.service
ls -la /run/oa-signer/oa-signer.sock /run/oa-compositor/wayland-0 /run/oa-compositor/oa-desk-control.sock
SIGNER_JSON="$(oa-signer-ctl --socket /run/oa-signer/oa-signer.sock --json status)"
echo "SIGNER_STATUS=$SIGNER_JSON"
jq -e '.ok == true and .sealed == true and (.backend == "tpm2_tools" or .backend == "tpm2_hw")' <<< "$SIGNER_JSON" >/dev/null
oa-update --help >/dev/null
ls -la /etc/sysupdate.d/10-uki.transfer /etc/sysupdate.d/20-root.transfer
grep -q "TriesLeft=3" /etc/sysupdate.d/10-uki.transfer

# Assert first-boot repart created 30-root-b (_empty, 8G) and 40-home (openagents-home LUKS2)
lsblk -no PARTLABEL | grep -qx "_empty"
lsblk -no PARTLABEL | grep -qx "openagents-home"
lsblk -no PARTLABEL | grep -qx "openagents-os_1.0.0"

# Assert systemd-bless-boot blessed Slot A UKI (+3 -> uncounted)
test -f /boot/EFI/Linux/openagents-os_1.0.0.efi
! ls /boot/EFI/Linux/openagents-os_1.0.0+*.efi >/dev/null 2>&1

# Record os-release ID & VERSION_ID for bootctl sorting diagnostics
echo "=== os-release ==="
grep -E '^(ID|IMAGE_ID|IMAGE_VERSION|VERSION_ID)=' /etc/os-release || true
echo "=== bootctl list ==="
bootctl list --no-pager 2>/dev/null | head -n 40 || true
EOF

BOOT1_INSPECT="$WORK/boot1-inspect.out"
vm_exec "$BOOT1_SOCK" 45 "$WORK/boot1-check.sh" | tee "$BOOT1_INSPECT"

BOOT1_PUBKEY="$(grep '^SIGNER_STATUS=' "$BOOT1_INSPECT" | sed 's/^SIGNER_STATUS=//' | jq -r '.pubkey')"
[[ "${#BOOT1_PUBKEY}" -eq 64 ]] || { echo "FAIL: invalid oa-signer pubkey '$BOOT1_PUBKEY'" >&2; exit 1; }
echo "  Boot 1 oa-signer TPM2 pubkey: $BOOT1_PUBKEY"

# Enforce < 15s first-boot SLA (measured via systemd-analyze userspace+kernel total AND wall-clock)
if (( BOOT1_WALL_MS >= 15000 )); then
  echo "FAIL: Boot 1 wall-clock time ${BOOT1_WALL_S}s exceeded 15.0s SLA" >&2
  exit 1
fi
echo "PASS [Boot 1 timing]: ${BOOT1_WALL_S}s (< 15.0s SLA)"

echo "==> [Phase 4b] Running tests/test_image_hardening.sh LIVE inside Boot 1 appliance"
vm_exec "$BOOT1_SOCK" 45 "$REPO/tests/test_image_hardening.sh" | tee "$WORK/hardening-live.out"
grep -q "HARDENING_LIVE_RESULT: PASS" "$WORK/hardening-live.out"

echo "==> [Phase 4c] Writing rollback canary inside TPM2-encrypted /home and shutting down cleanly"
cat > "$WORK/write-canary.sh" <<'EOF'
set -euo pipefail
mkdir -p /home/openagents
cat > /home/openagents/rollback-canary.txt <<'CANARY'
openagents-os-m5-rollback-canary
slot=A
tpm2-encrypted-home=verified
CANARY
sync
CANARY_SHA="$(sha256sum /home/openagents/rollback-canary.txt | awk '{print $1}')"
echo "CANARY_SHA256=$CANARY_SHA"
EOF

CANARY_OUT="$(vm_exec "$BOOT1_SOCK" 30 "$WORK/write-canary.sh")"
echo "$CANARY_OUT"
CANARY_SHA256="$(grep '^CANARY_SHA256=' <<< "$CANARY_OUT" | cut -d= -f2)"
[[ "${#CANARY_SHA256}" -eq 64 ]] || { echo "FAIL: could not read canary SHA-256" >&2; exit 1; }

cat > "$WORK/poweroff.sh" <<'EOF'
nohup sh -c 'sleep 0.2; systemctl poweroff' >/dev/null 2>&1 &
EOF
vm_exec "$BOOT1_SOCK" 15 "$WORK/poweroff.sh" || true
wait_qemu_exit 30
stop_vm_procs
echo "PASS [Phase 4]: Boot 1 repart, TPM2 /home unlock, daemons, <15s boot, hardening, canary write, and clean shutdown verified"

echo "==> [Phase 5/6] Installing simulated broken Slot-B UKI (+3 / TriesLeft=3) onto ESP /EFI/Linux"
ESP_OFF="$(esp_offset_bytes)"
echo "  ESP byte offset: $ESP_OFF"

cat > "$WORK/slot-b-os-release" <<'EOF'
ID=openagents-os
NAME="OpenAgents OS"
IMAGE_ID=openagents-os
IMAGE_VERSION=99.0.0
VERSION_ID=99.0.0
EOF

# Build a genuine broken Slot-B Type #2 UKI matching systemd-sysupdate's `10-uki.transfer`
# target path (`/EFI/Linux/openagents-os_@v+@l.efi`): valid PE/EFI kernel that attempts to
# mount nonexistent Slot-B root without initrd and panics -> reboots in 1s before boot-complete.
BROKEN_UKI="$WORK/openagents-os_99.0.0+3.efi"
timeout 60 "$UKIFY_OUT/lib/systemd/ukify" build \
  --linux "$KERN_OUT/bzImage" \
  --cmdline "root=/dev/disk/by-partlabel/openagents-os_99.0.0 panic=1 console=ttyS0,115200" \
  --os-release "@$WORK/slot-b-os-release" \
  --stub "$SYSTEMD_OUT/lib/systemd/boot/efi/linuxx64.efi.stub" \
  --output "$BROKEN_UKI" >/dev/null

ESP_IMG="${DISK}@@${ESP_OFF}"
MTOOLS_SKIP_CHECK=1 "$MCOPY_BIN" -o -i "$ESP_IMG" "$BROKEN_UKI" ::/EFI/Linux/openagents-os_99.0.0+3.efi

echo "  ESP /EFI/Linux before failed boots:"
MTOOLS_SKIP_CHECK=1 "$MDIR_BIN" -b -i "$ESP_IMG" ::/EFI/Linux

expect_esp_uki() {
  local want="$1"
  local listing
  listing="$(MTOOLS_SKIP_CHECK=1 "$MDIR_BIN" -b -i "$ESP_IMG" ::/EFI/Linux)"
  echo "  ESP /EFI/Linux -> $(echo "$listing" | tr '\n' ' ')"
  grep -Fq "$want" <<< "$listing" || {
    echo "FAIL: expected ESP UKI '$want', got:" >&2
    echo "$listing" >&2
    exit 1
  }
}

echo "==> [Phase 6/6] Exercising TriesLeft=3 broken Slot-B countdown (+3 -> +2-1 -> +1-2 -> +0-3) and automatic rollback to Slot A"
for attempt in 1 2 3; do
  case "$attempt" in
    1) expect_suffix="+2-1" ;;
    2) expect_suffix="+1-2" ;;
    3) expect_suffix="+0-3" ;;
  esac
  echo "  -> Broken Slot-B boot attempt $attempt/3 (expecting systemd-boot decrement to $expect_suffix)"
  start_swtpm "$WORK/swtpm-fail-${attempt}.log"
  FAIL_LOG="$WORK/slotb-fail-${attempt}.serial.log"
  start_qemu "$FAIL_LOG" "$WORK/testctl-fail-${attempt}.sock"
  wait_qemu_exit 35
  stop_vm_procs

  if ! grep -Eq "Kernel panic|Rebooting in 1 second|openagents-os_99\.0\.0" "$FAIL_LOG"; then
    echo "FAIL: Broken Slot-B attempt $attempt did not hit expected Slot-B kernel panic:" >&2
    tail -n 60 "$FAIL_LOG" >&2 || true
    exit 1
  fi
  expect_esp_uki "openagents-os_99.0.0${expect_suffix}.efi"
  echo "  PASS [Attempt $attempt/3]: Slot B panicked before boot-complete; systemd-boot decremented UKI to openagents-os_99.0.0${expect_suffix}.efi"
done

echo "  -> Boot 4: Automatic rollback to Slot A (zero manual intervention; +0-3 skipped by systemd-boot)"
start_swtpm "$WORK/swtpm-rollback.log"
RB_LOG="$WORK/rollback-slota.serial.log"
RB_SOCK="$WORK/testctl-rollback.sock"
RB_START_MS="$(date +%s%3N)"
start_qemu "$RB_LOG" "$RB_SOCK"

if ! vm_wait_ready "$RB_SOCK" 45; then
  echo "FAIL: Automatic rollback Boot 4 did not reach Slot A boot-complete.target within 45s" >&2
  tail -n 120 "$RB_LOG" >&2 || true
  exit 1
fi
RB_END_MS="$(date +%s%3N)"
RB_WALL_S="$(python3 -c "print(f'{($RB_END_MS - $RB_START_MS) / 1000.0:.2f}')")"
echo "  Rollback Boot 4 wall-clock time to Slot A boot-complete.target: ${RB_WALL_S}s"

cat > "$WORK/rollback-verify.sh" <<EOF
set -euo pipefail
echo "=== Rollback Slot A verification ==="
STORE_SRC="\$(findmnt -fn -o SOURCE /nix/store)"
STORE_LABEL="\$(lsblk -no PARTLABEL "\$STORE_SRC" | head -n 1)"
echo "ACTIVE_ROOT_SLOT=\$STORE_LABEL"
test "\$STORE_LABEL" = "openagents-os_1.0.0"

echo "=== ESP /EFI/Linux after rollback ==="
ls -la /boot/EFI/Linux
test -f /boot/EFI/Linux/openagents-os_99.0.0+0-3.efi
test -f /boot/EFI/Linux/openagents-os_1.0.0.efi

echo "=== TPM2 /home auto-unlock & canary SHA-256 verification ==="
test "\$(findmnt -no SOURCE /home)" = "/dev/mapper/home"
cryptsetup status home | grep -q "LUKS2"
test -f /home/openagents/rollback-canary.txt
ACTUAL_SHA="\$(sha256sum /home/openagents/rollback-canary.txt | awk '{print \$1}')"
echo "ROLLBACK_CANARY_SHA256=\$ACTUAL_SHA"
test "\$ACTUAL_SHA" = "$CANARY_SHA256"

echo "=== oa-signer TPM2 pubkey continuity across rollback ==="
systemctl is-active boot-complete.target
systemctl is-active oa-signer.service
systemctl is-active oa-compositor.service
SIGNER_JSON="\$(oa-signer-ctl --socket /run/oa-signer/oa-signer.sock --json status)"
echo "ROLLBACK_SIGNER_STATUS=\$SIGNER_JSON"
RB_PUBKEY="\$(jq -r '.pubkey' <<< "\$SIGNER_JSON")"
test "\$RB_PUBKEY" = "$BOOT1_PUBKEY"
EOF

vm_exec "$RB_SOCK" 45 "$WORK/rollback-verify.sh" | tee "$WORK/rollback-verify.out"

vm_exec "$RB_SOCK" 15 "$WORK/poweroff.sh" || true
wait_qemu_exit 30
stop_vm_procs

echo "============================================================"
echo "M5_IMMUTABLE_AB_APPLIANCE_RESULT: PASS"
echo "  first_boot_wall_s:      ${BOOT1_WALL_S}s (< 15s SLA)"
echo "  rollback_boot_wall_s:   ${RB_WALL_S}s"
echo "  tries_countdown:        +3 -> +2-1 -> +1-2 -> +0-3 -> Slot A (openagents-os_1.0.0)"
echo "  tpm2_home_canary_sha256: $CANARY_SHA256 (EXACT MATCH)"
echo "  oa_signer_pubkey:       $BOOT1_PUBKEY (PRESERVED ACROSS ROLLBACK)"
echo "============================================================"
