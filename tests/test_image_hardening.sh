#!/usr/bin/env bash
# Firm reason: 5 (Domain 0 hardening and immutable appliance runtime verification suite executed live inside the booted OpenAgents OS appliance and against NixOS flake evaluation)
set -euo pipefail

MODE="live"
FLAKE_DIR=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --live)
      MODE="live"
      shift
      ;;
    --eval)
      MODE="eval"
      FLAKE_DIR="${2:-}"
      shift 2
      ;;
    --help|-h)
      cat <<'EOF'
usage: test_image_hardening.sh [--live | --eval <linux/nix-dir>]

Verifies OpenAgents OS Domain 0 hardening invariants:
  - Zero setuid/setgid binaries across root, /run/wrappers/bin, and system PATH
  - kernel.unprivileged_userns_clone == 0
  - /sys/kernel/security/lockdown reports [integrity] (and lockdown=integrity cmdline)
  - NoNewPrivileges=yes on oa-signer, oa-compositor, oa-update, home-init, dmesg-console-off
  - wheelNeedsPassword=true (zero NOPASSWD in sudoers, zero passwordless polkit rules)
  - No listening sshd (sshd inactive/absent and port 22 closed)
  - Immutable OS: nix & nixos-rebuild/switch-to-configuration absent, / is tmpfs, /nix/store is read-only
  - TPM2-encrypted LUKS2 /home active and oa-signer vault isolated (0700, EACCES to primary user)
  - Zero secrets, private keys, or model weights inside /nix/store
EOF
      exit 0
      ;;
    *)
      echo "test_image_hardening.sh: unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

PASS_COUNT=0
FAIL_COUNT=0

pass() {
  PASS_COUNT=$((PASS_COUNT + 1))
  printf 'PASS [%02d]: %s\n' "$PASS_COUNT" "$1"
}

fail() {
  FAIL_COUNT=$((FAIL_COUNT + 1))
  printf 'FAIL: %s\n' "$1" >&2
}

if [[ "$MODE" == "eval" ]]; then
  if [[ -z "$FLAKE_DIR" ]]; then
    repo="$(cd "$(dirname "$0")/.." && pwd)"
    FLAKE_DIR="$repo/linux/nix"
  fi
  echo "==> [Eval] Running nix flake check on $FLAKE_DIR"
  timeout 180 nix flake check --no-write-lock-file "$FLAKE_DIR"
  pass "nix flake check passed (including checks.x86_64-linux.appliance-hardening-eval)"
  echo "HARDENING_EVAL_RESULT: PASS ($PASS_COUNT checks)"
  exit 0
fi

echo "==> [Live] Domain 0 Hardening & Immutable Appliance Verification"

# 1. Zero setuid / setgid binaries (regular files) on root, /run/wrappers/bin, and system binaries
suid_root="$(find / -xdev -type f -perm /6000 2>/dev/null || true)"
suid_wrappers=""
if [[ -d /run/wrappers/bin ]]; then
  suid_wrappers="$(find /run/wrappers/bin -type f -perm /6000 2>/dev/null || true)"
fi
suid_sw="$(find /run/current-system/sw/bin -L -type f -perm /6000 2>/dev/null || true)"

if [[ -z "$suid_root" && -z "$suid_wrappers" && -z "$suid_sw" ]]; then
  pass "Zero setuid/setgid binaries on /, /run/wrappers/bin, and /run/current-system/sw/bin"
else
  fail "Found unexpected setuid/setgid binaries: root=[$suid_root] wrappers=[$suid_wrappers] sw=[$suid_sw]"
fi

# 2. Unprivileged user namespaces disabled:
#    - kernel.unprivileged_userns_clone=0 in sysctl.d (and live /proc/sys when supported by kernel)
#    - user.max_user_namespaces == 0 (mainline Linux 6.18 runtime enforcement)
#    - live unshare --user attempt as primary non-root user MUST be denied by kernel
sysctl_cfg_ok=0
if grep -REq '^[[:space:]]*kernel\.unprivileged_userns_clone[[:space:]]*=[[:space:]]*0[[:space:]]*$' /etc/sysctl.d 2>/dev/null; then
  sysctl_cfg_ok=1
fi
userns_clone_live="absent"
if [[ -r /proc/sys/kernel/unprivileged_userns_clone ]]; then
  userns_clone_live="$(cat /proc/sys/kernel/unprivileged_userns_clone)"
fi
max_userns_live="$(cat /proc/sys/user/max_user_namespaces 2>/dev/null || echo missing)"
primary_user_check="$(jq -r '.primary_user' /etc/openagents-os/host.json 2>/dev/null || echo pilot)"
primary_uid_check="$(id -u "$primary_user_check")"
primary_gid_check="$(id -g "$primary_user_check")"
unshare_denied=0
if ! setpriv --reuid="$primary_uid_check" --regid="$primary_gid_check" --clear-groups unshare --user true >/dev/null 2>&1; then
  unshare_denied=1
fi

if [[ "$sysctl_cfg_ok" -eq 1 ]] \
   && [[ "$userns_clone_live" == "0" || "$userns_clone_live" == "absent" ]] \
   && [[ "$max_userns_live" == "0" ]] \
   && [[ "$unshare_denied" -eq 1 ]]; then
  pass "Unprivileged user namespaces disabled (sysctl.d kernel.unprivileged_userns_clone=0, live user.max_user_namespaces=0, unshare --user as $primary_user_check DENIED)"
else
  fail "Unprivileged userns check failed: sysctl_cfg_ok=$sysctl_cfg_ok userns_clone_live=$userns_clone_live max_userns_live=$max_userns_live unshare_denied=$unshare_denied"
fi

# 3. Kernel lockdown active (integrity default, or confidentiality in Tier 2 confidentialServing mode)
cmdline="$(cat /proc/cmdline)"
lockdown_state="$(cat /sys/kernel/security/lockdown 2>/dev/null || echo missing)"
if grep -qw "lockdown=confidentiality" <<< "$cmdline" && grep -q "\[confidentiality\]" <<< "$lockdown_state"; then
  pass "Kernel lockdown active: /sys/kernel/security/lockdown = '$lockdown_state' (cmdline has lockdown=confidentiality)"
elif grep -qw "lockdown=integrity" <<< "$cmdline" && grep -q "\[integrity\]" <<< "$lockdown_state"; then
  pass "Kernel lockdown active: /sys/kernel/security/lockdown = '$lockdown_state' (cmdline has lockdown=integrity)"
else
  fail "Kernel lockdown not active: cmdline='$cmdline' lockdown='$lockdown_state'"
fi

# 4. NoNewPrivileges=yes across OpenAgents services
for unit in \
  oa-signer.service \
  oa-compositor.service \
  oa-update.service \
  openagents-home-init.service \
  openagents-dmesg-console-off.service; do
  nnp="$(systemctl show -p NoNewPrivileges --value "$unit" 2>/dev/null || echo missing)"
  if [[ "$nnp" == "yes" ]]; then
    pass "NoNewPrivileges=yes enforced on $unit"
  else
    fail "Expected NoNewPrivileges=yes on $unit, got '$nnp'"
  fi
done

# 5. wheelNeedsPassword=true & zero passwordless escalation rules (sudoers / polkit)
if [[ -r /etc/openagents-os/host.json ]] && jq -e '.security.wheel_needs_password == true and .security.git_safe_wildcard == false and .security.control_bind == "127.0.0.1"' /etc/openagents-os/host.json >/dev/null; then
  pass "/etc/openagents-os/host.json enforces wheel_needs_password=true, git_safe_wildcard=false, loopback control_bind"
else
  fail "/etc/openagents-os/host.json missing or failed security grant assertions"
fi

nopasswd_hits=""
for p in /etc/sudoers /etc/sudoers.d; do
  if [[ -e "$p" ]]; then
    hits="$(grep -Rni "NOPASSWD" "$p" 2>/dev/null || true)"
    nopasswd_hits+="$hits"
  fi
done
polkit_bypass=""
if [[ -d /etc/polkit-1 ]]; then
  polkit_bypass="$(grep -RnEi 'return[[:space:]]+"yes"|polkit\.Result\.YES' /etc/polkit-1 2>/dev/null || true)"
fi
if [[ -z "$nopasswd_hits" && -z "$polkit_bypass" ]] && grep -Rq "unix-group:wheel" /etc/polkit-1/rules.d 2>/dev/null; then
  pass "wheelNeedsPassword=true verified: zero NOPASSWD sudoers rules, zero passwordless polkit rules, wheel admin rule active (setuid-free run0/polkit)"
else
  fail "Passwordless escalation policy violation: nopasswd=[$nopasswd_hits] polkit_bypass=[$polkit_bypass]"
fi

# 6. No listening sshd by default (and zero TCP port 22 or non-loopback TCP listeners)
sshd_state="$(systemctl is-active sshd.service 2>/dev/null || true)"
tcp_listeners="$(ss -tlnH 2>/dev/null || true)"
if [[ "$sshd_state" != "active" ]] && ! grep -Eq '(:22[[:space:]]|:22$)' <<< "$tcp_listeners"; then
  pass "No listening sshd (sshd.service='${sshd_state:-inactive}', port 22 closed)"
else
  fail "Unexpected sshd or port 22 listener: sshd='$sshd_state' ss='$tcp_listeners'"
fi

non_loopback_tcp="$(awk '{print $4}' <<< "$tcp_listeners" | grep -Ev '^(127\.0\.0\.1:|\[::1\]:|$)' || true)"
if [[ -z "$non_loopback_tcp" ]]; then
  pass "Zero non-loopback listening TCP sockets in Domain 0"
else
  fail "Found non-loopback TCP listeners in Domain 0: $non_loopback_tcp"
fi

# 7. Immutable appliance: nix absent, nixos-rebuild/switch-to-configuration absent, / is tmpfs, /nix/store is read-only
if ! command -v nix >/dev/null 2>&1; then
  pass "nix CLI absent (nix.enable = false)"
else
  fail "nix CLI unexpectedly present at $(command -v nix)"
fi

if ! command -v nixos-rebuild >/dev/null 2>&1 && [[ ! -e /run/current-system/bin/switch-to-configuration ]]; then
  pass "nixos-rebuild and switch-to-configuration absent (system.switch.enable = false)"
else
  fail "system.switch tools unexpectedly present"
fi

root_fstype="$(findmnt -no FSTYPE / 2>/dev/null || echo unknown)"
if [[ "$root_fstype" == "tmpfs" ]]; then
  pass "Root filesystem / is ephemeral tmpfs"
else
  fail "Expected / to be tmpfs, got '$root_fstype'"
fi

store_opts="$(findmnt -fn -o OPTIONS /nix/store 2>/dev/null || echo "")"
if grep -Eq '(^|,)ro(,|$)' <<< "$store_opts" && ! touch /nix/store/.oa-hardening-ro-probe 2>/dev/null; then
  pass "/nix/store is mounted read-only ($store_opts) and refuses writes"
else
  rm -f /nix/store/.oa-hardening-ro-probe 2>/dev/null || true
  fail "/nix/store is not read-only: options='$store_opts'"
fi

# 8. TPM2-encrypted LUKS2 /home mounted read-write + oa-signer vault isolated
home_src="$(findmnt -no SOURCE /home 2>/dev/null || echo missing)"
home_fs="$(findmnt -no FSTYPE /home 2>/dev/null || echo missing)"
crypt_info="$(cryptsetup status home 2>/dev/null || true)"
if [[ "$home_src" == "/dev/mapper/home" && "$home_fs" == "ext4" ]] && grep -q "LUKS2" <<< "$crypt_info"; then
  pass "TPM2-encrypted LUKS2 /home is unlocked (/dev/mapper/home -> ext4)"
else
  fail "Encrypted /home check failed: src='$home_src' fs='$home_fs' crypt='$crypt_info'"
fi

if [[ -d /home/.oa-signer ]]; then
  signer_perm="$(stat -c '%a:%U:%G' /home/.oa-signer)"
  primary_user="$(jq -r '.primary_user' /etc/openagents-os/host.json)"
  primary_uid="$(id -u "$primary_user")"
  primary_gid="$(id -g "$primary_user")"
  if [[ "$signer_perm" == "700:oa-signer:oa-signer" ]] && ! setpriv --reuid="$primary_uid" --regid="$primary_gid" --clear-groups ls /home/.oa-signer >/dev/null 2>&1; then
    pass "oa-signer vault /home/.oa-signer isolated ($signer_perm; EACCES to $primary_user)"
  else
    fail "oa-signer vault isolation check failed: perm='$signer_perm'"
  fi
else
  fail "/home/.oa-signer directory missing"
fi

# 9. Zero secrets, private keys, or model weights inside /nix/store
forbidden_store_files="$(find /nix/store -maxdepth 4 \( \
  -name '*.gguf' -o \
  -name '*.coaxgpu' -o \
  -name '*signing_key*.pem' -o \
  -name 'id_ed25519' -o \
  -name 'id_rsa' -o \
  -name 'vault.key' -o \
  -name '*.nsec' \
\) 2>/dev/null || true)"
if [[ -z "$forbidden_store_files" ]]; then
  pass "Zero secrets, private keys, or model weights inside /nix/store"
else
  fail "Found forbidden secrets/weights inside /nix/store: $forbidden_store_files"
fi

# 10. Zero legacy/retired third-party branding in /etc/openagents-os or /etc/os-release
brand_leaks="$(grep -RnEi 'verse-os|verseos|zeron' /etc/openagents-os /etc/os-release /etc/repart.d /etc/sysupdate.d 2>/dev/null || true)"
if [[ -z "$brand_leaks" ]]; then
  pass "Zero legacy/third-party brand leaks in /etc/openagents-os, os-release, repart.d, sysupdate.d"
else
  fail "Found legacy brand leaks: $brand_leaks"
fi

echo "------------------------------------------------------------"
if [[ "$FAIL_COUNT" -eq 0 ]]; then
  echo "HARDENING_LIVE_RESULT: PASS ($PASS_COUNT passed, 0 failed)"
  exit 0
else
  echo "HARDENING_LIVE_RESULT: FAIL ($PASS_COUNT passed, $FAIL_COUNT failed)" >&2
  exit 1
fi
