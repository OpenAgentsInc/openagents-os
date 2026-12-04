#!/usr/bin/env bash
# Firm reason: 5 (end-to-end verification wrapper exercising M4 #authority policies, pure Coax virtio-console effects, SSRF egress proxy, VmLimitError admission, SIGKILL durable journal recovery, and live Linux KVM/VSOCK 3-concurrent-microVM isolation)
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
build_dir="${OA_VMM_BUILD_DIR:-$repo/build}"
vmm="$build_dir/oa-vmm"
proxy="$build_dir/oa-egress-proxy"
vsockd="$build_dir/oa-vsockd"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

json_field() {
  python3 -c '
import json, sys
d = json.loads(sys.stdin.read())
v = d
for k in sys.argv[1].split("."):
    v = v[k]
if isinstance(v, bool):
    print("true" if v else "false")
elif isinstance(v, (dict, list)):
    print(json.dumps(v, separators=(",", ":")))
else:
    print(v)
' "$1"
}

tmp_dir="$(mktemp -d)"
pids=()
cleanup() {
  if [[ -d "$tmp_dir/kvm-state/vms" ]] && [[ -x "$vmm" ]]; then
    for vm_meta in "$tmp_dir/kvm-state/vms"/*.json; do
      if [[ -f "$vm_meta" ]]; then
        local vid
        vid="$(basename "$vm_meta" .json)"
        "$vmm" stop-vm --state-dir "$tmp_dir/kvm-state" --vm-id "$vid" >/dev/null 2>&1 || true
      fi
    done
  fi
  for p in "${pids[@]:-}"; do
    if [[ -n "$p" ]] && kill -0 "$p" 2>/dev/null; then
      kill "$p" 2>/dev/null || true
      wait "$p" 2>/dev/null || true
    fi
  done
  rm -rf "$tmp_dir"
}
trap cleanup EXIT

cd "$repo"

echo "==> [1/7] #authority check/test/mutate gates (0 surviving mutants required)"
for mod in core/policy/egress-policy.coax core/agent/journal.coax core/policy/isolation-policy.coax; do
  echo "  -> $mod"
  "$coax" check "$mod"
  "$coax" test "$mod"
  "$coax" mutate "$mod"
done
"$coax" check core/hal/vm_ops.coax
"$coax" test core/hal/vm_ops.coax
echo "PASS: #authority policies & vm_ops HAL passed with 0 surviving mutants"

echo "==> [2/7] Pure Coax virtio-console tests & bounded effects audit"
"$coax" check linux/vmm/oa-virtio-console.coax
"$coax" test linux/vmm/oa-virtio-console.coax
"$coax" deps linux/vmm/oa-virtio-console.coax --effects | python3 -c '
import json, sys
d = json.load(sys.stdin)
assert d["schema"] == "coax.effects.v1" and d["status"] == "inspected", d
bad = []
for p in d["procedures"]:
    for e in p["effects"]:
        if e["kind"] in ("foreign", "foreign_call", "unsafe", "clock", "external_io", "file_io", "net_io"):
            bad.append((p["name"], e["kind"]))
assert not bad, f"unexpected foreign/unsafe/io effects: {bad}"
cnt = d["procedure_count"]
print(f"PASS: oa-virtio-console.coax inspected {cnt} procedures; 0 foreign/unsafe/clock effects")
'

echo "==> [3/7] Building oa-vmm, oa-egress-proxy, and oa-vsockd"
OA_VMM_BUILD_DIR="$build_dir" "$repo/linux/vmm/build.sh"

echo "==> [4/7] Workspace secret-masking staging test"
ws_src="$tmp_dir/ws_src"
ws_dst="$tmp_dir/ws_dst"
mkdir -p "$ws_src/src" "$ws_src/.aws" "$ws_src/.ssh" "$ws_src/certs" "$ws_src/apps/api" "$ws_src/keys"
printf 'hello openagents\n' > "$ws_src/README.md"
printf 'main :: () {}\n' > "$ws_src/src/main.coax"
printf 'SECRET=root\n' > "$ws_src/.env"
printf 'SECRET=local\n' > "$ws_src/.env.local"
printf 'SECRET=prod\n' > "$ws_src/apps/api/.env.production"
printf '//registry.npmjs.org/:_authToken=secret\n' > "$ws_src/.npmrc"
printf '[default]\naws_secret_access_key=secret\n' > "$ws_src/.aws/credentials"
printf 'machine api.example.com password secret\n' > "$ws_src/.netrc"
printf 'PRIVATE KEY\n' > "$ws_src/.ssh/id_ed25519"
printf 'PRIVATE KEY\n' > "$ws_src/certs/server.pem"
printf 'PRIVATE KEY\n' > "$ws_src/certs/private.key"
printf 'PRIVATE KEY\n' > "$ws_src/keys/id_rsa"

stage_out="$("$vmm" stage-workspace --src "$ws_src" --dst "$ws_dst")"
echo "  stage-workspace: $stage_out"
[[ "$(printf '%s' "$stage_out" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$stage_out" | json_field copied)" == "2" ]]
[[ -f "$ws_dst/README.md" && -f "$ws_dst/src/main.coax" ]]
for secret in .env .env.local apps/api/.env.production .npmrc .aws .aws/credentials .netrc .ssh .ssh/id_ed25519 certs/server.pem certs/private.key keys/id_rsa; do
  if [[ -e "$ws_dst/$secret" ]]; then
    echo "FAIL: secret path leaked into staged workspace: $secret" >&2
    exit 1
  fi
done
echo "PASS: all 10 secret files/dirs masked; normal workspace files preserved"

echo "==> [5/7] Egress proxy SSRF, IPv4/IPv6 loopback/metadata, DNS-to-loopback & allowlist tests"
proxy_sock="$tmp_dir/egress.sock"
"$proxy" --allowlist "example.com,api.github.com,*.githubusercontent.com" --unix "$proxy_sock" &
proxy_pid=$!
pids+=("$proxy_pid")
for _ in $(seq 1 50); do
  [[ -S "$proxy_sock" ]] && break
  sleep 0.05
done
[[ -S "$proxy_sock" ]] || { echo "FAIL: oa-egress-proxy did not bind unix socket" >&2; exit 1; }

python3 - "$proxy_sock" <<'PY'
import socket, sys, json

sock_path = sys.argv[1]

def send_connect(target):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    s.connect(sock_path)
    req = f"CONNECT {target} HTTP/1.1\r\nHost: {target}\r\n\r\n".encode()
    s.sendall(req)
    chunks = []
    while True:
        data = s.recv(4096)
        if not data:
            break
        chunks.append(data)
    s.close()
    raw = b"".join(chunks).decode("utf-8", "replace")
    head, _, body = raw.partition("\r\n\r\n")
    status = int(head.splitlines()[0].split()[1])
    return status, json.loads(body.strip())

neg_cases = [
    ("127.0.0.1:80", "loopback_ip"),
    ("169.254.169.254:80", "link_local_ip"),
    ("10.0.0.1:80", "private_ip"),
    ("192.168.1.1:80", "private_ip"),
    ("172.16.5.4:80", "private_ip"),
    ("100.64.0.1:80", "private_ip"),
    ("[::1]:80", "loopback_ip"),
    ("[::ffff:127.0.0.1]:80", "loopback_ip"),
    ("[::ffff:169.254.169.254]:80", "link_local_ip"),
    ("[fe80::1]:80", "link_local_ip"),
    ("[fc00::1]:80", "private_ip"),
    ("evil.com:443", "not_allowlisted"),
    ("githubusercontent.com:443", "not_allowlisted"),
]

for target, expected_verdict in neg_cases:
    status, body = send_connect(target)
    assert status == 403, f"{target}: expected 403 got {status} ({body})"
    assert body["ok"] is False, f"{target}: expected ok=false got {body}"
    assert body["verdict"] == expected_verdict, f"{target}: expected {expected_verdict} got {body}"
    print(f"  BLOCKED 403 {target:30s} -> verdict={body['verdict']} stage={body['stage']}")
PY

# Post-DNS SSRF test: allowlist 'localhost' by hostname, prove post-DNS check STILL blocks 127.0.0.1/::1!
set +e
dns_ssrf_out="$("$proxy" --allowlist "localhost" --check-only "localhost")"
dns_ssrf_rc=$?
set -e
echo "  post-DNS loopback check: rc=$dns_ssrf_rc out=$dns_ssrf_out"
[[ "$dns_ssrf_rc" -ne 0 ]]
[[ "$(printf '%s' "$dns_ssrf_out" | json_field ok)" == "false" ]]
[[ "$(printf '%s' "$dns_ssrf_out" | json_field stage)" == "post_dns" ]]
[[ "$(printf '%s' "$dns_ssrf_out" | json_field verdict)" == "loopback_ip" ]]

# Allowlisted public target policy check (deterministic public IP + optional DNS host)
pub_out="$("$proxy" --allowlist "1.1.1.1,example.com" --check-only "1.1.1.1")"
echo "  allowlisted public target check: $pub_out"
[[ "$(printf '%s' "$pub_out" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$pub_out" | json_field verdict)" == "allow" ]]

kill "$proxy_pid" 2>/dev/null || true
wait "$proxy_pid" 2>/dev/null || true
echo "PASS: egress proxy refused all 13 SSRF/private/metadata/non-allowlisted targets + post-DNS loopback"

echo "==> [6/7] Over-capacity VmLimitError refusal + SIGKILL durable journal recovery + local RPC"
state_dir="$tmp_dir/state"

# Over-capacity refusals must return exact VmLimitError from isolation-policy.coax
check_limit() {
  local expect_verdict="$1"
  local expect_name="$2"
  local expect_knob="$3"
  shift 3
  set +e
  local out
  out="$("$vmm" order-run --state-dir "$state_dir" --run-id "lim-$expect_verdict" "$@" 2>&1)"
  local rc=$?
  set -e
  echo "  limit($expect_verdict): rc=$rc $out"
  [[ "$rc" -ne 0 ]]
  [[ "$(printf '%s' "$out" | json_field ok)" == "false" ]]
  [[ "$(printf '%s' "$out" | json_field error)" == "VmLimitError" ]]
  [[ "$(printf '%s' "$out" | json_field verdict)" == "$expect_verdict" ]]
  [[ "$(printf '%s' "$out" | json_field limit_name)" == "$expect_name" ]]
  [[ "$(printf '%s' "$out" | json_field knob)" == "$expect_knob" ]]
}

check_limit "low_disk" "free_disk_floor_gb" "isolation.disk_floor_gb" \
  --free-ram-gb 32 --total-cores 16 --free-disk-gb 20 --vm-ram-gb 2 --vm-cpus 2 --active-vms 0
check_limit "ram_exhausted" "max_vms_ram" "isolation.vm_ram_gb" \
  --free-ram-gb 4 --total-cores 16 --free-disk-gb 100 --vm-ram-gb 2 --vm-cpus 2 --active-vms 2
check_limit "cpu_exhausted" "max_vms_cpu" "isolation.vm_cpus" \
  --free-ram-gb 32 --total-cores 4 --free-disk-gb 100 --vm-ram-gb 2 --vm-cpus 2 --active-vms 2
check_limit "hard_cap_reached" "max_vms_hard_cap" "isolation.max_vms_hard" \
  --free-ram-gb 256 --total-cores 256 --free-disk-gb 200 --vm-ram-gb 1 --vm-cpus 1 --active-vms 64

# Durable journal SIGKILL recovery test (ordinary non-idempotent tool call!)
marker_out="$tmp_dir/crash_stdout.log"
"$vmm" order-run \
  --state-dir "$state_dir" \
  --run-id crash-nonidem \
  --vm-id vm-crash \
  --tool exec \
  --cmd "echo dangerous-side-effect" \
  --free-ram-gb 16 --total-cores 8 --free-disk-gb 100 --active-vms 0 \
  --simulate-hang-ms 30000 > "$marker_out" &
crash_pid=$!
pids+=("$crash_pid")

for _ in $(seq 1 60); do
  if grep -q '"tool_started"' "$marker_out" 2>/dev/null; then break; fi
  sleep 0.05
done
grep -q '"tool_started"' "$marker_out" || { echo "FAIL: crash run never recorded tool_started" >&2; exit 1; }

# Kill abruptly with SIGKILL mid-non-idempotent-tool-call!
kill -9 "$crash_pid" 2>/dev/null || true
wait "$crash_pid" 2>/dev/null || true

# Plant a stale/corrupt non-authoritative checkpoint to prove clean fallback to full log replay
printf '{"schema_version":1,"event_count":2,"log_checksum":999999,"valid":true,"action":"already_settled","terminal":"completed","may_auto_retry":false,"unknown_outcome_tool_id":0,"retry_tool_id":0,"completed_tools":1,"stream_deltas":0,"plan_checksum":999999,"last_seq":2}\n' \
  > "$state_dir/runs/crash-nonidem.ckpt.json"

rec1="$("$vmm" recover-run --state-dir "$state_dir" --run-id crash-nonidem)"
echo "  SIGKILL recovery (1st): $rec1"
[[ "$(printf '%s' "$rec1" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$rec1" | json_field action)" == "settle_unknown_outcome" ]]
[[ "$(printf '%s' "$rec1" | json_field terminal)" == "aborted" ]]
[[ "$(printf '%s' "$rec1" | json_field unknown_outcome)" == "true" ]]
[[ "$(printf '%s' "$rec1" | json_field unknown_outcome_tool_id)" == "1" ]]
[[ "$(printf '%s' "$rec1" | json_field may_auto_retry)" == "false" ]]
[[ "$(printf '%s' "$rec1" | json_field re_executed)" == "false" ]]
[[ "$(printf '%s' "$rec1" | json_field fell_back_to_replay)" == "true" ]]
[[ "$(printf '%s' "$rec1" | json_field appended_terminal)" == "true" ]]

# Second recovery must be idempotent (single terminal record invariant + valid checkpoint hit!)
rec2="$("$vmm" recover-run --state-dir "$state_dir" --run-id crash-nonidem)"
echo "  SIGKILL recovery (2nd): $rec2"
[[ "$(printf '%s' "$rec2" | json_field action)" == "already_settled" ]]
[[ "$(printf '%s' "$rec2" | json_field terminal)" == "aborted" ]]
[[ "$(printf '%s' "$rec2" | json_field appended_terminal)" == "false" ]]
[[ "$(printf '%s' "$rec2" | json_field used_checkpoint)" == "true" ]]
[[ "$(printf '%s' "$rec2" | json_field event_count)" == "3" ]]

# SIGKILL mid-idempotent tool call -> may_auto_retry == true
marker_idem="$tmp_dir/crash_idem.log"
"$vmm" order-run \
  --state-dir "$state_dir" \
  --run-id crash-idem \
  --vm-id vm-crash \
  --tool read_file \
  --path "/workspace/README.md" \
  --idempotent \
  --free-ram-gb 16 --total-cores 8 --free-disk-gb 100 --active-vms 0 \
  --simulate-hang-ms 30000 > "$marker_idem" &
idem_pid=$!
pids+=("$idem_pid")
for _ in $(seq 1 60); do
  if grep -q '"tool_started"' "$marker_idem" 2>/dev/null; then break; fi
  sleep 0.05
done
kill -9 "$idem_pid" 2>/dev/null || true
wait "$idem_pid" 2>/dev/null || true

rec_idem="$("$vmm" recover-run --state-dir "$state_dir" --run-id crash-idem)"
echo "  SIGKILL idempotent recovery: $rec_idem"
[[ "$(printf '%s' "$rec_idem" | json_field action)" == "retry_idempotent_tool" ]]
[[ "$(printf '%s' "$rec_idem" | json_field may_auto_retry)" == "true" ]]
[[ "$(printf '%s' "$rec_idem" | json_field retry_tool_id)" == "1" ]]

# Live oa-vsockd over AF_UNIX local RPC round-trip + list-runs + read-run-events
rpc_sock="$tmp_dir/vsockd.sock"
"$vsockd" --unix "$rpc_sock" &
vsockd_pid=$!
pids+=("$vsockd_pid")
for _ in $(seq 1 50); do
  [[ -S "$rpc_sock" ]] && break
  sleep 0.05
done
rpc_out="$("$vmm" order-run --state-dir "$state_dir" --run-id local-rpc-1 --vm-id vm-local --unix-sock "$rpc_sock" --tool ping --free-ram-gb 16 --total-cores 8 --free-disk-gb 100 --active-vms 0)"
echo "  local RPC ping: $rpc_out"
[[ "$(printf '%s' "$rpc_out" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$rpc_out" | json_field terminal)" == "completed" ]]

runs_out="$("$vmm" list-runs --state-dir "$state_dir")"
echo "  list-runs: $runs_out"
[[ "$(printf '%s' "$runs_out" | json_field ok)" == "true" ]]

ev_out="$("$vmm" read-run-events --state-dir "$state_dir" --run-id crash-nonidem)"
[[ "$(printf '%s' "$ev_out" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$ev_out" | json_field terminal)" == "aborted" ]]

kill "$vsockd_pid" 2>/dev/null || true
wait "$vsockd_pid" 2>/dev/null || true
echo "PASS: VmLimitError, SIGKILL unknown_outcome settlement, checkpoint fallback, and local RPC passed"

echo "==> [7/7] Live Linux KVM/VSOCK 3-concurrent-microVM isolation verification"
if [[ "$(uname -s)" != Linux ]] || [[ ! -r /dev/kvm ]] || [[ ! -w /dev/kvm ]] || [[ ! -r /dev/vhost-vsock ]]; then
  echo "SKIPPED on $(uname -s) (requires Linux host with /dev/kvm and /dev/vhost-vsock)"
  echo "ALL LOCAL M4 VMM TESTS PASSED"
  exit 0
fi

qemu_bin="${OA_QEMU:-$(command -v qemu-system-x86_64 || find /nix/store -maxdepth 3 -path '*-qemu-*/bin/qemu-system-x86_64' -type f 2>/dev/null | head -n 1 || true)}"
kernel_img="${OA_KERNEL:-/run/current-system/kernel}"
if [[ -z "$qemu_bin" || ! -x "$qemu_bin" ]]; then
  echo "FAIL: qemu-system-x86_64 not found on Linux KVM host" >&2
  exit 1
fi
if [[ ! -r "$kernel_img" ]]; then
  echo "FAIL: kernel image not readable at $kernel_img" >&2
  exit 1
fi

initrd_img="$tmp_dir/oa-guest-initramfs.cpio.gz"
echo "  building guest initramfs ($initrd_img)..."
OA_GUEST_INCLUDE_GIT="${OA_GUEST_INCLUDE_GIT:-1}" "$repo/linux/vmm/guest/build_initramfs.sh" "$initrd_img"

# Start host AF_VSOCK :10421 egress proxy
egress_port="${OA_EGRESS_VSOCK_PORT:-10421}"
"$proxy" --allowlist "example.com,api.github.com" --vsock-port "$egress_port" &
vsock_proxy_pid=$!
pids+=("$vsock_proxy_pid")
sleep 0.2
kill -0 "$vsock_proxy_pid" 2>/dev/null || { echo "FAIL: host AF_VSOCK egress proxy failed to bind :$egress_port" >&2; exit 1; }
echo "  host oa-egress-proxy listening on AF_VSOCK :$egress_port"

kvm_state="$tmp_dir/kvm-state"
mkdir -p "$kvm_state"

# Prepare 3 isolated git workroom repositories, each containing normal files + secret files (.env, .aws/credentials)
for idx in 1 2 3; do
  ws="$tmp_dir/workroom-$idx"
  mkdir -p "$ws/src" "$ws/.aws"
  printf 'workroom-%d baseline\n' "$idx" > "$ws/README.md"
  printf 'HOST_SECRET_%d=do_not_expose_to_guest\n' "$idx" > "$ws/.env"
  printf '[default]\naws_secret_access_key=super_secret_%d\n' "$idx" > "$ws/.aws/credentials"
  git -C "$ws" init -q
  git -C "$ws" config user.name host
  git -C "$ws" config user.email host@local
  git -C "$ws" add README.md
  git -C "$ws" commit -q -m "initial workroom-$idx"
done

# Boot 3 concurrent KVM microVMs in parallel!
cid_base="${OA_CID_BASE:-21}"
boot_pids=()
for idx in 1 2 3; do
  cid=$((cid_base + idx - 1))
  "$vmm" boot-vm \
    --state-dir "$kvm_state" \
    --vm-id "vm-$idx" \
    --cid "$cid" \
    --qemu "$qemu_bin" \
    --kernel "$kernel_img" \
    --initrd "$initrd_img" \
    --workspace "$tmp_dir/workroom-$idx" \
    --qemu-ram-mb 256 \
    --vm-ram-gb 1 \
    --vm-cpus 1 \
    --boot-timeout-ms 20000 \
    > "$tmp_dir/boot-vm-$idx.json" &
  boot_pids+=("$!")
done

for idx in 1 2 3; do
  if ! wait "${boot_pids[$((idx - 1))]}"; then
    echo "FAIL: vm-$idx failed to boot" >&2
    cat "$tmp_dir/boot-vm-$idx.json" >&2 || true
    cat "$kvm_state/vms/vm-$idx.console.log" >&2 || true
    exit 1
  fi
  boot_json="$(cat "$tmp_dir/boot-vm-$idx.json")"
  echo "  BOOTED vm-$idx: $boot_json"
  [[ "$(printf '%s' "$boot_json" | json_field ok)" == "true" ]]
done

# Verify isolation, workspace RPCs, secret masking, zero raw network, and AF_VSOCK :10421 SSRF proxy across all 3 VMs!
for idx in 1 2 3; do
  cid=$((cid_base + idx - 1))

  # 1. Write a file inside the isolated workroom via AF_VSOCK :10420
  w_out="$("$vmm" order-run --state-dir "$kvm_state" --run-id "vm-$idx-write" --vm-id "vm-$idx" --cid "$cid" \
    --tool write_file --path "/workspace/result-$idx.txt" --content "isolated-workroom-$idx-ok")"
  [[ "$(printf '%s' "$w_out" | json_field ok)" == "true" ]]

  # 2. Read back the written file via AF_VSOCK :10420
  r_out="$("$vmm" order-run --state-dir "$kvm_state" --run-id "vm-$idx-read" --vm-id "vm-$idx" --cid "$cid" \
    --tool read_file --path "/workspace/result-$idx.txt")"
  [[ "$(printf '%s' "$r_out" | json_field ok)" == "true" ]]
  printf '%s' "$r_out" | grep -q "isolated-workroom-$idx-ok"

  # 3. Commit inside the isolated workroom via AF_VSOCK :10420 and prove real git commit succeeded!
  c_out="$("$vmm" order-run --state-dir "$kvm_state" --run-id "vm-$idx-commit" --vm-id "vm-$idx" --cid "$cid" \
    --tool git_commit --path "/workspace" --message "commit from vm-$idx")"
  c_reply="$(printf '%s' "$c_out" | json_field reply_raw)"
  echo "  vm-$idx git_commit: $c_reply"
  [[ "$(printf '%s' "$c_out" | json_field ok)" == "true" ]]
  [[ "$(printf '%s' "$c_reply" | json_field ok)" == "true" ]]
  [[ "$(printf '%s' "$c_reply" | json_field exit_code)" == "0" ]]
  printf '%s' "$c_reply" | grep -q "commit from vm-$idx"

  # 4. Negative isolation checks inside the guest:
  #    - masked .env and .aws/credentials MUST NOT exist in /workspace
  #    - host $HOME and /var/lib/oa-signer MUST NOT exist/be readable
  #    - zero non-loopback network interfaces (-net none)
  iso_cmd="test ! -e /workspace/.env && test ! -e /workspace/.aws && test ! -e '$HOME' && test ! -e /var/lib/oa-signer && awk 'NR>2 && \$1 != \"lo:\" { exit 1 }' /proc/net/dev && echo ISOLATION_OK"
  iso_out="$("$vmm" order-run --state-dir "$kvm_state" --run-id "vm-$idx-iso" --vm-id "vm-$idx" --cid "$cid" \
    --tool exec --cmd "$iso_cmd")"
  iso_reply="$(printf '%s' "$iso_out" | json_field reply_raw)"
  echo "  vm-$idx isolation exec: $iso_reply"
  [[ "$(printf '%s' "$iso_reply" | json_field exit_code)" == "0" ]]
  printf '%s' "$iso_reply" | grep -q "ISOLATION_OK"

  # 5. Live guest -> host AF_VSOCK :10421 egress proxy SSRF blocking checks!
  for blocked in "127.0.0.1" "169.254.169.254" "10.0.0.1" "192.168.1.1" "[::1]" "[::ffff:127.0.0.1]" "evil.com"; do
    eg_out="$("$vmm" order-run --state-dir "$kvm_state" --run-id "vm-$idx-eg" --vm-id "vm-$idx" --cid "$cid" \
      --tool egress_check --host "$blocked" --port 80 --egress-port "$egress_port")"
    eg_reply="$(printf '%s' "$eg_out" | json_field reply_raw)"
    eg_code="$(printf '%s' "$eg_reply" | json_field status_code)"
    [[ "$eg_code" == "403" ]] || { echo "FAIL: vm-$idx egress to $blocked returned HTTP $eg_code ($eg_reply)" >&2; exit 1; }
  done
  echo "  vm-$idx AF_VSOCK :$egress_port egress proxy blocked all 7 SSRF/RFC1918/metadata/non-allowlisted probes (HTTP 403)"
done

# Clean teardown of all 3 concurrent KVM microVMs
for idx in 1 2 3; do
  stop_out="$("$vmm" stop-vm --state-dir "$kvm_state" --vm-id "vm-$idx")"
  echo "  STOPPED vm-$idx: $stop_out"
  [[ "$(printf '%s' "$stop_out" | json_field ok)" == "true" ]]
done

kill "$vsock_proxy_pid" 2>/dev/null || true
wait "$vsock_proxy_pid" 2>/dev/null || true

echo "ALL M4 VMM LOCAL + LIVE 3-CONCURRENT-KVM-MICROVM TESTS PASSED"
