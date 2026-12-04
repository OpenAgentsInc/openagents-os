#!/usr/bin/env bash
# Firm reason: 5 (end-to-end verification harness for M7 seL4 Microkit prototype: #authority mutation check, pure-Coax VirtIO effects audit, 0-libc freestanding aarch64 build, CapDL isolation verification, live QEMU seL4 boot, and independent BIP-340 Schnorr signature verification)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
COAX="${COAX:-$ROOT/coax/bin/coax}"
SEL4_DIR="$ROOT/research/sel4"
BUILD_DIR="${OUT_DIR:-$SEL4_DIR/build}"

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

# ---- [1/5] Coax #authority mutation check & pure-Coax VirtIO effects audit ----
if [[ "${SKIP_COAX_CHECKS:-0}" != "1" ]]; then
  [[ -x "$COAX" ]] || { echo "test_m7_sel4.sh: missing coax binary at $COAX" >&2; exit 2; }

  echo "==> [1/5] #authority check/test/mutate on core/policy/signer-policy.coax (0 surviving mutants required)"
  (
    cd "$ROOT"
    "$COAX" check core/policy/signer-policy.coax
    "$COAX" test core/policy/signer-policy.coax
    "$COAX" mutate core/policy/signer-policy.coax
  )

  echo "==> [2/5] Bounded #effects audit on oa-virtio-console.coax and research/sel4/oa_virtio_pd.coax"
  (
    cd "$ROOT"
    "$COAX" check linux/vmm/oa-virtio-console.coax
    "$COAX" test linux/vmm/oa-virtio-console.coax
    "$COAX" check research/sel4/oa_virtio_pd.coax
    "$COAX" test research/sel4/oa_virtio_pd.coax
    for mod in linux/vmm/oa-virtio-console.coax research/sel4/oa_virtio_pd.coax; do
      "$COAX" deps "$mod" --effects | python3 -c '
import json, sys
d = json.load(sys.stdin)
assert d["schema"] == "coax.effects.v1" and d["status"] == "inspected", d
bad = []
for p in d["procedures"]:
    for e in p["effects"]:
        if e["kind"] in ("foreign", "foreign_call", "unsafe", "clock", "external_io", "file_io", "net_io"):
            bad.append((p["name"], e["kind"]))
assert not bad, f"unexpected foreign/unsafe/io effects: {bad}"
print(f"  PASS: {sys.argv[1]} inspected {d[\"procedure_count\"]} procedures; 0 foreign/unsafe/io effects")
' "$mod"
    done
  )
fi

# ---- [3/5] Build freestanding aarch64 PDs, verify 0 libc, and generate seL4 loader.img ----
if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
  echo "==> [3/5] Building freestanding Coax seL4 Microkit image (research/sel4/build.sh)"
  OUT_DIR="$BUILD_DIR" "$SEL4_DIR/build.sh"
fi

[[ -f "$BUILD_DIR/loader.img" ]] || { echo "test_m7_sel4.sh: missing $BUILD_DIR/loader.img" >&2; exit 1; }
[[ -f "$BUILD_DIR/report.txt" ]] || { echo "test_m7_sel4.sh: missing $BUILD_DIR/report.txt" >&2; exit 1; }

# ---- [4/5] Static CapDL isolation verification on Microkit report.txt ----
echo "==> [4/5] Verifying seL4 CapDL isolation in report.txt"
python3 - "$BUILD_DIR/report.txt" << 'PY'
import re, sys

text = open(sys.argv[1], "r", encoding="utf-8").read()

# Verify all 3 protection domain TCBs exist.
for pd in ("tcb_oa_signer", "tcb_oa_virtio", "tcb_guest_client"):
    assert f"TCB: '{pd}'" in text, f"missing {pd} in CapDL report"

# Extract CNode section for cnode_guest_client and verify zero capabilities to oa_signer.
m = re.search(r"- CNode: 'cnode_guest_client'\n(.*?)(?:\n\t- CNode:|\n# |\Z)", text, re.S)
assert m, "missing cnode_guest_client in CapDL report"
guest_cnode = m.group(1)
assert "oa_signer" not in guest_cnode, f"isolation breach: guest_client CNode references oa_signer:\n{guest_cnode}"
assert "oa_virtio" in guest_cnode, f"expected guest_client channel to oa_virtio:\n{guest_cnode}"

# Verify VSpace frame mappings if present, or memory region isolation via PD references.
# Ensure guest_client has zero mapping to virtio_signer_ipc and oa_signer has zero mapping to guest_virtio_ring.
for line in text.splitlines():
    if "guest_client" in line and "virtio_signer_ipc" in line:
        raise AssertionError(f"isolation breach: guest_client references virtio_signer_ipc: {line}")
    if "oa_signer" in line and "guest_virtio_ring" in line:
        raise AssertionError(f"isolation breach: oa_signer references guest_virtio_ring: {line}")

print("  PASS: CapDL report verified — 3 isolated PDs; guest_client has 0 capabilities to oa_signer")
PY

# ---- [5/5] Boot real seL4 loader.img in QEMU aarch64 & verify live signed RPC + crypto ----
QEMU="${QEMU_BIN:-$(command -v qemu-system-aarch64 || true)}"
if [[ -z "$QEMU" ]]; then
  echo "test_m7_sel4.sh: qemu-system-aarch64 not found on PATH (set QEMU_BIN or run in an environment with QEMU)" >&2
  exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oaos-m7-sel4.XXXXXXXX")"
cleanup() {
  rm -rf "$WORK"
}
trap cleanup EXIT

SERIAL_LOG="$WORK/sel4.serial.log"
echo "==> [5/5] Booting real seL4 Microkit loader.img in QEMU ($QEMU)"

python3 - "$QEMU" "$BUILD_DIR/loader.img" "$SERIAL_LOG" << 'PY'
import os, signal, subprocess, sys, time

qemu_bin, img_path, log_path = sys.argv[1], sys.argv[2], sys.argv[3]
cmd = [
    qemu_bin,
    "-machine", "virt,virtualization=on",
    "-cpu", "cortex-a53",
    "-m", "size=2G",
    "-nographic",
    "-serial", "mon:stdio",
    "-device", f"loader,file={img_path},addr=0x70000000,cpu-num=0",
]

deadline = time.monotonic() + 30.0
proc = subprocess.Popen(
    cmd,
    stdin=subprocess.DEVNULL,
    stdout=subprocess.PIPE,
    stderr=subprocess.STDOUT,
    bufsize=0,
)

chunks = bytearray()
found_done = False
try:
    os.set_blocking(proc.stdout.fileno(), False)
    while time.monotonic() < deadline:
        try:
            data = proc.stdout.read(4096)
        except BlockingIOError:
            data = None
        if data:
            chunks.extend(data)
            text = chunks.decode("utf-8", errors="replace")
            if "SEL4_PROTOTYPE_PASS" in text or "SEL4_PROTOTYPE_FAIL" in text or "COAX_TRAP" in text:
                found_done = True
                # Brief drain for trailing newline
                time.sleep(0.1)
                try:
                    more = proc.stdout.read(4096)
                    if more:
                        chunks.extend(more)
                except BlockingIOError:
                    pass
                break
        elif proc.poll() is not None:
            break
        else:
            time.sleep(0.05)
finally:
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=3)

with open(log_path, "wb") as f:
    f.write(chunks)

if not found_done:
    sys.stderr.write("test_m7_sel4.sh: QEMU timed out before SEL4_PROTOTYPE_PASS\n")
PY

# Strip carriage returns for clean grep & display
tr -d '\r' < "$SERIAL_LOG" > "$WORK/sel4.clean.log"
cat "$WORK/sel4.clean.log"

assert_grep "Booting all finished, dropped to user space" "$WORK/sel4.clean.log" "seL4 kernel boot"
assert_grep "MON\|INFO: Microkit Monitor started!" "$WORK/sel4.clean.log" "Microkit monitor startup"
assert_grep "OA_SIGNER\|INIT ready pubkey=[0-9a-f]{64} epoch=1" "$WORK/sel4.clean.log" "oa_signer PD init"
assert_grep "OA_VIRTIO\|INIT ready queue_size=8" "$WORK/sel4.clean.log" "oa_virtio PD init"
assert_grep "SEL4_ISOLATION_CHANNEL_DENIED_OK ch=1" "$WORK/sel4.clean.log" "ungranted channel refusal"
assert_grep "SEL4_PUBKEY_RPC_OK pubkey=[0-9a-f]{64} epoch=1" "$WORK/sel4.clean.log" "pubkey RPC over VirtIO+seL4"
assert_grep "SEL4_SIGNED_RPC_OK pubkey=[0-9a-f]{64} id=[0-9a-f]{64} sig=[0-9a-f]{128}" "$WORK/sel4.clean.log" "BIP-340 signed RPC"
assert_grep "SEL4_TOKEN_MINT_OK granted_ttl_s=600 mac=[0-9a-f]{64}" "$WORK/sel4.clean.log" "HMAC-SHA256 scoped token mint"
assert_grep "SEL4_SPEND_ALLOW_OK spent_cents=400 remaining_cents=1600" "$WORK/sel4.clean.log" "USD-credit spend allow"
assert_grep "SEL4_NEG_UNTRUSTED_DENY_OK" "$WORK/sel4.clean.log" "untrusted_app refusal"
assert_grep "SEL4_NEG_FORBIDDEN_KIND_DENY_OK kinds=0,23194" "$WORK/sel4.clean.log" "forbidden Nostr kinds refusal"
assert_grep "SEL4_NEG_HOST_SPOOF_DENY_OK reason=host_uid_required" "$WORK/sel4.clean.log" "host_session spoof refusal"
assert_grep "SEL4_NEG_SPEND_APPROVAL_OK amount_cents=600 verdict=require_human_approval" "$WORK/sel4.clean.log" "human approval escalation"
assert_grep "SEL4_NEG_SPEND_OVERCAP_DENY_OK amount_cents=1700 spent_still=400" "$WORK/sel4.clean.log" "over-cap spend refusal"
assert_grep "SEL4_NEG_VIRTIO_MALICIOUS_OK cycle_err=4 oob_err=5 indirect_err=9" "$WORK/sel4.clean.log" "malicious VirtIO ring refusal"
assert_grep "SEL4_EPOCH_REVOKE_AND_STALE_DENY_OK new_epoch=2" "$WORK/sel4.clean.log" "epoch revocation & stale refusal"
assert_grep "SEL4_BENCH_IPC_VIRTIO iters=200 cntfrq_hz=[0-9]+ total_ticks=[0-9]+ avg_ticks=[0-9]+ avg_ns=[0-9]+" "$WORK/sel4.clean.log" "IPC/VirtIO latency benchmark"
assert_grep "SEL4_BENCH_SIGN_BIP340 iters=5 total_ticks=[0-9]+ avg_ticks=[0-9]+ avg_us=[0-9]+" "$WORK/sel4.clean.log" "BIP-340 sign latency benchmark"
assert_grep "^SEL4_PROTOTYPE_PASS$" "$WORK/sel4.clean.log" "final prototype pass"

# Independent host-side BIP-340 Schnorr cryptographic verification of the live signature
# produced inside seL4 and transported across VirtIO + seL4 PPC to guest_client!
echo "==> Independent host-side BIP-340 Schnorr verification of live seL4 signature"
python3 - "$WORK/sel4.clean.log" << 'PY'
import hashlib, re, sys

log = open(sys.argv[1], "r", encoding="utf-8").read()
m = re.search(r"SEL4_SIGNED_RPC_OK pubkey=([0-9a-f]{64}) id=([0-9a-f]{64}) sig=([0-9a-f]{128})", log)
assert m, "missing SEL4_SIGNED_RPC_OK line"
pub_hex, id_hex, sig_hex = m.group(1), m.group(2), m.group(3)

# Pure BIP-340 secp256k1 verification (zero third-party deps)
P = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEFFFFFC2F
N = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141
G = (
    0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798,
    0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8,
)

def lift_x(x):
    if x >= P:
        return None
    y_sq = (pow(x, 3, P) + 7) % P
    y = pow(y_sq, (P + 1) // 4, P)
    if pow(y, 2, P) != y_sq:
        return None
    return (x, y if y % 2 == 0 else P - y)

def point_add(p1, p2):
    if p1 is None: return p2
    if p2 is None: return p1
    x1, y1 = p1
    x2, y2 = p2
    if x1 == x2 and y1 != y2:
        return None
    if x1 == x2:
        lam = (3 * x1 * x1 * pow(2 * y1, P - 2, P)) % P
    else:
        lam = ((y2 - y1) * pow(x2 - x1, P - 2, P)) % P
    x3 = (lam * lam - x1 - x2) % P
    y3 = (lam * (x1 - x3) - y1) % P
    return (x3, y3)

def point_mul(p, k):
    r = None
    cur = p
    while k > 0:
        if k & 1:
            r = point_add(r, cur)
        cur = point_add(cur, cur)
        k >>= 1
    return r

def tagged_hash(tag, data):
    th = hashlib.sha256(tag.encode("utf-8")).digest()
    return hashlib.sha256(th + th + data).digest()

pub = bytes.fromhex(pub_hex)
msg = bytes.fromhex(id_hex)
sig = bytes.fromhex(sig_hex)
r = int.from_bytes(sig[:32], "big")
s = int.from_bytes(sig[32:], "big")
assert r < P and s < N, "r or s out of range"
pt = lift_x(int.from_bytes(pub, "big"))
assert pt is not None, "invalid secp256k1 x-only pubkey"
e = int.from_bytes(tagged_hash("BIP0340/challenge", sig[:32] + pub + msg), "big") % N
R = point_add(point_mul(G, s), point_mul(pt, (N - e) % N))
assert R is not None and (R[1] % 2 == 0) and R[0] == r, "BIP-340 signature verification FAILED!"
print(f"  PASS: independent host BIP-340 verify succeeded for pubkey={pub_hex[:16]}... id={id_hex[:16]}...")
PY

echo "PASS: M7 seL4 Microkit real boot, freestanding Coax oa-signer + oa-virtio, isolation, negative security checks, and BIP-340 verify succeeded."
