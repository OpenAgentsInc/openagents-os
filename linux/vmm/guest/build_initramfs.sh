#!/usr/bin/env bash
# Firm reason: 5 (thin Linux guest initramfs image builder packaging busybox, oa-vsockd, virtio/vsock/9p kernel modules, and /init into an initramfs.cpio.gz)
set -euo pipefail

if [[ "$(uname -s)" != Linux ]]; then
  echo "error: build_initramfs.sh must run on Linux" >&2
  exit 2
fi

here="$(cd "$(dirname "$0")" && pwd)"
vmm_dir="$(cd "$here/.." && pwd)"
repo="$(cd "$vmm_dir/../.." && pwd)"
out_img="${1:-$repo/build/oa-guest-initramfs.cpio.gz}"
mkdir -p "$(dirname "$out_img")"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
root="$work/root"
mkdir -p "$root"/{bin,sbin,etc,proc,sys,dev,tmp,workspace,lib,lib64,lib/modules}

# 1. Locate static busybox
busybox_bin="${OA_BUSYBOX:-}"
if [[ -z "$busybox_bin" ]]; then
  if command -v busybox >/dev/null 2>&1; then
    busybox_bin="$(command -v busybox)"
  else
    busybox_bin="$(find /nix/store -maxdepth 3 -path '*-busybox-*/bin/busybox' -type f 2>/dev/null | head -n 1 || true)"
  fi
fi
if [[ -z "$busybox_bin" || ! -x "$busybox_bin" ]]; then
  echo "error: busybox not found; install busybox or set OA_BUSYBOX" >&2
  exit 2
fi

install -m 0755 "$busybox_bin" "$root/bin/busybox"
ln -sf busybox "$root/bin/sh"
ln -sf busybox "$root/bin/ash"

# Probe whether busybox is full-featured or NixOS sh-only sandbox busybox
has_full_busybox=0
if "$busybox_bin" --list >/dev/null 2>&1; then
  has_full_busybox=1
  for cmd in mount umount insmod modprobe mkdir cat ls cp mv rm echo printf sync sleep poweroff halt reboot uname id hostname ps grep sed awk head tail cut tr wc touch chmod env ip ifconfig find pwd; do
    ln -sf busybox "$root/bin/$cmd"
  done
fi

# 2. Build oa-vsockd (static when musl-gcc or static glibc is available; otherwise copy exact ldd libs)
vsockd_bin="$root/sbin/oa-vsockd"
if command -v musl-gcc >/dev/null 2>&1; then
  musl-gcc -std=c11 -O2 -static -o "$vsockd_bin" "$vmm_dir/oa-vsockd.c"
elif "${CC:-cc}" -std=c11 -O2 -static -o "$vsockd_bin" "$vmm_dir/oa-vsockd.c" 2>/dev/null; then
  :
else
  "${CC:-cc}" -std=c11 -O2 -o "$vsockd_bin" "$vmm_dir/oa-vsockd.c"
fi
chmod 0755 "$vsockd_bin"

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
        # Also mirror interpreter into /lib64 if needed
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

copy_dyn_deps "$root/bin/busybox"
copy_dyn_deps "$vsockd_bin"

# When busybox is sh-only (e.g. NixOS sandbox busybox), bundle minimal host tools + their ldd libs
if [[ "$has_full_busybox" == "0" ]]; then
  for tool in cat ls mkdir rm cp mv awk grep uname id touch env; do
    tpath="$(command -v "$tool" 2>/dev/null || true)"
    if [[ -n "$tpath" && -x "$tpath" ]]; then
      install -m 0755 "$tpath" "$root/bin/$tool"
      copy_dyn_deps "$root/bin/$tool"
    fi
  done
fi

# Optionally include git inside guest if OA_GUEST_INCLUDE_GIT=1 (disabled by default for <1.5s tiny initramfs)
if [[ "${OA_GUEST_INCLUDE_GIT:-0}" == "1" ]] && command -v git >/dev/null 2>&1; then
  git_bin="$(command -v git)"
  install -m 0755 "$git_bin" "$root/bin/git"
  copy_dyn_deps "$root/bin/git"
fi

# 3. Extract uncompressed virtio, vsock, 9p, and virtiofs kernel modules for host kernel
kver="${OA_KERNEL_VER:-$(uname -r)}"
mod_root=""
for cand in "/run/current-system/kernel-modules/lib/modules/$kver" "/lib/modules/$kver"; do
  if [[ -d "$cand" ]]; then
    mod_root="$cand"
    break
  fi
done

pack_mod() {
  local rel="$1"
  local name
  name="$(basename "$rel" .ko.xz)"
  name="$(basename "$name" .ko.zst)"
  name="$(basename "$name" .ko.gz)"
  name="$(basename "$name" .ko)"
  if [[ -z "$mod_root" ]]; then return 0; fi
  local base="$mod_root/kernel/$rel"
  if [[ -f "$base.ko.xz" ]]; then
    xz -dc "$base.ko.xz" > "$root/lib/modules/$name.ko"
  elif [[ -f "$base.ko.gz" ]]; then
    gzip -dc "$base.ko.gz" > "$root/lib/modules/$name.ko"
  elif [[ -f "$base.ko" ]]; then
    cp -L "$base.ko" "$root/lib/modules/$name.ko"
  fi
}

# Dependency-ordered module list for Linux 6.x virtio-pci + AF_VSOCK + 9p/virtiofs
for m in \
  drivers/virtio/virtio_ring \
  drivers/virtio/virtio \
  drivers/virtio/virtio_pci_legacy_dev \
  drivers/virtio/virtio_pci_modern_dev \
  drivers/virtio/virtio_pci \
  net/vmw_vsock/vsock \
  net/vmw_vsock/vmw_vsock_virtio_transport_common \
  net/vmw_vsock/vmw_vsock_virtio_transport \
  fs/netfs/netfs \
  net/9p/9pnet \
  net/9p/9pnet_virtio \
  fs/9p/9p \
  fs/fuse/fuse \
  fs/fuse/virtiofs
do
  pack_mod "$m"
done

# 4. Write minimal /init delegating early mounts + virtio/vsock/9p module loads + AF_VSOCK :10420 directly to oa-vsockd --init
cat > "$root/init" <<'EOF'
#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
exec /sbin/oa-vsockd --init --port 10420
EOF
chmod 0755 "$root/init"

# 5. Pack compressed cpio newc initramfs
(
  cd "$root"
  find . -print0 | cpio --null -o --format=newc --quiet | gzip -1 > "$out_img"
)

echo "built initramfs: $out_img ($(wc -c < "$out_img") bytes)"
