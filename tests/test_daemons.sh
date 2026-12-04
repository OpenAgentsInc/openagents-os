#!/usr/bin/env bash
# Firm reason: 5 (end-to-end test harness invoking compiled Coax daemons against synthetic sysfs, stub nvidia-smi, and transactional update trees)
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
build_dir="$repo/build"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

assert_eq() {
  local got="$1" want="$2" msg="$3"
  if [[ "$got" != "$want" ]]; then
    fail "$msg (got='$got', want='$want')"
  fi
}

assert_contains() {
  local haystack="$1" needle="$2" msg="$3"
  if [[ "$haystack" != *"$needle"* ]]; then
    fail "$msg (missing '$needle' in output: $haystack)"
  fi
}

cd "$repo"

echo "==> 1. Policy & daemon Coax check/test/mutate"
"$coax" check core/policy/update-policy.coax
"$coax" test core/policy/update-policy.coax
"$coax" mutate core/policy/update-policy.coax
for src in linux/daemons/oa-cpu-limits.coax linux/daemons/oa-gpu-limits.coax linux/daemons/oa-update.coax; do
  "$coax" check "$src"
  "$coax" test "$src"
done

echo "==> 2. Build all three native daemons"
"$repo/linux/daemons/build.sh"

cpu_bin="$build_dir/oa-cpu-limits"
gpu_bin="$build_dir/oa-gpu-limits"
upd_bin="$build_dir/oa-update"
[[ -x "$cpu_bin" && -x "$gpu_bin" && -x "$upd_bin" ]] || fail "missing built daemon binary"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# ---------------------------------------------------------------------------
# 3. oa-cpu-limits: synthetic sysfs tree (dry-run + real write)
# ---------------------------------------------------------------------------
echo "==> 3. Testing oa-cpu-limits"
sys="$tmp/sys"
mkdir -p \
  "$sys/class/powercap/intel-rapl:0" \
  "$sys/class/powercap/intel-rapl:0:1" \
  "$sys/class/powercap/intel-rapl-mmio:0" \
  "$sys/devices/system/cpu/intel_pstate"

printf 'package-0\n' > "$sys/class/powercap/intel-rapl:0/name"
printf '253000000\n' > "$sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw"
printf '253000000\n' > "$sys/class/powercap/intel-rapl:0/constraint_1_power_limit_uw"
printf '300000000\n' > "$sys/class/powercap/intel-rapl:0/constraint_2_power_limit_uw"

printf 'core\n' > "$sys/class/powercap/intel-rapl:0:1/name"
printf '999000000\n' > "$sys/class/powercap/intel-rapl:0:1/constraint_0_power_limit_uw"
printf '999000000\n' > "$sys/class/powercap/intel-rapl:0:1/constraint_1_power_limit_uw"

printf 'package-0-mmio\n' > "$sys/class/powercap/intel-rapl-mmio:0/name"
printf '888000000\n' > "$sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw"

printf '100\n' > "$sys/devices/system/cpu/intel_pstate/max_perf_pct"

# Dry-run must report targets and write nothing
out="$("$cpu_bin" --sysfs "$sys" --dry-run)"
assert_contains "$out" "would write 125000000 to $sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw (now 253000000)" "cpu dry-run constraint 0"
assert_contains "$out" "would write 125000000 to $sys/class/powercap/intel-rapl:0/constraint_1_power_limit_uw (now 253000000)" "cpu dry-run constraint 1"
assert_contains "$out" "would write 88 to $sys/devices/system/cpu/intel_pstate/max_perf_pct (now 100)" "cpu dry-run pstate"
assert_contains "$out" "applied to 2 constraint(s) (dry run)" "cpu dry-run summary"
assert_eq "$(cat "$sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw")" "253000000" "dry-run must not modify c0"
assert_eq "$(cat "$sys/class/powercap/intel-rapl:0/constraint_1_power_limit_uw")" "253000000" "dry-run must not modify c1"
assert_eq "$(cat "$sys/devices/system/cpu/intel_pstate/max_perf_pct")" "100" "dry-run must not modify max_perf_pct"

# Real write touches only package constraint_0, constraint_1, and max_perf_pct
out="$("$cpu_bin" --sysfs "$sys")"
assert_contains "$out" "power ceiling 125 W applied to 2 constraint(s)" "cpu apply summary"
assert_contains "$out" "max_perf_pct set to 88" "cpu apply pstate"
assert_eq "$(cat "$sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw")" "125000000" "c0 written"
assert_eq "$(cat "$sys/class/powercap/intel-rapl:0/constraint_1_power_limit_uw")" "125000000" "c1 written"
assert_eq "$(cat "$sys/class/powercap/intel-rapl:0/constraint_2_power_limit_uw")" "300000000" "c2 must stay untouched"
assert_eq "$(cat "$sys/class/powercap/intel-rapl:0:1/constraint_0_power_limit_uw")" "999000000" "subzone c0 must stay untouched"
assert_eq "$(cat "$sys/class/powercap/intel-rapl:0:1/constraint_1_power_limit_uw")" "999000000" "subzone c1 must stay untouched"
assert_eq "$(cat "$sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw")" "888000000" "mmio must stay untouched"
assert_eq "$(cat "$sys/devices/system/cpu/intel_pstate/max_perf_pct")" "88" "max_perf_pct written"
echo "  PASS: oa-cpu-limits dry-run & write isolation"

# ---------------------------------------------------------------------------
# 4. oa-gpu-limits: stub nvidia-smi (interactive, serving, below-min, malformed)
# ---------------------------------------------------------------------------
echo "==> 4. Testing oa-gpu-limits"
smi="$tmp/stub-nvidia-smi"
smi_log="$tmp/smi.log"
smi_row="$tmp/smi.row"
serving_file="$tmp/serving"

cat > "$smi" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "$*" >> "$STUB_SMI_LOG"
for arg in "$@"; do
  case "$arg" in
    --query-gpu=*)
      cat "$STUB_SMI_ROW"
      exit 0
      ;;
    -pl=*)
      exit 0
      ;;
  esac
done
exit 0
EOF
chmod +x "$smi"

export STUB_SMI_LOG="$smi_log"
export STUB_SMI_ROW="$smi_row"

# 4a. Interactive (320 W) from current 250 W: dry-run then apply
printf '250.00, 320.00, 150.00, 350.00\n' > "$smi_row"
: > "$smi_log"
out="$("$gpu_bin" --smi "$smi" --serving-file "$serving_file" --dry-run)"
assert_contains "$out" "GPU power limit 320 W (mode interactive" "gpu interactive dry-run"
assert_contains "$out" "dry run" "gpu interactive dry-run tag"
if grep -q -- '-pl=' "$smi_log"; then fail "dry-run must never invoke -pl="; fi

: > "$smi_log"
out="$("$gpu_bin" --smi "$smi" --serving 0)"
assert_contains "$out" "GPU power limit 320 W applied (mode interactive" "gpu interactive apply"
grep -q -- '-i=0 -pl=320' "$smi_log" || fail "expected -i=0 -pl=320 call"

# 4b. Serving (224 W) via --serving 1 and via --serving-file
: > "$smi_log"
out="$("$gpu_bin" --smi "$smi" --serving 1)"
assert_contains "$out" "GPU power limit 224 W applied (mode serving" "gpu serving flag apply"
grep -q -- '-i=0 -pl=224' "$smi_log" || fail "expected -i=0 -pl=224 call"

printf '1\n' > "$serving_file"
: > "$smi_log"
out="$("$gpu_bin" --smi "$smi" --serving-file "$serving_file" --dry-run)"
assert_contains "$out" "GPU power limit 224 W (mode serving" "gpu serving-file dry-run"
if grep -q -- '-pl=' "$smi_log"; then fail "serving-file dry-run must never invoke -pl="; fi

# 4c. Below-min refusal (200 * 70% = 140 < min 150 -> 0, no -pl call)
printf '200.00, 200.00, 150.00, 350.00\n' > "$smi_row"
: > "$smi_log"
out="$("$gpu_bin" --smi "$smi" --serving 1)"
assert_contains "$out" "refusing: computed GPU power limit is 0 W" "gpu below-min refusal"
if grep -q -- '-pl=' "$smi_log"; then fail "below-min refusal must never invoke -pl="; fi

# 4d. Malformed telemetry refusal (via stub nvidia-smi AND --read-file)
printf '[N/A], 320.00, 150.00, 350.00\n' > "$smi_row"
: > "$smi_log"
out="$("$gpu_bin" --smi "$smi" --serving 0)"
assert_contains "$out" "refusing: malformed GPU telemetry" "gpu malformed smi refusal"
if grep -q -- '-pl=' "$smi_log"; then fail "malformed telemetry must never invoke -pl="; fi

bad_tel="$tmp/bad-telemetry.csv"
printf 'corrupt, garbage\n' > "$bad_tel"
: > "$smi_log"
out="$("$gpu_bin" --smi "$smi" --read-file "$bad_tel" --serving 0)"
assert_contains "$out" "refusing: malformed GPU telemetry" "gpu malformed read-file refusal"
if [[ -s "$smi_log" ]]; then fail "--read-file refusal must not invoke nvidia-smi at all"; fi
echo "  PASS: oa-gpu-limits interactive, serving, below-min & malformed refusals"

# ---------------------------------------------------------------------------
# 5. oa-update: all 6 scenarios + bounded pruning with pinned build
# ---------------------------------------------------------------------------
echo "==> 5. Testing oa-update (6 scenarios + bounded pruning)"
up_state="$tmp/update-state"
mkdir -p "$up_state"

# Stub df scripts: 80 GiB free (admit) and 39 GiB free (refuse < 40 GiB)
df_ok="$tmp/df-ok"
cat > "$df_ok" <<'EOF'
#!/usr/bin/env bash
printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\n'
printf '/dev/mock 200000000 116113920 83886080 58%% /\n'
EOF
chmod +x "$df_ok"

df_low="$tmp/df-low"
cat > "$df_low" <<'EOF'
#!/usr/bin/env bash
printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\n'
printf '/dev/mock 200000000 159105536 40894464 80%% /\n'
EOF
chmod +x "$df_low"

make_prog() {
  local path="$1" version="$2" trial_rc="$3" after_rc="$4"
  cat > "$path" <<EOF
#!/usr/bin/env bash
set -euo pipefail
case "\${1:-version}" in
  --trial)
    [[ -z "\${TRIAL_SENTINEL:-}" ]] || printf '%s\n' "$version" >> "\$TRIAL_SENTINEL"
    exit $trial_rc
    ;;
  --after)
    [[ -z "\${AFTER_SENTINEL:-}" ]] || printf '%s\n' "$version" >> "\$AFTER_SENTINEL"
    exit $after_rc
    ;;
  *)
    printf '%s\n' "$version"
    ;;
esac
EOF
  chmod +x "$path"
}

cat > "$up_state/programs" <<'EOF'
# Multi-program transactional manifest
program app-a copy app-a
trial app-a --trial
after app-a --after
program app-b copy app-b
trial app-b --trial
after app-b --after
EOF

# Scenario 1: Clean install & atomic switch (commit-v1)
cand_v1="$tmp/cand-v1"
mkdir -p "$cand_v1"
make_prog "$cand_v1/app-a" "v1-a" 0 0
make_prog "$cand_v1/app-b" "v1-b" 0 0

out="$("$upd_bin" --state "$up_state" --commit commit-v1 --candidate "$cand_v1" --df "$df_ok" --keep 2)"
assert_contains "$out" "Update committed: commit-v1 (2 program(s) active)." "scenario 1 commit msg"
assert_eq "$(cat "$up_state/installed")" "commit-v1" "scenario 1 installed"
assert_eq "$("$up_state/bin/app-a")" "v1-a" "scenario 1 live app-a"
assert_eq "$("$up_state/bin/app-b")" "v1-b" "scenario 1 live app-b"
echo "  PASS: scenario 1 (clean install & switch)"

# Scenario 2: Lock contention skip (real concurrent oa-update holding flock)
lock_manifest="$tmp/lock-manifest"
lock_held="$tmp/lock-held"
lock_release="$tmp/lock-release"
cand_lock="$tmp/cand-lock"
mkdir -p "$cand_lock"
make_prog "$cand_lock/app-a" "v-lock-a" 0 0
cat > "$cand_lock/app-b" <<EOF
#!/usr/bin/env bash
set -euo pipefail
if [[ "\${1:-}" == "--trial" ]]; then
  touch "$lock_held"
  i=0
  while [[ ! -f "$lock_release" && \$i -lt 100 ]]; do
    sleep 0.05
    i=\$((i + 1))
  done
  exit 0
fi
printf 'v-lock-b\n'
EOF
chmod +x "$cand_lock/app-b"
cp "$up_state/programs" "$lock_manifest"

# Use a separate state dir so lock-holder doesn't disturb commit-v1 for subsequent scenarios
lock_state="$tmp/lock-state"
mkdir -p "$lock_state"
cp "$up_state/programs" "$lock_state/programs"

"$upd_bin" --state "$lock_state" --commit commit-holder --candidate "$cand_lock" --df "$df_ok" > "$tmp/holder.out" 2>&1 &
holder_pid=$!

waited=0
while [[ ! -f "$lock_held" && $waited -lt 60 ]]; do
  sleep 0.05
  waited=$((waited + 1))
done
[[ -f "$lock_held" ]] || { kill "$holder_pid" 2>/dev/null || true; fail "scenario 2 holder did not acquire lock"; }

out="$("$upd_bin" --state "$lock_state" --commit commit-contended --candidate "$cand_v1" --df "$df_ok")"
assert_contains "$out" "Another update holds the lock" "scenario 2 lock skip msg"
touch "$lock_release"
wait "$holder_pid" || fail "scenario 2 holder exited non-zero"
assert_eq "$(cat "$lock_state/installed")" "commit-holder" "scenario 2 holder committed"
[[ ! -d "$lock_state/versions/commit-contended" ]] || fail "scenario 2 contended commit must not stage"
echo "  PASS: scenario 2 (lock contention skip)"

# Scenario 3: Low-disk refusal (< 40 GiB)
cand_v2="$tmp/cand-v2"
mkdir -p "$cand_v2"
make_prog "$cand_v2/app-a" "v2-a" 0 0
make_prog "$cand_v2/app-b" "v2-b" 0 0

set +e
out="$("$upd_bin" --state "$up_state" --commit commit-lowdisk --candidate "$cand_v2" --df "$df_low" 2>&1)"
rc=$?
set -e
assert_eq "$rc" "1" "scenario 3 low-disk exit status"
assert_contains "$out" "Refusing update: only 39 GiB free" "scenario 3 low-disk refusal msg"
assert_eq "$(cat "$up_state/installed")" "commit-v1" "scenario 3 installed unchanged"
[[ ! -d "$up_state/versions/commit-lowdisk" ]] || fail "scenario 3 must not stage on low disk"
echo "  PASS: scenario 3 (low-disk refusal < 40 GiB)"

# Scenario 4: Already-installed skip
sentinel="$tmp/already-sentinel"
out="$(TRIAL_SENTINEL="$sentinel" "$upd_bin" --state "$up_state" --commit commit-v1 --candidate "$cand_v1" --df "$df_ok")"
assert_contains "$out" "Commit commit-v1 is already installed. Skipping." "scenario 4 skip msg"
[[ ! -e "$sentinel" ]] || fail "scenario 4 must not re-run trial for already-installed commit"
echo "  PASS: scenario 4 (already-installed skip)"

# Scenario 5: Pre-switch trial failure (app-a passes, app-b fails -> no switch, rejected ledger)
cand_bad_trial="$tmp/cand-bad-trial"
mkdir -p "$cand_bad_trial"
make_prog "$cand_bad_trial/app-a" "bad-trial-a" 0 0
make_prog "$cand_bad_trial/app-b" "bad-trial-b" 1 0

set +e
out="$("$upd_bin" --state "$up_state" --commit commit-bad-trial --candidate "$cand_bad_trial" --df "$df_ok" 2>&1)"
rc=$?
set -e
assert_eq "$rc" "1" "scenario 5 trial failure exit status"
assert_contains "$out" "Pre-switch trial failed for commit-bad-trial; no programs switched; rejected commit." "scenario 5 rejection msg"
assert_eq "$(cat "$up_state/installed")" "commit-v1" "scenario 5 installed stays v1"
assert_eq "$("$up_state/bin/app-a")" "v1-a" "scenario 5 app-a untouched"
assert_eq "$("$up_state/bin/app-b")" "v1-b" "scenario 5 app-b untouched"
grep -qx "commit-bad-trial" "$up_state/rejected" || fail "scenario 5 commit-bad-trial missing from rejected ledger"

# Re-running the rejected commit skips cleanly
out="$("$upd_bin" --state "$up_state" --commit commit-bad-trial --candidate "$cand_bad_trial" --df "$df_ok")"
assert_contains "$out" "Commit commit-bad-trial is in the rejected ledger. Skipping." "scenario 5 re-run skip"
echo "  PASS: scenario 5 (pre-switch trial failure & rejected ledger)"

# Scenario 6: Post-switch check failure (both pass trial, both switch, app-b fails post-switch -> atomic rollback + rejected)
cand_bad_after="$tmp/cand-bad-after"
mkdir -p "$cand_bad_after"
make_prog "$cand_bad_after/app-a" "bad-after-a" 0 0
make_prog "$cand_bad_after/app-b" "bad-after-b" 0 1

after_log="$tmp/after-observed.log"
set +e
out="$(AFTER_SENTINEL="$after_log" "$upd_bin" --state "$up_state" --commit commit-bad-after --candidate "$cand_bad_after" --df "$df_ok" 2>&1)"
rc=$?
set -e
assert_eq "$rc" "1" "scenario 6 post-switch failure exit status"
assert_contains "$out" "Post-switch check failed for commit-bad-after; rolled back all 2 program(s) to commit-v1 and rejected commit." "scenario 6 rollback msg"
grep -qx "bad-after-a" "$after_log" || fail "scenario 6 app-a should have run post-switch check against switched binary"
assert_eq "$(cat "$up_state/installed")" "commit-v1" "scenario 6 installed rolled back to v1"
assert_eq "$("$up_state/bin/app-a")" "v1-a" "scenario 6 live app-a rolled back to v1"
assert_eq "$("$up_state/bin/app-b")" "v1-b" "scenario 6 live app-b rolled back to v1"
grep -qx "commit-bad-trial" "$up_state/rejected" || fail "scenario 6 prior rejected commit must persist in ledger"
grep -qx "commit-bad-after" "$up_state/rejected" || fail "scenario 6 commit-bad-after missing from rejected ledger"

# Re-running the rolled-back rejected commit skips cleanly
out="$("$upd_bin" --state "$up_state" --commit commit-bad-after --candidate "$cand_bad_after" --df "$df_ok")"
assert_contains "$out" "Commit commit-bad-after is in the rejected ledger. Skipping." "scenario 6 re-run skip"
echo "  PASS: scenario 6 (post-switch check failure atomic rollback & rejection)"

# Bonus: Bounded pruning keeps newest N generations + pinned build
printf 'commit-v1\n' > "$up_state/pinned"
sleep 0.05
"$upd_bin" --state "$up_state" --commit commit-v2 --candidate "$cand_v2" --df "$df_ok" --keep 2 >/dev/null
sleep 0.05
cand_v3="$tmp/cand-v3"; mkdir -p "$cand_v3"
make_prog "$cand_v3/app-a" "v3-a" 0 0; make_prog "$cand_v3/app-b" "v3-b" 0 0
"$upd_bin" --state "$up_state" --commit commit-v3 --candidate "$cand_v3" --df "$df_ok" --keep 2 >/dev/null
sleep 0.05
cand_v4="$tmp/cand-v4"; mkdir -p "$cand_v4"
make_prog "$cand_v4/app-a" "v4-a" 0 0; make_prog "$cand_v4/app-b" "v4-b" 0 0
"$upd_bin" --state "$up_state" --commit commit-v4 --candidate "$cand_v4" --df "$df_ok" --keep 2 >/dev/null

[[ -d "$up_state/versions/commit-v1" ]] || fail "pruning must preserve pinned commit-v1"
[[ ! -d "$up_state/versions/commit-v2" ]] || fail "pruning should remove unpinned older commit-v2"
[[ -d "$up_state/versions/commit-v3" ]] || fail "pruning must preserve keep=2 commit-v3"
[[ -d "$up_state/versions/commit-v4" ]] || fail "pruning must preserve active commit-v4"
assert_eq "$("$up_state/bin/app-a")" "v4-a" "live app-a is v4"
assert_eq "$("$up_state/bin/app-b")" "v4-b" "live app-b is v4"
echo "  PASS: bounded pruning preserves newest N + pinned builds"

echo "ALL DAEMON E2E TESTS PASSED"
