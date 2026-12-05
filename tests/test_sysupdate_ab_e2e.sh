#!/usr/bin/env bash
# Firm reason: 5 (end-to-end QEMU/KVM + OVMF + swtpm verification harness for signed systemd-sysupdate A/B OS releases: proves policy mutation gate, Boot 1 Slot A 1.0.0 + TPM2 /home, hard refusal of unsigned/tampered/downgraded releases, live signed Slot A 1.0.0 -> Slot B 1.0.1 HTTP upgrade, Boot 2 Slot B 1.0.1 blessing with preserved TPM2 /home SHA-256 & oa-signer pubkey, and broken Slot C 1.0.2 TriesLeft 3->2->1->0 automatic rollback to blessed Slot B 1.0.1)
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd -P)"
FLAKE_DIR="$REPO/linux/nix"
COAX="${COAX:-$REPO/coax/bin/coax}"
PUBLISHER="$REPO/linux/nix/publish_ab_release.sh"

if [[ "$(uname -s)" != "Linux" ]]; then
  echo "test_sysupdate_ab_e2e.sh: requires Linux x86_64 host with /dev/kvm, nix, QEMU, OVMF, and swtpm" >&2
  exit 2
fi
if [[ ! -r /dev/kvm || ! -w /dev/kvm ]]; then
  echo "test_sysupdate_ab_e2e.sh: /dev/kvm is not accessible" >&2
  exit 2
fi
if ! command -v nix >/dev/null 2>&1; then
  echo "test_sysupdate_ab_e2e.sh: nix CLI not found on PATH" >&2
  exit 2
fi
if [[ ! -x "$COAX" ]]; then
  echo "test_sysupdate_ab_e2e.sh: missing Coax compiler at $COAX; run ./coax/build.sh first" >&2
  exit 2
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oa-p2-17-sysupdate.XXXXXX")"
SWTPM_PID=""
QEMU_PID=""
HTTP_PID=""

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

stop_http() {
  if [[ -n "$HTTP_PID" ]] && kill -0 "$HTTP_PID" 2>/dev/null; then
    kill "$HTTP_PID" 2>/dev/null || true
    wait "$HTTP_PID" 2>/dev/null || true
  fi
  HTTP_PID=""
}

cleanup() {
  stop_vm_procs
  stop_http
  rm -rf "$WORK"
}
trap cleanup EXIT

echo "==> [Phase 1/8] #authority release-policy.coax mutation gate, oa-update checks & flake check"
(
  cd "$REPO"
  timeout 120 "$COAX" check core/policy/release-policy.coax
  timeout 120 "$COAX" test core/policy/release-policy.coax
  timeout 120 "$COAX" mutate core/policy/release-policy.coax
  timeout 120 "$COAX" check linux/daemons/oa-update.coax
  timeout 120 "$COAX" test linux/daemons/oa-update.coax | tail -n 5
)
timeout 180 nix flake check --no-write-lock-file "$FLAKE_DIR"
echo "PASS [Phase 1]: release-policy.coax (0 surviving mutants), oa-update checks, and flake check passed"

echo "==> [Phase 2/8] Resolving pinned toolchain (gcc, QEMU/KVM, swtpm, OVMF, mtools, gpg, openssl, xz, util-linux)"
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
MDIR_BIN="$(command -v mdir || true)"
if [[ -z "$MCOPY_BIN" || -z "$MDIR_BIN" ]]; then
  MTOOLS_PKG="$(nix_bin_path mtools)"
  MCOPY_BIN="$MTOOLS_PKG/bin/mcopy"
  MDIR_BIN="$MTOOLS_PKG/bin/mdir"
fi

GPG_BIN="$(command -v gpg || true)"
if [[ -z "$GPG_BIN" ]]; then
  GPG_PKG="$(nix_bin_path gnupg)"
  GPG_BIN="$GPG_PKG/bin/gpg"
fi

OPENSSL_BIN="$(command -v openssl || true)"
if [[ -z "$OPENSSL_BIN" ]]; then
  OPENSSL_PKG="$(nix_bin_path openssl)"
  OPENSSL_BIN="$OPENSSL_PKG/bin/openssl"
fi

XZ_BIN="$(command -v xz || true)"
if [[ -z "$XZ_BIN" ]]; then
  XZ_PKG="$(nix_bin_path xz)"
  XZ_BIN="$XZ_PKG/bin/xz"
fi

SFDISK_BIN="$(command -v sfdisk || true)"
if [[ -z "$SFDISK_BIN" ]]; then
  UL_PKG="$(nix_bin_path util-linux)"
  SFDISK_BIN="$UL_PKG/bin/sfdisk"
fi

for b in "$PINNED_CC" "$QEMU_BIN" "$SWTPM_BIN" "$MCOPY_BIN" "$MDIR_BIN" "$GPG_BIN" "$OPENSSL_BIN" "$XZ_BIN" "$SFDISK_BIN"; do
  [[ -x "$b" ]] || { echo "FAIL: missing executable $b" >&2; exit 1; }
done
[[ -f "$OVMF_CODE" && -f "$OVMF_VARS_SRC" ]] || { echo "FAIL: missing OVMF firmware" >&2; exit 1; }

echo "==> [Phase 3/8] Compiling Coax daemons, generating release keys, building 1.0.0 & 1.0.1 images, and publishing channels"
mkdir -p "$WORK/bin-signer" "$WORK/bin-compositor" "$WORK/bin-daemons" "$WORK/keys" "$WORK/http"
timeout 120 env CC="$PINNED_CC" COAX="$COAX" OA_SIGNER_BUILD_DIR="$WORK/bin-signer" "$REPO/linux/signer/build.sh"
timeout 120 env CC="$PINNED_CC" COAX="$COAX" OA_COMPOSITOR_BUILD_DIR="$WORK/bin-compositor" "$REPO/linux/compositor/build.sh"
timeout 120 env CC="$PINNED_CC" COAX="$COAX" OUT_DIR="$WORK/bin-daemons" "$REPO/linux/daemons/build.sh"

# Initialize real GPG Ed25519 + OpenSSL Ed25519 signing keys
"$PUBLISHER" init-keys --key-dir "$WORK/keys" --gpg-bin "$GPG_BIN" --openssl-bin "$OPENSSL_BIN"

# Pick an available ephemeral localhost TCP port for QEMU SLIRP (10.0.2.2:<PORT>)
HTTP_PORT="$(python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
)"
UPDATE_URL="http://10.0.2.2:${HTTP_PORT}/signed/"
echo "  local channel HTTP port: 127.0.0.1:${HTTP_PORT} (guest URL: ${UPDATE_URL})"

cat > "$WORK/appliances.nix" <<'EOF'
let
  flakeDir = builtins.getEnv "OA_FLAKE_DIR";
  repoDir = builtins.getEnv "OA_REPO_DIR";
  workDir = builtins.getEnv "OA_WORK_DIR";
  updateUrl = builtins.getEnv "OA_UPDATE_URL";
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
  signerPkg = mkBinPkg "oa-signer" (workDir + "/bin-signer") [ "oa-signer" "oa-signer-ctl" ];
  compositorPkg = mkBinPkg "oa-compositor" (workDir + "/bin-compositor") [ "oa-compositor" ];
  updaterPkg = mkBinPkg "oa-update" (workDir + "/bin-daemons") [ "oa-update" ];
  pubringPath = builtins.path { path = workDir + "/keys/import-pubring.gpg"; name = "import-pubring.gpg"; };
  edPubPath = builtins.path { path = workDir + "/keys/release-ed25519.pub.hex"; name = "release-ed25519.pub.hex"; };

  mkVer = ver: flake.lib.mkApplianceSystem {
    hostFile = /. + (repoDir + "/examples/workstation.json");
    version = ver;
    rootSize = "8G";
    updateUrl = updateUrl;
    lockdownKernel = true;
    serialJournal = true;
    vmTestConsole = true;
    signerPackage = signerPkg;
    compositorPackage = compositorPkg;
    updaterPackage = updaterPkg;
    extraModules = [
      {
        openagentsOs.image.releaseChannel = "stable";
        openagentsOs.image.releasePubringFile = pubringPath;
        openagentsOs.image.releaseEd25519PubkeyFile = edPubPath;
      }
    ];
  };

  sys100 = mkVer "1.0.0";
  sys101 = mkVer "1.0.1";
in
{
  image100 = sys100.config.system.build.image;
  image101 = sys101.config.system.build.image;
  kernel = sys100.config.boot.kernelPackages.kernel.out;
  systemd = sys100.config.systemd.package.out;
  ukify = pkgs.systemdUkify.out;
}
EOF

export OA_FLAKE_DIR="$FLAKE_DIR"
export OA_REPO_DIR="$REPO"
export OA_WORK_DIR="$WORK"
export OA_UPDATE_URL="$UPDATE_URL"

BUILD_T0="$(date +%s)"
IMG100_OUT="$(timeout 900 nix build --no-link --print-out-paths --impure -f "$WORK/appliances.nix" image100 | tail -n 1)"
IMG101_OUT="$(timeout 900 nix build --no-link --print-out-paths --impure -f "$WORK/appliances.nix" image101 | tail -n 1)"
KERN_OUT="$(timeout 120 nix build --no-link --print-out-paths --impure -f "$WORK/appliances.nix" kernel | tail -n 1)"
SYSTEMD_OUT="$(timeout 120 nix build --no-link --print-out-paths --impure -f "$WORK/appliances.nix" systemd | tail -n 1)"
UKIFY_OUT="$(timeout 120 nix build --no-link --print-out-paths --impure -f "$WORK/appliances.nix" ukify | tail -n 1)"
BUILD_T1="$(date +%s)"

RAW_100="$(find "$IMG100_OUT" -maxdepth 2 -name '*.raw' | head -n 1)"
RAW_101="$(find "$IMG101_OUT" -maxdepth 2 -name '*.raw' | head -n 1)"
[[ -f "$RAW_100" && -f "$RAW_101" ]] || { echo "FAIL: missing built .raw images" >&2; exit 1; }
echo "  built 1.0.0 + 1.0.1 raw images in $((BUILD_T1 - BUILD_T0))s"
echo "    1.0.0: $RAW_100 ($(du -h "$RAW_100" | awk '{print $1}'))"
echo "    1.0.1: $RAW_101 ($(du -h "$RAW_101" | awk '{print $1}'))"

# Publish properly signed 1.0.1 channel via publish_ab_release.sh
timeout 300 "$PUBLISHER" publish \
  --version 1.0.1 \
  --channel stable \
  --boot-tries 3 \
  --xz-level 1 \
  --key-dir "$WORK/keys" \
  --out-dir "$WORK/http/signed" \
  --raw-image "$RAW_101" \
  --gpg-bin "$GPG_BIN" \
  --openssl-bin "$OPENSSL_BIN" \
  --xz-bin "$XZ_BIN" \
  --sfdisk-bin "$SFDISK_BIN" \
  --mcopy-bin "$MCOPY_BIN" \
  --mdir-bin "$MDIR_BIN"

# Construct negative channel 1: unsigned 1.0.1 (missing both GPG and Ed25519 signatures)
cp -R "$WORK/http/signed" "$WORK/http/unsigned"
rm -f "$WORK/http/unsigned/SHA256SUMS.gpg" "$WORK/http/unsigned/manifest.json.sig"

# Construct negative channel 2: tampered 1.0.1 (modified manifest.json & SHA256SUMS, signatures invalid)
cp -R "$WORK/http/signed" "$WORK/http/tampered"
printf '\n' >> "$WORK/http/tampered/manifest.json"
printf '# tampered\n' >> "$WORK/http/tampered/SHA256SUMS"

# Construct negative channel 3: cryptographically signed downgrade (0.9.9 < 1.0.0)
timeout 120 "$PUBLISHER" publish \
  --version 0.9.9 \
  --channel stable \
  --boot-tries 3 \
  --key-dir "$WORK/keys" \
  --out-dir "$WORK/http/downgrade" \
  --uki "$WORK/http/signed/openagents-os_1.0.1.efi" \
  --root-xz "$WORK/http/signed/openagents-os_1.0.1.root.raw.xz" \
  --gpg-bin "$GPG_BIN" \
  --openssl-bin "$OPENSSL_BIN"

# Start localhost-only HTTP server serving channels to QEMU SLIRP guest (10.0.2.2:<HTTP_PORT>)
python3 -m http.server "$HTTP_PORT" --bind 127.0.0.1 --directory "$WORK/http" \
  >"$WORK/http.log" 2>&1 &
HTTP_PID=$!
sleep 0.4
kill -0 "$HTTP_PID" 2>/dev/null || { echo "FAIL: HTTP server failed to start:" >&2; cat "$WORK/http.log" >&2; exit 1; }

# Prepare sparse 11 GiB disk from 1.0.0 image (Slot A + 8G _empty Slot B + TPM2-LUKS /home)
DISK="$WORK/disk.raw"
cp --sparse=auto "$RAW_100" "$DISK"
chmod u+w "$DISK"
truncate -s 11G "$DISK"

OVMF_VARS="$WORK/OVMF_VARS.fd"
cp "$OVMF_VARS_SRC" "$OVMF_VARS"
chmod u+w "$OVMF_VARS"

TPM_STATE="$WORK/tpmstate"
mkdir -p "$TPM_STATE"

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
  timeout 300 "$QEMU_BIN" \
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
    -netdev "user,id=net0" \
    -device "virtio-net-pci,netdev=net0" \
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
  for _ in $(seq 1 $((max_s * 5))); do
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
  python3 - "$SFDISK_BIN" "$DISK" <<'PY'
import json, subprocess, sys
out = subprocess.check_output([sys.argv[1], "-J", sys.argv[2]], text=True)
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

cat > "$WORK/poweroff.sh" <<'EOF'
sync
nohup sh -c 'sleep 0.2; systemctl poweroff' >/dev/null 2>&1 &
EOF

# ===========================================================================
# Stage 1: Boot 1 (Slot A, 1.0.0)
# ===========================================================================
echo "==> [Phase 4/8] Boot 1 (Slot A, 1.0.0): repart + TPM2 /home + blessing + sentinel + hardening"
start_swtpm "$WORK/swtpm-boot1.log"
BOOT1_SOCK="$WORK/testctl-boot1.sock"
BOOT1_LOG="$WORK/boot1.serial.log"
start_qemu "$BOOT1_LOG" "$BOOT1_SOCK"

if ! vm_wait_ready "$BOOT1_SOCK" 45; then
  echo "FAIL: Boot 1 did not reach boot-complete.target within 45s" >&2
  tail -n 120 "$BOOT1_LOG" >&2 || true
  cat "$WORK/qemu.stderr.log" >&2 || true
  exit 1
fi

cat > "$WORK/boot1-check.sh" <<'EOF'
set -euo pipefail
echo "=== Boot 1 Version & Partitions ==="
grep -E '^(ID|IMAGE_ID|IMAGE_VERSION)=' /etc/os-release
test "$(cat /etc/openagents-os/release-version)" = "1.0.0"
test "$(cat /etc/openagents-os/release-channel)" = "stable"
STORE_SRC="$(findmnt -fn -o SOURCE /nix/store)"
STORE_LABEL="$(lsblk -no PARTLABEL "$STORE_SRC" | head -n 1)"
echo "BOOT1_STORE_SLOT=$STORE_LABEL"
test "$STORE_LABEL" = "openagents-os_1.0.0"
lsblk -no PARTLABEL | grep -qx "_empty"
lsblk -no PARTLABEL | grep -qx "openagents-home"
test -L /run/systemd/volatile-root

echo "=== Boot 1 Blessing & Keyrings ==="
systemctl is-active boot-complete.target
test -f /boot/EFI/Linux/openagents-os_1.0.0.efi
! ls /boot/EFI/Linux/openagents-os_1.0.0+*.efi >/dev/null 2>&1
test -s /etc/systemd/import-pubring.gpg
test -s /etc/openagents-os/release-pubring.gpg
test -s /etc/openagents-os/release-ed25519.pub.hex
grep -q "Verify=yes" /etc/sysupdate.d/10-uki.transfer
grep -q "Verify=yes" /etc/sysupdate.d/20-root.transfer
grep -q "ProtectVersion=%A" /etc/sysupdate.d/10-uki.transfer
grep -q "ProtectVersion=%A" /etc/sysupdate.d/20-root.transfer

echo "=== Boot 1 oa-signer & TPM2 /home Sentinel ==="
systemctl is-active oa-signer.service
systemctl is-active oa-compositor.service
SIGNER_JSON="$(oa-signer-ctl --socket /run/oa-signer/oa-signer.sock --json status)"
echo "BOOT1_SIGNER_STATUS=$SIGNER_JSON"
jq -e '.ok == true and .sealed == true and (.backend == "tpm2_tools" or .backend == "tpm2_hw")' <<< "$SIGNER_JSON" >/dev/null

mkdir -p /home/openagents
cat > /home/openagents/ab-upgrade-sentinel.txt <<'SENTINEL'
openagents-os-p2-17-sysupdate-ab-sentinel
origin=slot-a-1.0.0
tpm2-luks2-home=persistent
SENTINEL
sync
SENTINEL_SHA="$(sha256sum /home/openagents/ab-upgrade-sentinel.txt | awk '{print $1}')"
echo "SENTINEL_SHA256=$SENTINEL_SHA"
EOF

BOOT1_OUT="$WORK/boot1.out"
vm_exec "$BOOT1_SOCK" 45 "$WORK/boot1-check.sh" | tee "$BOOT1_OUT"
BOOT1_PUBKEY="$(grep '^BOOT1_SIGNER_STATUS=' "$BOOT1_OUT" | sed 's/^BOOT1_SIGNER_STATUS=//' | jq -r '.pubkey')"
SENTINEL_SHA256="$(grep '^SENTINEL_SHA256=' "$BOOT1_OUT" | cut -d= -f2)"
[[ "${#BOOT1_PUBKEY}" -eq 64 && "${#SENTINEL_SHA256}" -eq 64 ]] || { echo "FAIL: bad pubkey or sentinel sha" >&2; exit 1; }
echo "  Boot 1 oa-signer pubkey: $BOOT1_PUBKEY"
echo "  Boot 1 /home sentinel:   $SENTINEL_SHA256"

# Confirm Domain 0 hardening suite still passes 100% live on Boot 1
vm_exec "$BOOT1_SOCK" 45 "$REPO/tests/test_image_hardening.sh" | tee "$WORK/hardening-boot1.out"
grep -q "HARDENING_LIVE_RESULT: PASS" "$WORK/hardening-boot1.out"

# ===========================================================================
# Stage 2: Negative Security Checks (Unsigned, Tampered, & Downgraded)
# ===========================================================================
echo "==> [Phase 5/8] Negative Security Checks inside live guest (unsigned, tampered, signed downgrade)"
cat > "$WORK/negative-checks.sh" <<EOF
set -euo pipefail
# Configure QEMU SLIRP virtio-net interface inside guest
modprobe virtio_net 2>/dev/null || true
IFACE=""
for d in /sys/class/net/*; do
  n="\$(basename "\$d")"
  [[ "\$n" == "lo" ]] && continue
  IFACE="\$n"
  break
done
[[ -n "\$IFACE" ]] || { echo "FAIL: no virtio-net interface found" >&2; ip link; exit 1; }
ip addr flush dev "\$IFACE" || true
ip addr add 10.0.2.15/24 dev "\$IFACE"
ip link set "\$IFACE" up
ip route replace default via 10.0.2.2 dev "\$IFACE"

# Confirm SLIRP HTTP reachability to host channel server
curl -fsS --max-time 10 "http://10.0.2.2:${HTTP_PORT}/signed/manifest.json" | jq -e '.version == "1.0.1"' >/dev/null
echo "NET_SLIRP_READY=ok iface=\$IFACE"

make_temp_defs() {
  local dir="\$1"
  local url="\$2"
  mkdir -p "\$dir"
  sed "s|^Path=http.*|Path=\${url}|" /etc/sysupdate.d/10-uki.transfer > "\$dir/10-uki.transfer"
  sed "s|^Path=http.*|Path=\${url}|" /etc/sysupdate.d/20-root.transfer > "\$dir/20-root.transfer"
}

assert_slot_b_untouched() {
  local label="\$1"
  lsblk -no PARTLABEL | grep -qx "_empty" || { echo "FAIL [\${label}]: _empty Slot B was modified!" >&2; exit 1; }
  if ls /boot/EFI/Linux/openagents-os_1.0.1*.efi /boot/EFI/Linux/openagents-os_0.9.9*.efi >/dev/null 2>&1; then
    echo "FAIL [\${label}]: unexpected UKI written to ESP!" >&2
    ls -la /boot/EFI/Linux >&2
    exit 1
  fi
}

# 2a. Unsigned 1.0.1 channel -> HARD REFUSAL by BOTH oa-update and systemd-sysupdate
echo "--- 2a: Testing unsigned 1.0.1 channel ---"
make_temp_defs /tmp/defs-unsigned "http://10.0.2.2:${HTTP_PORT}/unsigned/"
set +e
OUT_UNSIG="\$(oa-update os-apply --url "http://10.0.2.2:${HTTP_PORT}/unsigned/" --definitions /tmp/defs-unsigned --json 2>/tmp/oa-unsig.err)"
RC_UNSIG=\$?
set -e
echo "UNSIGNED_OA_UPDATE_RC=\$RC_UNSIG OUT=\$OUT_UNSIG"
test "\$RC_UNSIG" -ne 0
jq -e '.ok == false and .verdict == "deny_no_sig"' <<< "\$OUT_UNSIG" >/dev/null

set +e
systemd-sysupdate --verify=yes --definitions=/tmp/defs-unsigned update 1.0.1 >/tmp/su-unsig.out 2>&1
RC_SU_UNSIG=\$?
set -e
echo "UNSIGNED_SYSUPDATE_RC=\$RC_SU_UNSIG"
test "\$RC_SU_UNSIG" -ne 0
assert_slot_b_untouched "unsigned-1.0.1"
echo "PASS [2a]: Unsigned 1.0.1 hard-refused; Slot B untouched"

# 2b. Tampered 1.0.1 channel -> HARD REFUSAL by BOTH oa-update and systemd-sysupdate
echo "--- 2b: Testing tampered 1.0.1 channel ---"
make_temp_defs /tmp/defs-tampered "http://10.0.2.2:${HTTP_PORT}/tampered/"
set +e
OUT_TAMP="\$(oa-update os-apply --url "http://10.0.2.2:${HTTP_PORT}/tampered/" --definitions /tmp/defs-tampered --json 2>/tmp/oa-tamp.err)"
RC_TAMP=\$?
set -e
echo "TAMPERED_OA_UPDATE_RC=\$RC_TAMP OUT=\$OUT_TAMP"
test "\$RC_TAMP" -ne 0
jq -e '.ok == false and .verdict == "deny_bad_sig"' <<< "\$OUT_TAMP" >/dev/null

set +e
systemd-sysupdate --verify=yes --definitions=/tmp/defs-tampered update 1.0.1 >/tmp/su-tamp.out 2>&1
RC_SU_TAMP=\$?
set -e
echo "TAMPERED_SYSUPDATE_RC=\$RC_SU_TAMP"
test "\$RC_SU_TAMP" -ne 0
assert_slot_b_untouched "tampered-1.0.1"
echo "PASS [2b]: Tampered 1.0.1 hard-refused; Slot B untouched"

# 2c. Cryptographically signed downgrade 0.9.9 (< 1.0.0) -> HARD REFUSAL by #authority release-policy.coax
echo "--- 2c: Testing cryptographically signed downgrade 0.9.9 ---"
make_temp_defs /tmp/defs-downgrade "http://10.0.2.2:${HTTP_PORT}/downgrade/"
set +e
OUT_DOWN="\$(oa-update os-apply --url "http://10.0.2.2:${HTTP_PORT}/downgrade/" --definitions /tmp/defs-downgrade --json 2>/tmp/oa-down.err)"
RC_DOWN=\$?
set -e
echo "DOWNGRADE_OA_UPDATE_RC=\$RC_DOWN OUT=\$OUT_DOWN"
test "\$RC_DOWN" -ne 0
jq -e '.ok == false and .verdict == "deny_downgrade"' <<< "\$OUT_DOWN" >/dev/null
assert_slot_b_untouched "downgrade-0.9.9"
echo "PASS [2c]: Signed downgrade 0.9.9 hard-refused by release-policy.coax; Slot B untouched"

rm -rf /tmp/defs-unsigned /tmp/defs-tampered /tmp/defs-downgrade /tmp/su-unsig.out /tmp/su-tamp.out /tmp/oa-unsig.err /tmp/oa-tamp.err /tmp/oa-down.err
EOF

vm_exec "$BOOT1_SOCK" 90 "$WORK/negative-checks.sh" | tee "$WORK/negative-checks.out"

# ===========================================================================
# Stage 3: Live Signed Upgrade (Slot A 1.0.0 -> Slot B 1.0.1)
# ===========================================================================
echo "==> [Phase 6/8] Live Signed A/B Upgrade inside guest (Slot A 1.0.0 -> Slot B 1.0.1)"
cat > "$WORK/live-upgrade.sh" <<'EOF'
set -euo pipefail
echo "=== systemd-sysupdate list (pre-upgrade) ==="
systemd-sysupdate --verify=yes --no-pager list

echo "=== Running oa-update os-apply (pure-Coax Ed25519 + GPG + release-policy -> systemd-sysupdate) ==="
APPLY_JSON="$(oa-update os-apply --json)"
echo "APPLY_JSON=$APPLY_JSON"
jq -e '.ok == true and .verdict == "allow_stage" and .applied == true and .current_version == "1.0.0" and .candidate_version == "1.0.1" and .active_slot == "A" and .target_slot == "B"' <<< "$APPLY_JSON" >/dev/null

echo "=== Post-upgrade partitions & ESP ==="
lsblk -o NAME,SIZE,PARTLABEL,FSTYPE,MOUNTPOINT
lsblk -no PARTLABEL | grep -qx "openagents-os_1.0.0"
lsblk -no PARTLABEL | grep -qx "openagents-os_1.0.1"
! lsblk -no PARTLABEL | grep -qx "_empty"

ls -la /boot/EFI/Linux
test -f /boot/EFI/Linux/openagents-os_1.0.0.efi
test -f /boot/EFI/Linux/openagents-os_1.0.1+3-0.efi || test -f /boot/EFI/Linux/openagents-os_1.0.1+3.efi

echo "=== systemd-sysupdate pending ==="
systemd-sysupdate pending
sync
EOF

vm_exec "$BOOT1_SOCK" 240 "$WORK/live-upgrade.sh" | tee "$WORK/live-upgrade.out"

# Clean poweroff of Boot 1 (Slot A 1.0.0)
vm_exec "$BOOT1_SOCK" 15 "$WORK/poweroff.sh" || true
wait_qemu_exit 30
stop_vm_procs
echo "PASS [Phase 6]: Signed 1.0.1 staged to Slot B + ESP openagents-os_1.0.1+3.efi"

# ===========================================================================
# Stage 4: Boot 2 (Slot B, 1.0.1)
# ===========================================================================
echo "==> [Phase 7/8] Boot 2 (Slot B, 1.0.1): boot into upgraded Slot B, bless 1.0.1, verify TPM2 /home & oa-signer continuity"
start_swtpm "$WORK/swtpm-boot2.log"
BOOT2_SOCK="$WORK/testctl-boot2.sock"
BOOT2_LOG="$WORK/boot2.serial.log"
start_qemu "$BOOT2_LOG" "$BOOT2_SOCK"

if ! vm_wait_ready "$BOOT2_SOCK" 45; then
  echo "FAIL: Boot 2 (Slot B 1.0.1) did not reach boot-complete.target within 45s" >&2
  tail -n 120 "$BOOT2_LOG" >&2 || true
  cat "$WORK/qemu.stderr.log" >&2 || true
  exit 1
fi

cat > "$WORK/boot2-verify.sh" <<EOF
set -euo pipefail
echo "=== Boot 2 Slot B (1.0.1) Verification ==="
grep -E '^(ID|IMAGE_ID|IMAGE_VERSION)=' /etc/os-release
grep -qx 'IMAGE_VERSION=1.0.1' /etc/os-release || grep -qx 'IMAGE_VERSION="1.0.1"' /etc/os-release
test "\$(cat /etc/openagents-os/release-version)" = "1.0.1"

STORE_SRC="\$(findmnt -fn -o SOURCE /nix/store)"
STORE_LABEL="\$(lsblk -no PARTLABEL "\$STORE_SRC" | head -n 1)"
echo "BOOT2_STORE_SLOT=\$STORE_LABEL"
test "\$STORE_LABEL" = "openagents-os_1.0.1"

echo "=== Boot 2 Blessing ==="
systemctl is-active boot-complete.target
ls -la /boot/EFI/Linux
test -f /boot/EFI/Linux/openagents-os_1.0.1.efi
! ls /boot/EFI/Linux/openagents-os_1.0.1+*.efi >/dev/null 2>&1

echo "=== Boot 2 TPM2 /home Auto-Unlock & Sentinel SHA-256 ==="
test "\$(findmnt -no SOURCE /home)" = "/dev/mapper/home"
cryptsetup status home | grep -q "LUKS2"
ACTUAL_SHA="\$(sha256sum /home/openagents/ab-upgrade-sentinel.txt | awk '{print \$1}')"
echo "BOOT2_SENTINEL_SHA256=\$ACTUAL_SHA"
test "\$ACTUAL_SHA" = "$SENTINEL_SHA256"

echo "=== Boot 2 oa-signer Pubkey Continuity ==="
systemctl is-active oa-signer.service
systemctl is-active oa-compositor.service
SIGNER_JSON="\$(oa-signer-ctl --socket /run/oa-signer/oa-signer.sock --json status)"
echo "BOOT2_SIGNER_STATUS=\$SIGNER_JSON"
PUBKEY2="\$(jq -r '.pubkey' <<< "\$SIGNER_JSON")"
test "\$PUBKEY2" = "$BOOT1_PUBKEY"
EOF

vm_exec "$BOOT2_SOCK" 45 "$WORK/boot2-verify.sh" | tee "$WORK/boot2-verify.out"

vm_exec "$BOOT2_SOCK" 15 "$WORK/poweroff.sh" || true
wait_qemu_exit 30
stop_vm_procs
echo "PASS [Phase 7]: Boot 2 booted Slot B (1.0.1), blessed openagents-os_1.0.1.efi, preserved TPM2 /home & oa-signer pubkey"

# ===========================================================================
# Stage 5: Broken Slot C (1.0.2) TriesLeft=3 -> 2 -> 1 -> 0 Automatic Rollback to Slot B (1.0.1)
# ===========================================================================
echo "==> [Phase 8/8] Staging unbootable 1.0.2+3.efi (TriesLeft=3) & proving automatic rollback to blessed Slot B (1.0.1)"
ESP_OFF="$(esp_offset_bytes)"
ESP_IMG="${DISK}@@${ESP_OFF}"

cat > "$WORK/slot-c-os-release" <<'EOF'
ID=openagents-os
NAME="OpenAgents OS"
IMAGE_ID=openagents-os
IMAGE_VERSION=1.0.2
VERSION_ID=1.0.2
EOF

BROKEN_UKI="$WORK/openagents-os_1.0.2+3.efi"
timeout 60 "$UKIFY_OUT/lib/systemd/ukify" build \
  --linux "$KERN_OUT/bzImage" \
  --cmdline "root=/dev/disk/by-partlabel/openagents-os_1.0.2 panic=1 console=ttyS0,115200" \
  --os-release "@$WORK/slot-c-os-release" \
  --stub "$SYSTEMD_OUT/lib/systemd/boot/efi/linuxx64.efi.stub" \
  --output "$BROKEN_UKI" >/dev/null

MTOOLS_SKIP_CHECK=1 "$MCOPY_BIN" -o -i "$ESP_IMG" "$BROKEN_UKI" ::/EFI/Linux/openagents-os_1.0.2+3.efi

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

for attempt in 1 2 3; do
  case "$attempt" in
    1) expect_suffix="+2-1" ;;
    2) expect_suffix="+1-2" ;;
    3) expect_suffix="+0-3" ;;
  esac
  echo "  -> Broken 1.0.2 boot attempt $attempt/3 (expecting systemd-boot decrement to $expect_suffix)"
  start_swtpm "$WORK/swtpm-fail-${attempt}.log"
  FAIL_LOG="$WORK/slotc-fail-${attempt}.serial.log"
  start_qemu "$FAIL_LOG" "$WORK/testctl-fail-${attempt}.sock"
  wait_qemu_exit 35
  stop_vm_procs

  if ! grep -Eq "Kernel panic|Rebooting in 1 second|openagents-os_1\.0\.2" "$FAIL_LOG"; then
    echo "FAIL: Broken 1.0.2 attempt $attempt did not hit expected kernel panic:" >&2
    tail -n 60 "$FAIL_LOG" >&2 || true
    exit 1
  fi
  expect_esp_uki "openagents-os_1.0.2${expect_suffix}.efi"
  echo "  PASS [Attempt $attempt/3]: 1.0.2 panicked before boot-complete; systemd-boot decremented to openagents-os_1.0.2${expect_suffix}.efi"
done

echo "  -> Boot 4: Automatic rollback to blessed Slot B (1.0.1) (zero manual intervention)"
start_swtpm "$WORK/swtpm-rollback.log"
RB_LOG="$WORK/rollback-slotb.serial.log"
RB_SOCK="$WORK/testctl-rollback.sock"
start_qemu "$RB_LOG" "$RB_SOCK"

if ! vm_wait_ready "$RB_SOCK" 45; then
  echo "FAIL: Automatic rollback Boot 4 did not reach Slot B (1.0.1) boot-complete.target within 45s" >&2
  tail -n 120 "$RB_LOG" >&2 || true
  exit 1
fi

cat > "$WORK/rollback-verify.sh" <<EOF
set -euo pipefail
echo "=== Rollback Slot B (1.0.1) Verification ==="
grep -qx 'IMAGE_VERSION=1.0.1' /etc/os-release || grep -qx 'IMAGE_VERSION="1.0.1"' /etc/os-release
test "\$(cat /etc/openagents-os/release-version)" = "1.0.1"
STORE_SRC="\$(findmnt -fn -o SOURCE /nix/store)"
STORE_LABEL="\$(lsblk -no PARTLABEL "\$STORE_SRC" | head -n 1)"
echo "ROLLBACK_ACTIVE_SLOT=\$STORE_LABEL"
test "\$STORE_LABEL" = "openagents-os_1.0.1"

echo "=== ESP /EFI/Linux after rollback ==="
ls -la /boot/EFI/Linux
test -f /boot/EFI/Linux/openagents-os_1.0.2+0-3.efi
test -f /boot/EFI/Linux/openagents-os_1.0.1.efi

echo "=== TPM2 /home auto-unlock & sentinel SHA-256 preserved ==="
test "\$(findmnt -no SOURCE /home)" = "/dev/mapper/home"
cryptsetup status home | grep -q "LUKS2"
RB_SHA="\$(sha256sum /home/openagents/ab-upgrade-sentinel.txt | awk '{print \$1}')"
echo "ROLLBACK_SENTINEL_SHA256=\$RB_SHA"
test "\$RB_SHA" = "$SENTINEL_SHA256"

echo "=== oa-signer TPM2 pubkey preserved across rollback ==="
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
stop_http

echo "============================================================"
echo "P2_17_SYSUPDATE_AB_E2E_RESULT: PASS"
echo "  release_policy_mutants: 0 survived"
echo "  negative_security:      unsigned (deny_no_sig), tampered (deny_bad_sig), downgrade 0.9.9 (deny_downgrade) -> ALL HARD REFUSED"
echo "  live_signed_upgrade:    Slot A (openagents-os_1.0.0) -> Slot B (openagents-os_1.0.1) via oa-update + systemd-sysupdate --verify=yes"
echo "  slot_c_rollback:        1.0.2 (+3 -> +2-1 -> +1-2 -> +0-3) -> automatic rollback to blessed Slot B (openagents-os_1.0.1)"
echo "  tpm2_home_sentinel:     $SENTINEL_SHA256 (100% PRESERVED ACROSS UPGRADE & ROLLBACK)"
echo "  oa_signer_pubkey:       $BOOT1_PUBKEY (100% PRESERVED ACROSS UPGRADE & ROLLBACK)"
echo "============================================================"
