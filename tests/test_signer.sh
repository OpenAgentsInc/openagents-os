#!/usr/bin/env bash
# Firm reason: 5 (thin end-to-end verification wrapper building and exercising compiled oa-signer and oa-signer-ctl binaries)
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
build_dir="${OA_SIGNER_BUILD_DIR:-$repo/build}"
signer="$build_dir/oa-signer"
ctl="$build_dir/oa-signer-ctl"

octal_mode() {
  if [[ "$(uname -s)" == Darwin ]]; then
    stat -f '%Lp' "$1"
  else
    stat -c '%a' "$1"
  fi
}

json_field() {
  python3 -c '
import json, sys
d = json.loads(sys.stdin.read())
v = d
for k in sys.argv[1].split("."):
    v = v[k]
if isinstance(v, (dict, list)):
    print(json.dumps(v, separators=(",", ":")))
elif isinstance(v, bool):
    print("true" if v else "false")
else:
    print(v)
' "$1"
}

tmp_dir="$(mktemp -d)"
daemon_pid=""
daemon2_pid=""
cleanup() {
  for p in "$daemon_pid" "$daemon2_pid"; do
    if [[ -n "$p" ]] && kill -0 "$p" 2>/dev/null; then
      kill "$p" 2>/dev/null || true
      wait "$p" 2>/dev/null || true
    fi
  done
  rm -rf "$tmp_dir"
}
trap cleanup EXIT

wait_for_sock() {
  local sock="$1"
  local pid="$2"
  for _ in $(seq 1 50); do
    if [[ -S "$sock" ]]; then return 0; fi
    if ! kill -0 "$pid" 2>/dev/null; then return 1; fi
    sleep 0.1
  done
  return 1
}

echo "==> [0/7] Building oa-signer and oa-signer-ctl"
OA_SIGNER_BUILD_DIR="$build_dir" "$repo/linux/signer/build.sh"

state_dir="$tmp_dir/vault"
sock="$tmp_dir/oa-signer.sock"

echo "==> [1/7] Checking fail-closed TPM startup guardrails"
if "$signer" --socket "$sock" --state-dir "$state_dir" --tpm-dev /nonexistent/tpmrm0 --require-tpm 2>/dev/null; then
  echo "FAIL: --require-tpm unexpectedly succeeded without a TPM device" >&2
  exit 1
fi
if "$signer" --socket "$sock" --state-dir "$state_dir" --tpm-dev /nonexistent/tpmrm0 2>/dev/null; then
  echo "FAIL: startup unexpectedly fell back to soft-seal without --test-soft-seal" >&2
  exit 1
fi
if "$signer" --socket "$sock" --state-dir "$state_dir" --require-tpm --test-soft-seal 2>/dev/null; then
  echo "FAIL: conflicting --require-tpm --test-soft-seal unexpectedly succeeded" >&2
  exit 1
fi
echo "PASS: fail-closed TPM startup guardrails enforced"

echo "==> [2/7] Starting oa-signer (--test-soft-seal) and verifying 0700/0600 vault isolation"
"$signer" --socket "$sock" --state-dir "$state_dir" --per-tx-cap 500 --daily-cap 2000 --test-soft-seal &
daemon_pid=$!
if ! wait_for_sock "$sock" "$daemon_pid"; then
  echo "FAIL: oa-signer did not bind socket in time" >&2
  exit 1
fi

dir_mode="$(octal_mode "$state_dir")"
key_mode="$(octal_mode "$state_dir/vault.key")"
ledger_mode="$(octal_mode "$state_dir/ledger.json")"
[[ "$dir_mode" == "700" ]] || { echo "FAIL: state_dir mode=$dir_mode (expected 700)" >&2; exit 1; }
[[ "$key_mode" == "600" ]] || { echo "FAIL: vault.key mode=$key_mode (expected 600)" >&2; exit 1; }
[[ "$ledger_mode" == "600" ]] || { echo "FAIL: ledger.json mode=$ledger_mode (expected 600)" >&2; exit 1; }

status_json="$("$ctl" --socket "$sock" --json status)"
echo "status: $status_json"
[[ "$(printf '%s' "$status_json" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$status_json" | json_field sealed)" == "true" ]]
[[ "$(printf '%s' "$status_json" | json_field backend)" == "test_soft_seal" ]]
[[ "$(printf '%s' "$status_json" | json_field current_epoch)" == "1" ]]
pubkey_1="$(printf '%s' "$status_json" | json_field pubkey)"
[[ "${#pubkey_1}" -eq 64 ]]

# Permission tamper test: stop daemon, chmod vault.key to 0644 -> startup MUST refuse!
kill "$daemon_pid"
wait "$daemon_pid" || true
daemon_pid=""

chmod 0644 "$state_dir/vault.key"
if "$signer" --socket "$sock" --state-dir "$state_dir" --per-tx-cap 500 --daily-cap 2000 --test-soft-seal 2>/dev/null; then
  echo "FAIL: oa-signer accepted world/group-readable 0644 vault.key!" >&2
  exit 1
fi
chmod 0600 "$state_dir/vault.key"

chmod 0755 "$state_dir"
if "$signer" --socket "$sock" --state-dir "$state_dir" --per-tx-cap 500 --daily-cap 2000 --test-soft-seal 2>/dev/null; then
  echo "FAIL: oa-signer accepted 0755 state directory!" >&2
  exit 1
fi
chmod 0700 "$state_dir"
echo "PASS: tampered 0644 vault.key and 0755 state_dir refused at startup"

# Restart cleanly and verify sealed key round-trips to identical pubkey
"$signer" --socket "$sock" --state-dir "$state_dir" --per-tx-cap 500 --daily-cap 2000 --test-soft-seal &
daemon_pid=$!
wait_for_sock "$sock" "$daemon_pid"
pubkey_json="$("$ctl" --socket "$sock" --json pubkey)"
pubkey_2="$(printf '%s' "$pubkey_json" | json_field pubkey)"
[[ "$pubkey_1" == "$pubkey_2" ]] || { echo "FAIL: vault key did not persist across restart" >&2; exit 1; }
echo "PASS: sealed vault unsealed cleanly across restart (pubkey=$pubkey_2)"

echo "==> [3/7] Signing real BIP-340 Nostr event (agent_vm kind 1) and verifying signature"
sign_json="$("$ctl" --socket "$sock" --json sign-nostr --domain agent_vm --kind 1 --content "hello from openagents-os signer test" --epoch 1)"
echo "sign_nostr(kind=1): $sign_json"
[[ "$(printf '%s' "$sign_json" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$sign_json" | json_field verdict)" == "allow" ]]
[[ "$(printf '%s' "$sign_json" | json_field pubkey)" == "$pubkey_1" ]]
sig_hex="$(printf '%s' "$sign_json" | json_field sig)"
[[ "${#sig_hex}" -eq 128 ]]
ev_json="$(printf '%s' "$sign_json" | json_field event)"

verify_json="$("$ctl" verify-nostr --event "$ev_json")"
echo "verify-nostr: $verify_json"
[[ "$(printf '%s' "$verify_json" | json_field verified)" == "true" ]]

# Negative check: tampering with signed event content MUST fail BIP-340 verification
tampered_ev="${ev_json/hello from openagents-os/tampered openagents-os}"
set +e
"$ctl" verify-nostr --event "$tampered_ev" >/dev/null
tamper_rc=$?
set -e
[[ "$tamper_rc" -eq 2 ]] || { echo "FAIL: tampered Nostr event unexpectedly verified (rc=$tamper_rc)" >&2; exit 1; }

# Also verify allowed pylon_vm compute kind (5050)
pylon_json="$("$ctl" --socket "$sock" --json sign-nostr --domain pylon_vm --kind 5050 --content "dvm job" --epoch 1)"
[[ "$(printf '%s' "$pylon_json" | json_field ok)" == "true" ]]
echo "PASS: real BIP-340 signature produced and cryptographically verified"

echo "==> [4/7] Checking disallowed Nostr event kinds are REFUSED by #authority policy"
for bad_kind in 0 3 26 13194 23194 23195; do
  set +e
  refused="$("$ctl" --socket "$sock" --json sign-nostr --domain agent_vm --kind "$bad_kind" --content "forbidden" --epoch 1)"
  rc=$?
  set -e
  [[ "$rc" -eq 2 ]] || { echo "FAIL: agent_vm kind $bad_kind was not refused (rc=$rc out=$refused)" >&2; exit 1; }
  [[ "$(printf '%s' "$refused" | json_field verdict)" == "deny" ]]
done
set +e
untrusted_out="$("$ctl" --socket "$sock" --json sign-nostr --domain untrusted_app --kind 1 --content "nope" --epoch 1)"
untrusted_rc=$?
set -e
[[ "$untrusted_rc" -eq 2 ]]
[[ "$(printf '%s' "$untrusted_out" | json_field verdict)" == "deny" ]]
echo "PASS: disallowed kinds (0, 3, 26, 13194, 23194, 23195) and untrusted_app refused"

echo "==> [5/7] Checking USD-credit spend caps, human-approval escalation, host approve, and token TTL cap"
spend_ok="$("$ctl" --socket "$sock" --json spend --domain agent_vm --amount-cents 300 --epoch 1 --memo "api call")"
echo "spend(300c): $spend_ok"
[[ "$(printf '%s' "$spend_ok" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$spend_ok" | json_field spent_today_cents)" == "300" ]]

set +e
spend_esc="$("$ctl" --socket "$sock" --json spend --domain agent_vm --amount-cents 750 --epoch 1 --memo "large batch")"
esc_rc=$?
set -e
echo "spend(750c): $spend_esc"
[[ "$esc_rc" -eq 3 ]] || { echo "FAIL: expected exit 3 for require_human_approval, got $esc_rc" >&2; exit 1; }
[[ "$(printf '%s' "$spend_esc" | json_field verdict)" == "require_human_approval" ]]
approval_id="$(printf '%s' "$spend_esc" | json_field approval_id)"
[[ -n "$approval_id" ]]

approve_out="$("$ctl" --socket "$sock" --json approve "$approval_id")"
echo "approve($approval_id): $approve_out"
[[ "$(printf '%s' "$approve_out" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$approve_out" | json_field spent_today_cents)" == "1050" ]]
[[ "$(printf '%s' "$approve_out" | json_field remaining_daily_cents)" == "950" ]]

# Replay of same approval ID must be refused
set +e
replay_out="$("$ctl" --socket "$sock" --json approve "$approval_id")"
replay_rc=$?
set -e
[[ "$replay_rc" -eq 2 ]]
[[ "$(printf '%s' "$replay_out" | json_field verdict)" == "deny" ]]

# Exceeding daily cap (1050 + 1000 > 2000) must be denied outright
set +e
over_daily="$("$ctl" --socket "$sock" --json spend --domain agent_vm --amount-cents 1000 --epoch 1)"
over_rc=$?
set -e
[[ "$over_rc" -eq 2 ]]
[[ "$(printf '%s' "$over_daily" | json_field verdict)" == "deny" ]]

# Token minting caps agent_vm TTL to <= 600s
tok_out="$("$ctl" --socket "$sock" --json mint-token --domain agent_vm --scope "nostr:post" --ttl 9999 --epoch 1)"
echo "mint-token(9999s->600s): $tok_out"
[[ "$(printf '%s' "$tok_out" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$tok_out" | json_field granted_ttl_s)" == "600" ]]
echo "PASS: spend caps, approval escalation, host approval, replay refusal, and TTL cap verified"

echo "==> [6/7] Checking revoke-epoch immediately invalidates old epoch across all operations"
rev_out="$("$ctl" --socket "$sock" --json revoke-epoch)"
echo "revoke-epoch: $rev_out"
[[ "$(printf '%s' "$rev_out" | json_field ok)" == "true" ]]
[[ "$(printf '%s' "$rev_out" | json_field current_epoch)" == "2" ]]

set +e
stale_sign="$("$ctl" --socket "$sock" --json sign-nostr --domain agent_vm --kind 1 --content "stale" --epoch 1)"
rc1=$?
stale_spend="$("$ctl" --socket "$sock" --json spend --domain agent_vm --amount-cents 50 --epoch 1)"
rc2=$?
stale_tok="$("$ctl" --socket "$sock" --json mint-token --domain agent_vm --scope "read" --ttl 60 --epoch 1)"
rc3=$?
set -e
[[ "$rc1" -eq 2 && "$rc2" -eq 2 && "$rc3" -eq 2 ]]
[[ "$(printf '%s' "$stale_sign" | json_field reason)" == "stale_epoch" ]]
[[ "$(printf '%s' "$stale_spend" | json_field reason)" == "stale_epoch" ]]
[[ "$(printf '%s' "$stale_tok" | json_field reason)" == "stale_epoch" ]]

fresh_sign="$("$ctl" --socket "$sock" --json sign-nostr --domain agent_vm --kind 1 --content "fresh epoch 2" --epoch 2)"
[[ "$(printf '%s' "$fresh_sign" | json_field ok)" == "true" ]]

# Verify monotonic epoch=2 and spent_today_cents=1050 persist cleanly across daemon restart
kill "$daemon_pid"
wait "$daemon_pid" || true
daemon_pid=""
"$signer" --socket "$sock" --state-dir "$state_dir" --per-tx-cap 500 --daily-cap 2000 --test-soft-seal &
daemon_pid=$!
wait_for_sock "$sock" "$daemon_pid"
persisted_status="$("$ctl" --socket "$sock" --json status)"
[[ "$(printf '%s' "$persisted_status" | json_field current_epoch)" == "2" ]]
[[ "$(printf '%s' "$persisted_status" | json_field spent_today_cents)" == "1050" ]]
echo "PASS: instant epoch revocation refused epoch 1, admitted epoch 2, and persisted ledger across restart"

echo "==> [7/7] Checking SO_PEERCRED / getpeereid host-UID enforcement on admin ops"
sock2="$tmp_dir/oa-signer-uid.sock"
state2="$tmp_dir/vault-uid"
other_uid=65534
if [[ "$(id -u)" == "$other_uid" ]]; then other_uid=65533; fi
"$signer" --socket "$sock2" --state-dir "$state2" --host-uid "$other_uid" --test-soft-seal &
daemon2_pid=$!
wait_for_sock "$sock2" "$daemon2_pid"

set +e
nonhost_rev="$("$ctl" --socket "$sock2" --json revoke-epoch)"
nh_rc1=$?
nonhost_sess="$("$ctl" --socket "$sock2" --json sign-nostr --domain host_session --kind 0 --content "impersonate" --epoch 1)"
nh_rc2=$?
set -e
[[ "$nh_rc1" -eq 2 && "$nh_rc2" -eq 2 ]]
[[ "$(printf '%s' "$nonhost_rev" | json_field reason)" == "host_uid_required" ]]
[[ "$(printf '%s' "$nonhost_sess" | json_field reason)" == "host_uid_required" ]]
echo "PASS: non-host UID refused for revoke-epoch and host_session impersonation"

echo "ALL SIGNER E2E SECURITY CHECKS PASSED"
