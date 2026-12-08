#!/usr/bin/env bash
# Firm reason: 5 (end-to-end M6 Coax BPF verification harness running #authority mutation gates, coax c --bpf ELF64-BPF checks, negative E0708-E0713 checks, and isolated root Linux 6.18+ KVM BPF verifier + 28-thread 16.6ms sched_ext pacing + -EPERM LSM enforcement tests)
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

tmp_dir="$(mktemp -d)"
qemu_pid=""
cleanup() {
  if [[ -n "$qemu_pid" ]] && kill -0 "$qemu_pid" 2>/dev/null; then
    kill "$qemu_pid" 2>/dev/null || true
    wait "$qemu_pid" 2>/dev/null || true
  fi
  rm -rf "$tmp_dir"
}
trap cleanup EXIT

find_llvm_tool() {
  local name="$1"
  if [[ -x "/opt/homebrew/opt/llvm/bin/$name" ]]; then
    echo "/opt/homebrew/opt/llvm/bin/$name"
    return 0
  fi
  if command -v "$name" >/dev/null 2>&1; then
    command -v "$name"
    return 0
  fi
  local nix_tool
  nix_tool="$(ls -1 /nix/store/*-llvm-*/bin/"$name" 2>/dev/null | head -n 1 || true)"
  if [[ -n "$nix_tool" && -x "$nix_tool" ]]; then
    echo "$nix_tool"
    return 0
  fi
  echo ""
}

objdump_bin="$(find_llvm_tool llvm-objdump)"
nm_bin="$(find_llvm_tool llvm-nm)"

cd "$repo"

echo "==> [1/6] Running repository ./scripts/check.sh (includes 0-surviving-mutant gates for sched-ext-policy.coax and lsm-policy.coax)"
./scripts/check.sh

echo "==> [2/6] Verifying coax check --bpf + coax c --bpf + Clang -target bpf compilation"
"$coax" check core/policy/sched-ext-policy.coax --bpf >/dev/null 2>&1
"$coax" check core/policy/lsm-policy.coax --bpf >/dev/null 2>&1
"$coax" check linux/bpf/oa-sched-ext.coax --bpf >/dev/null 2>&1
"$coax" check linux/bpf/oa-lsm.coax --bpf >/dev/null 2>&1

build_dir="${OA_BPF_BUILD_DIR:-$tmp_dir/bpf-build}"
OA_BPF_BUILD_DIR="$build_dir" "$repo/linux/bpf/build.sh"

echo "==> [3/6] Inspecting standalone Coax --bpf ELF64-BPF objects, sections, BTF, and undefined symbols"
if [[ -n "$objdump_bin" && -n "$nm_bin" ]]; then
  sched_hdrs="$("$objdump_bin" -h "$build_dir/oa_sched_ext_coax.bpf.o")"
  printf '%s\n' "$sched_hdrs" | grep -q "elf64-bpf"
  printf '%s\n' "$sched_hdrs" | grep -q "struct_ops/oa_select_cpu"
  printf '%s\n' "$sched_hdrs" | grep -q "struct_ops/oa_enqueue"
  printf '%s\n' "$sched_hdrs" | grep -q "struct_ops/oa_dispatch"
  printf '%s\n' "$sched_hdrs" | grep -q "struct_ops/oa_exit"
  printf '%s\n' "$sched_hdrs" | grep -q "\.BTF"
  printf '%s\n' "$sched_hdrs" | grep -q "license"

  lsm_hdrs="$("$objdump_bin" -h "$build_dir/oa_lsm_coax.bpf.o")"
  printf '%s\n' "$lsm_hdrs" | grep -q "elf64-bpf"
  printf '%s\n' "$lsm_hdrs" | grep -q "lsm/file_open"
  printf '%s\n' "$lsm_hdrs" | grep -q "lsm/bprm_check_security"
  printf '%s\n' "$lsm_hdrs" | grep -q "lsm/socket_connect"
  printf '%s\n' "$lsm_hdrs" | grep -q "lsm/ptrace_access_check"
  printf '%s\n' "$lsm_hdrs" | grep -q "\.BTF"
  printf '%s\n' "$lsm_hdrs" | grep -q "license"

  lsm_undef="$("$nm_bin" -u "$build_dir/oa_lsm_coax.bpf.o" | tr -d '[:space:]')"
  if [[ -n "$lsm_undef" ]]; then
    echo "FAIL: oa_lsm_coax.bpf.o has unexpected undefined symbols: $lsm_undef" >&2
    exit 1
  fi
  echo "PASS: standalone Coax --bpf ELF64-BPF sections, BTF, and zero-undef invariants verified"
fi

echo "==> [4/6] Verifying host.coax -> oa-lsm policy map generator"
"$coax" check linux/bpf/gen_lsm_policy.coax
"$coax" test linux/bpf/gen_lsm_policy.coax
grep -q "^schema openagents.os.bpf-lsm-policy.v1$" "$build_dir/lsm-policy.kv"
grep -q "^domain 0 host_session 511$" "$build_dir/lsm-policy.kv"
grep -q "^domain 1 agent_helper 479$" "$build_dir/lsm-policy.kv"
grep -q "^domain 4 untrusted_app 324$" "$build_dir/lsm-policy.kv"
grep -q "^domain 5 psionic_conf 308$" "$build_dir/lsm-policy.kv"
echo "PASS: host.coax -> oa-lsm policy table verified"

echo "==> [5/6] Verifying negative coax c --bpf verifier rejections (E0708..E0713)"
expect_bpf_refuse() {
  local name="$1"
  local code="$2"
  local src="$3"
  local f="$tmp_dir/$name.coax"
  printf '%s\n' "$src" > "$f"
  local out
  if out="$("$coax" c "$f" --bpf 2>&1)"; then
    echo "FAIL: $name unexpectedly passed --bpf (expected $code)" >&2
    exit 1
  fi
  if ! printf '%s' "$out" | grep -q "error\[$code\]"; then
    echo "FAIL: $name expected $code, got: $out" >&2
    exit 1
  fi
}

expect_bpf_refuse bad_float E0708 'hook :: (x: f64) -> s32 #bpf_sec("lsm/f") #effects(reads) { _ = x; return 0; }'
expect_bpf_refuse bad_rec E0709 'rec :: (n: s32) -> s32 #effects(traps) { if n <= 0 { return 0; } return rec(n - 1); }
hook :: (n: s32) -> s32 #bpf_sec("lsm/r") #effects(traps) { return rec(n); }'
expect_bpf_refuse bad_while E0710 'hook :: (n: s32) -> s32 #bpf_sec("lsm/w") #effects(traps) { x := n; while x > 0 { x -= 1; } return x; }'
expect_bpf_refuse bad_str E0711 'hook :: () -> s32 #bpf_sec("lsm/s") #effects(reads) { s := "nope"; return cast,trunc(s32) s.count; }'
expect_bpf_refuse bad_stack E0712 'hook :: () -> s32 #bpf_sec("lsm/k") #effects(reads, traps) { big: [600] u8; return cast(s32) big[0]; }'
expect_bpf_refuse bad_fx E0713 'hook :: () -> s32 #bpf_sec("lsm/x") #effects(all) { return 0; }'
echo "PASS: all E0708..E0713 negative BPF verifier rejections confirmed"

echo "==> [6/6] Live isolated Linux 6.18+ KVM root BPF verifier, 28-thread 16.6ms pacing, and -EPERM LSM enforcement"
if [[ "$(uname -s)" != Linux ]] || [[ ! -r /dev/kvm ]] || [[ ! -w /dev/kvm ]]; then
  echo "SKIPPED on $(uname -s) (requires Linux host with /dev/kvm for isolated root KVM BPF verifier test)"
  echo "ALL LOCAL M6 BPF GATES PASSED"
  exit 0
fi

kernel_img="${OA_KERNEL:-/run/current-system/kernel}"
if [[ ! -r "$kernel_img" ]]; then
  echo "FAIL: Linux kernel image not readable at $kernel_img" >&2
  exit 1
fi

qemu_bin="${OA_QEMU:-$(command -v qemu-system-x86_64 || ls -1 /nix/store/*-qemu-*/bin/qemu-system-x86_64 2>/dev/null | head -n 1 || true)}"
if [[ -z "$qemu_bin" || ! -x "$qemu_bin" ]]; then
  echo "FAIL: qemu-system-x86_64 not found on Linux KVM host" >&2
  exit 1
fi

initrd_img="$tmp_dir/oa-bpf-test-initramfs.cpio.gz"
OA_BPF_BUILD_DIR="$build_dir" "$repo/linux/bpf/build_bpf_test_initramfs.sh" "$initrd_img"

smp_cpus="${OA_BPF_VM_SMP:-$(nproc)}"
vm_log="$tmp_dir/bpf-vm-console.log"
echo "  booting isolated root KVM VM: kernel=$kernel_img smp=$smp_cpus lsm=capability,landlock,yama,bpf"

timeout 120 "$qemu_bin" \
  -enable-kvm \
  -cpu host \
  -smp "$smp_cpus" \
  -m 1024 \
  -nographic \
  -no-reboot \
  -net none \
  -kernel "$kernel_img" \
  -initrd "$initrd_img" \
  -append "console=ttyS0 panic=-1 lsm=capability,landlock,yama,bpf quiet" \
  > "$vm_log" 2>&1 || true

cat "$vm_log"

assert_log() {
  local pat="$1"
  if ! tr -d '\r' < "$vm_log" | grep -Eq "$pat"; then
    echo "FAIL: expected pattern not found in KVM BPF verifier log: $pat" >&2
    exit 1
  fi
}

assert_log "OA_M6_BPF_VM_BOOT"
assert_log "ACTIVE_LSM=.*bpf"
assert_log "VERIFIER_OK sched_ext"
assert_log "SCHED_EXT_ATTACHED state=enabled ops=oa_sched_ext"
assert_log "SCHED_EXT_BENCH threads=$smp_cpus frames=120 dropped_frames=0 "
assert_log "SCHED_EXT_DETACHED state=disabled"
assert_log "VERIFIER_OK lsm"
assert_log "LSM_ATTACHED prog=oa_lsm_file_open"
assert_log "LSM_ATTACHED prog=oa_lsm_bprm_check"
assert_log "LSM_ATTACHED prog=oa_lsm_socket_connect"
assert_log "LSM_DENIAL .*domain=1\(agent_helper\) op=1\(file_open\) path_class=1 reason=3\(signer_custody\) rc=-1 .*path=/tmp/oa-protected-signer-key"
assert_log "LSM_DENIAL .*domain=1\(agent_helper\) op=1\(file_open\) path_class=3 reason=5\(dotenv_denied\) rc=-1 .*path=/tmp/oa-workspace/\.env"
assert_log "LSM_DENIAL .*domain=1\(agent_helper\) op=3\(socket_connect\) .*reason=9\(socket_denied\) rc=-1 port=443"
assert_log "LSM_DENIAL .*domain=1\(agent_helper\) op=2\(bprm_check_security\) .*reason=8\(exec_denied\) rc=-1 .*path=/tmp/oa-untrusted-exec\.sh"
assert_log "LSM_VERIFY_RESULT .*signer=\(rc=-1,errno=1\) dotenv=\(rc=-1,errno=1\) workspace_allowed=1 connect=\(rc=-1,errno=1\) exec=\(rc=-1,errno=1\)"
assert_log "^OA_M6_BPF_VM_PASS$"

echo "ALL M6 COAX BPF LOCAL + LIVE LINUX KVM VERIFIER TESTS PASSED"
