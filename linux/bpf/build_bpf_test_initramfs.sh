#!/usr/bin/env bash
# Firm reason: 5 (thin Linux guest initramfs builder packaging busybox, oa-bpf-loader, oa_sched_ext.bpf.o, oa_lsm.bpf.o, lsm-policy.kv, and /init for isolated KVM Linux BPF verifier tests)
set -euo pipefail

if [[ "$(uname -s)" != Linux ]]; then
  echo "error: build_bpf_test_initramfs.sh must run on Linux" >&2
  exit 2
fi

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
build_dir="${OA_BPF_BUILD_DIR:-$repo/build/bpf}"
out_img="${1:-$build_dir/oa-bpf-test-initramfs.cpio.gz}"
mkdir -p "$(dirname "$out_img")"

for req in oa-bpf-loader oa_sched_ext.bpf.o oa_lsm.bpf.o lsm-policy.kv; do
  if [[ ! -f "$build_dir/$req" ]]; then
    echo "error: missing $build_dir/$req; run linux/bpf/build.sh first" >&2
    exit 2
  fi
done

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
root="$work/root"
mkdir -p "$root"/{bin,sbin,etc,proc,sys,dev,tmp,lib,lib64,opt/oa-bpf}

busybox_bin="${OA_BUSYBOX:-}"
if [[ -z "$busybox_bin" ]]; then
  if command -v busybox >/dev/null 2>&1; then
    busybox_bin="$(command -v busybox)"
  else
    busybox_bin="$(ls -1 /nix/store/*-busybox-*/bin/busybox 2>/dev/null | head -n 1 || true)"
  fi
fi
if [[ -z "$busybox_bin" || ! -x "$busybox_bin" ]]; then
  echo "error: busybox not found; install busybox or set OA_BUSYBOX" >&2
  exit 2
fi

install -m 0755 "$busybox_bin" "$root/bin/busybox"
ln -sf busybox "$root/bin/sh"
ln -sf busybox "$root/bin/ash"
if "$busybox_bin" --list >/dev/null 2>&1; then
  for cmd in mount umount mkdir cat ls cp mv rm echo printf sync sleep poweroff halt reboot uname id nproc grep sed awk head tail chmod; do
    ln -sf busybox "$root/bin/$cmd"
  done
fi

copy_dyn_deps() {
  local bin="$1"
  if ldd "$bin" >/dev/null 2>&1; then
    ldd "$bin" | awk '{ for (i=1; i<=NF; i++) if ($i ~ /^\//) print $i }' | while read -r lib; do
      if [[ -f "$lib" ]]; then
        local dir
        dir="$(dirname "$lib")"
        mkdir -p "$root$dir"
        if [[ ! -f "$root$lib" ]]; then
          install -m 0755 "$lib" "$root$lib"
        fi
        case "$(basename "$lib")" in
          ld-linux*.so*)
            if [[ ! -f "$root/lib64/$(basename "$lib")" ]]; then
              install -m 0755 "$lib" "$root/lib64/$(basename "$lib")"
            fi
            ;;
        esac
      fi
    done
  fi
}

install -m 0755 "$build_dir/oa-bpf-loader" "$root/sbin/oa-bpf-loader"
install -m 0644 "$build_dir/oa_sched_ext.bpf.o" "$root/opt/oa-bpf/oa_sched_ext.bpf.o"
install -m 0644 "$build_dir/oa_lsm.bpf.o" "$root/opt/oa-bpf/oa_lsm.bpf.o"
install -m 0644 "$build_dir/lsm-policy.kv" "$root/opt/oa-bpf/lsm-policy.kv"

copy_dyn_deps "$root/bin/busybox"
copy_dyn_deps "$root/sbin/oa-bpf-loader"

# Optional bpftool inside guest for live `bpftool prog show` inspection if available
bpftool_bin="${OA_BPFTOOL:-$(command -v bpftool || ls -1 /nix/store/*bpftools*/bin/bpftool 2>/dev/null | head -n 1 || true)}"
if [[ -n "$bpftool_bin" && -x "$bpftool_bin" ]]; then
  install -m 0755 "$bpftool_bin" "$root/sbin/bpftool"
  copy_dyn_deps "$root/sbin/bpftool"
fi

cat > "$root/init" <<'EOF'
#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
exec /sbin/oa-bpf-loader vm-init
EOF
chmod 0755 "$root/init"

(
  cd "$root"
  find . -print0 | cpio --null -o --format=newc --quiet | gzip -1 > "$out_img"
)

echo "built BPF verification initramfs: $out_img ($(wc -c < "$out_img") bytes)"
