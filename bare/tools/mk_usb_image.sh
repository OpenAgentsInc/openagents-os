#!/usr/bin/env bash
# Firm reason: 5 (reproducible rootless GPT + FAT32 UEFI bootable USB flash image builder for Profile A bare-metal motherboard boot and QEMU Q35 + OVMF verification)
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd -P)"
ROOT="$(cd "$DIR/../.." && pwd -P)"
EFI_BIN="${EFI_BIN:-$ROOT/bare/drivers/net/build/BOOTX64_M3_OS.EFI}"
OUT_IMG="${OUT_IMG:-$ROOT/build/openagents-os-bare-usb.img}"
IMG_MIB="${IMG_MIB:-40}"
BUILD_EFI=0

usage() {
  cat <<'EOF'
Usage: mk_usb_image.sh [options]

Build a reproducible GPT + FAT32 UEFI bootable USB image containing
\EFI\BOOT\BOOTX64.EFI, \OAOS.CFG, \STARTUP.NSH, and \MANIFEST.TXT.
Ready to write to a USB flash drive (dd) or boot directly in QEMU Q35 + OVMF.

Options:
  --efi PATH        Input UEFI PE32+ binary (default: bare/drivers/net/build/BOOTX64_M3_OS.EFI)
  --out PATH        Output GPT image path (default: build/openagents-os-bare-usb.img)
  --size-mib N      Disk image size in MiB, >= 40 for spec FAT32 (default: 40)
  --build           Build BOOTX64_M3_OS.EFI via bare/drivers/net/build.sh first
  -h, --help        Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --efi) EFI_BIN="$2"; shift 2 ;;
    --out) OUT_IMG="$2"; shift 2 ;;
    --size-mib) IMG_MIB="$2"; shift 2 ;;
    --build) BUILD_EFI=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "mk_usb_image.sh: unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ "$BUILD_EFI" == "1" || ! -f "$EFI_BIN" ]]; then
  echo "==> Building standalone 0-libc BOOTX64_M3_OS.EFI"
  "$ROOT/bare/drivers/net/build.sh"
fi

[[ -f "$EFI_BIN" ]] || { echo "mk_usb_image.sh: missing EFI binary: $EFI_BIN" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "mk_usb_image.sh: python3 is required" >&2; exit 1; }

mkdir -p "$(dirname "$OUT_IMG")"

python3 - "$EFI_BIN" "$OUT_IMG" "$IMG_MIB" <<'PY'
import hashlib
import pathlib
import struct
import sys
import uuid
import zlib

efi_path = pathlib.Path(sys.argv[1])
out_path = pathlib.Path(sys.argv[2])
img_mib = int(sys.argv[3])

if img_mib < 40:
    raise SystemExit("mk_usb_image.sh: --size-mib must be >= 40 for UEFI-spec FAT32 (>= 65525 clusters)")

efi_bytes = efi_path.read_bytes()
if len(efi_bytes) < 512 or efi_bytes[:2] != b"MZ":
    raise SystemExit(f"mk_usb_image.sh: {efi_path} is not a valid PE32+/EFI executable (missing MZ header)")

efi_sha256 = hashlib.sha256(efi_bytes).hexdigest()

cfg_bytes = (
    "# OpenAgents OS Profile A Bare-Metal UEFI Boot Configuration\n"
    "profile=bare-ring0\n"
    "arch=x86_64\n"
    "console=com1,gop\n"
    "drivers=xhci-hid,rtl8125,e1000,virtio-net,nvme,nvidia-gsp\n"
    "nvme_state_slots=64,80\n"
    "http_port=8080\n"
).encode("ascii")

startup_nsh = b"fs0:\\EFI\\BOOT\\BOOTX64.EFI\r\n"

manifest_bytes = (
    "format=openagents-os-bare-usb-v1\n"
    "partition_table=gpt\n"
    "esp_filesystem=fat32\n"
    "efi_path=/EFI/BOOT/BOOTX64.EFI\n"
    f"efi_size_bytes={len(efi_bytes)}\n"
    f"efi_sha256={efi_sha256}\n"
    "config_path=/OAOS.CFG\n"
    f"config_sha256={hashlib.sha256(cfg_bytes).hexdigest()}\n"
).encode("ascii")

# ---- GPT Geometry ----
SECTOR = 512
TOTAL_LBA = img_mib * 2048
PART_START = 2048
PART_END = TOTAL_LBA - 34
PART_SECTORS = PART_END - PART_START + 1

# ---- FAT32 Geometry (SecPerClus=1 -> >= 65525 clusters -> spec-pure FAT32) ----
RSVD_SEC = 32
NUM_FATS = 2
SPC = 1
# Compute FATSz32 so 128*fat_sz >= clusters + 2
fat_sz = (PART_SECTORS - RSVD_SEC + 256) // 130
while True:
    data_sec = PART_SECTORS - RSVD_SEC - NUM_FATS * fat_sz
    total_clusters = data_sec // SPC
    if fat_sz * 128 >= total_clusters + 2:
        break
    fat_sz += 1

if total_clusters < 65525:
    raise SystemExit(f"FAT32 cluster count too small: {total_clusters}")

# Fixed deterministic FAT timestamp: 2026-01-01 00:00:00
FAT_TIME = 0x0000
FAT_DATE = ((2026 - 1980) << 9) | (1 << 5) | 1  # 0x5C21

fat = [0] * (fat_sz * 128)
fat[0] = 0x0FFFFFF8
fat[1] = 0x0FFFFFFF
next_clus = 2
cluster_data: dict[int, bytes] = {}

def alloc_chain(raw: bytes) -> int:
    global next_clus
    n_clus = max(1, (len(raw) + SECTOR - 1) // SECTOR)
    first = next_clus
    for i in range(n_clus):
        c = first + i
        fat[c] = (c + 1) if (i + 1 < n_clus) else 0x0FFFFFFF
        chunk = raw[i * SECTOR : (i + 1) * SECTOR].ljust(SECTOR, b"\x00")
        cluster_data[c] = chunk
    next_clus += n_clus
    return first

def make_dirent(name83: bytes, attr: int, first_clus: int, size: int) -> bytes:
    assert len(name83) == 11
    return struct.pack(
        "<11sBBBHHHHHHHL",
        name83,
        attr,
        0,
        0,
        FAT_TIME,
        FAT_DATE,
        FAT_DATE,
        (first_clus >> 16) & 0xFFFF,
        FAT_TIME,
        FAT_DATE,
        first_clus & 0xFFFF,
        size,
    )

# Reserve directory clusters first: root=2, EFI=3, EFI/BOOT=4
root_clus = alloc_chain(b"")
efi_dir_clus = alloc_chain(b"")
boot_dir_clus = alloc_chain(b"")
assert root_clus == 2 and efi_dir_clus == 3 and boot_dir_clus == 4

# Allocate file chains
bootx64_clus = alloc_chain(efi_bytes)
cfg_clus = alloc_chain(cfg_bytes)
manifest_clus = alloc_chain(manifest_bytes)
startup_clus = alloc_chain(startup_nsh)

# Build directory sectors (8.3 entries, FAT32 spec compliant: '..' to root uses cluster 0)
root_dir = (
    make_dirent(b"OAOS_BARE  ", 0x08, 0, 0)
    + make_dirent(b"EFI        ", 0x10, efi_dir_clus, 0)
    + make_dirent(b"OAOS    CFG", 0x20, cfg_clus, len(cfg_bytes))
    + make_dirent(b"MANIFESTTXT", 0x20, manifest_clus, len(manifest_bytes))
    + make_dirent(b"STARTUP NSH", 0x20, startup_clus, len(startup_nsh))
).ljust(SECTOR, b"\x00")

efi_dir = (
    make_dirent(b".          ", 0x10, efi_dir_clus, 0)
    + make_dirent(b"..         ", 0x10, 0, 0)
    + make_dirent(b"BOOT       ", 0x10, boot_dir_clus, 0)
).ljust(SECTOR, b"\x00")

boot_dir = (
    make_dirent(b".          ", 0x10, boot_dir_clus, 0)
    + make_dirent(b"..         ", 0x10, efi_dir_clus, 0)
    + make_dirent(b"BOOTX64 EFI", 0x20, bootx64_clus, len(efi_bytes))
).ljust(SECTOR, b"\x00")

cluster_data[root_clus] = root_dir
cluster_data[efi_dir_clus] = efi_dir
cluster_data[boot_dir_clus] = boot_dir

# FAT32 BPB (Sector 0 & Backup Sector 6)
bpb = bytearray(SECTOR)
bpb[0:3] = b"\xEB\x58\x90"
bpb[3:11] = b"MSWIN4.1"
struct.pack_into(
    "<HBHBHHBHHHII",
    bpb,
    11,
    SECTOR,
    SPC,
    RSVD_SEC,
    NUM_FATS,
    0,
    0,
    0xF8,
    0,
    63,
    255,
    PART_START,
    PART_SECTORS,
)
struct.pack_into(
    "<IHHIHH12sBBBI11s8s",
    bpb,
    36,
    fat_sz,
    0,
    0,
    root_clus,
    1,
    6,
    b"\x00" * 12,
    0x80,
    0,
    0x29,
    0x4F414F53,
    b"OAOS_BARE  ",
    b"FAT32   ",
)
bpb[510:512] = b"\x55\xAA"

# FAT32 FSInfo (Sector 1 & Backup Sector 7)
free_clusters = total_clusters - (next_clus - 2)
fsinfo = bytearray(SECTOR)
struct.pack_into("<I", fsinfo, 0, 0x41615252)
struct.pack_into("<III", fsinfo, 484, 0x61417272, free_clusters, next_clus)
fsinfo[508:512] = b"\x00\x00\x55\xAA"

fat_bytes = struct.pack(f"<{len(fat)}I", *fat)
assert len(fat_bytes) == fat_sz * SECTOR

# ---- Protective MBR & Dual GPT Headers ----
def crc32_u32(b: bytes) -> int:
    return zlib.crc32(b) & 0xFFFFFFFF

ESP_TYPE_GUID = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le
DISK_GUID = uuid.UUID("4f414f53-4241-5245-5553-420000000001").bytes_le
PART_GUID = uuid.UUID("4f414f53-4241-5245-5553-420000000002").bytes_le

mbr = bytearray(SECTOR)
mbr[446:462] = struct.pack(
    "<BBBBBBBBII",
    0x00, 0x00, 0x02, 0x00,
    0xEE, 0xFF, 0xFF, 0xFF,
    1, min(TOTAL_LBA - 1, 0xFFFFFFFF),
)
mbr[510:512] = b"\x55\xAA"

entries = bytearray(128 * 128)
name_utf16 = "OPENAGENTS_ESP".encode("utf-16le").ljust(72, b"\x00")
entries[0:128] = struct.pack(
    "<16s16sQQQ72s",
    ESP_TYPE_GUID,
    PART_GUID,
    PART_START,
    PART_END,
    0,
    name_utf16,
)
entries_crc = crc32_u32(entries)

def make_gpt_hdr(my_lba: int, alt_lba: int, entry_lba: int) -> bytes:
    hdr = bytearray(struct.pack(
        "<8sIIIIQQQQ16sQIII",
        b"EFI PART",
        0x00010000,
        92,
        0,
        0,
        my_lba,
        alt_lba,
        34,
        TOTAL_LBA - 34,
        DISK_GUID,
        entry_lba,
        128,
        128,
        entries_crc,
    ))
    struct.pack_into("<I", hdr, 16, crc32_u32(hdr))
    return bytes(hdr).ljust(SECTOR, b"\x00")

pri_hdr = make_gpt_hdr(1, TOTAL_LBA - 1, 2)
bak_hdr = make_gpt_hdr(TOTAL_LBA - 1, 1, TOTAL_LBA - 33)

with out_path.open("wb") as f:
    f.truncate(TOTAL_LBA * SECTOR)
    # Protective MBR + Primary GPT
    f.seek(0)
    f.write(mbr)
    f.write(pri_hdr)
    f.write(entries)
    # FAT32 ESP Partition
    part_off = PART_START * SECTOR
    f.seek(part_off)
    f.write(bpb)
    f.write(fsinfo)
    f.seek(part_off + 6 * SECTOR)
    f.write(bpb)
    f.write(fsinfo)
    f.seek(part_off + RSVD_SEC * SECTOR)
    f.write(fat_bytes)
    f.write(fat_bytes)
    data_start_off = part_off + (RSVD_SEC + NUM_FATS * fat_sz) * SECTOR
    for clus, sec_bytes in sorted(cluster_data.items()):
        f.seek(data_start_off + (clus - 2) * SPC * SECTOR)
        f.write(sec_bytes)
    # Backup GPT
    f.seek((TOTAL_LBA - 33) * SECTOR)
    f.write(entries)
    f.write(bak_hdr)

img_sha256 = hashlib.sha256(out_path.read_bytes()).hexdigest()
sha_file = out_path.with_suffix(out_path.suffix + ".sha256")
sha_file.write_text(f"{img_sha256}  {out_path.name}\n")

print(
    f"USB_IMAGE_OK: path={out_path} size_mib={img_mib} esp_lba={PART_START}..{PART_END} "
    f"fat32_clusters={total_clusters} efi_bytes={len(efi_bytes)} img_sha256={img_sha256[:16]}"
)
PY
