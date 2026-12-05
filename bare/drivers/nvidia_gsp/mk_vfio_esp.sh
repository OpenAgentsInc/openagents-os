#!/usr/bin/env bash
# Firm reason: 5 (VFIO ESP disk & OABL1 BOOTER.BIN pack builder: extracts MIT-licensed NVIDIA 610.43.02 bindata for AD10x/GA10x into OABL1 BOOTER.BIN and assembles a rootless GPT FAT32 UEFI ESP image with BOOTX64.EFI, GSP.DAT, BOOTER.BIN, and SMOKE.CGP)
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd -P)"
ARCH="ad10x"
EFI_BIN="$DIR/build/BOOTX64_M2.EFI"
GSP_DAT=""
BOOTER_BIN=""
SMOKE_CGP=""
BINDATA_DIR=""
FETCH_BINDATA=0
PACK_ONLY=0
OUT_IMG=""
IMG_MIB=160
NV_TAG="610.43.02"

usage() {
  cat <<'EOF'
Usage: mk_vfio_esp.sh [options]

Build an OABL1 BOOTER.BIN pack from NVIDIA open-gpu-kernel-modules 610.43.02
bindata and/or assemble a bootable GPT FAT32 UEFI ESP disk image for QEMU VFIO.

Options:
  --arch ad10x|ga10x     Target GPU family (default: ad10x)
  --efi PATH             BOOTX64_M2.EFI path (default: bare/drivers/nvidia_gsp/build/BOOTX64_M2.EFI)
  --gsp PATH             Signed NVIDIA 610.43.02 gsp_ga10x.bin (-> \GSP.DAT)
  --booter PATH          Prebuilt OABL1 BOOTER.BIN (or output path when --pack-only)
  --smoke PATH           Verified .coaxgpu smoke bundle (-> \SMOKE.CGP)
  --bindata-dir DIR      Directory holding open-gpu-kernel-modules 610.43.02 bindata .c files
  --fetch-bindata        Download MIT-licensed 610.43.02 bindata .c files from NVIDIA GitHub
  --pack-only            Only write OABL1 BOOTER.BIN (to --booter) and exit
  --out PATH             Output GPT FAT32 ESP disk image path
  --size-mib N           Total GPT image size in MiB (default: 160)
  -h, --help             Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --arch) ARCH="$2"; shift 2 ;;
    --efi) EFI_BIN="$2"; shift 2 ;;
    --gsp) GSP_DAT="$2"; shift 2 ;;
    --booter) BOOTER_BIN="$2"; shift 2 ;;
    --smoke) SMOKE_CGP="$2"; shift 2 ;;
    --bindata-dir) BINDATA_DIR="$2"; shift 2 ;;
    --fetch-bindata) FETCH_BINDATA=1; shift ;;
    --pack-only) PACK_ONLY=1; shift ;;
    --out) OUT_IMG="$2"; shift 2 ;;
    --size-mib) IMG_MIB="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "mk_vfio_esp.sh: unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

case "$ARCH" in
  ad10x|ga10x) ;;
  *) echo "mk_vfio_esp.sh: --arch must be ad10x or ga10x (got '$ARCH')" >&2; exit 2 ;;
esac

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oaos-vfio-esp.XXXXXXXX")"
trap 'rm -rf "$WORK"' EXIT

fetch_bindata_file() {
  local rel="$1"
  local dst="$2"
  local url="https://raw.githubusercontent.com/NVIDIA/open-gpu-kernel-modules/${NV_TAG}/src/nvidia/generated/${rel}"
  curl -fsSL --retry 3 --max-time 60 "$url" -o "$dst"
}

if [[ "$FETCH_BINDATA" == "1" ]]; then
  BINDATA_DIR="$WORK/bindata"
  mkdir -p "$BINDATA_DIR"
  if [[ "$ARCH" == "ad10x" ]]; then
    echo "==> Fetching MIT NVIDIA ${NV_TAG} AD102/AD10X bindata"
    fetch_bindata_file "g_bindata_kgspGetBinArchiveBooterLoadUcode_AD102.c" "$BINDATA_DIR/g_bindata_kgspGetBinArchiveBooterLoadUcode_AD102.c"
    fetch_bindata_file "g_bindata_kgspGetBinArchiveGspRmBoot_AD102.c" "$BINDATA_DIR/g_bindata_kgspGetBinArchiveGspRmBoot_AD102.c"
    fetch_bindata_file "g_bindata_ksec2GetBinArchiveSecurescrubUcode_AD10X.c" "$BINDATA_DIR/g_bindata_ksec2GetBinArchiveSecurescrubUcode_AD10X.c"
  else
    echo "==> Fetching MIT NVIDIA ${NV_TAG} GA102 bindata"
    fetch_bindata_file "g_bindata_kgspGetBinArchiveBooterLoadUcode_GA102.c" "$BINDATA_DIR/g_bindata_kgspGetBinArchiveBooterLoadUcode_GA102.c"
    fetch_bindata_file "g_bindata_kgspGetBinArchiveGspRmBoot_GA102.c" "$BINDATA_DIR/g_bindata_kgspGetBinArchiveGspRmBoot_GA102.c"
  fi
fi

if [[ -n "$BINDATA_DIR" ]]; then
  if [[ -z "$BOOTER_BIN" ]]; then
    BOOTER_BIN="$WORK/BOOTER.BIN"
  fi
  echo "==> Packing OABL1 BOOTER.BIN for $ARCH -> $BOOTER_BIN"
  python3 - "$ARCH" "$BINDATA_DIR" "$BOOTER_BIN" <<'PY'
import pathlib, re, struct, sys, zlib

arch, bdir, out_path = sys.argv[1], pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])

def find_file(candidates):
    for name in candidates:
        p = bdir / name
        if p.is_file():
            return p
    raise SystemExit(f"missing bindata file in {bdir}: tried {candidates}")

def parse_bindata(path: pathlib.Path):
    txt = path.read_text()
    pat = re.compile(
        r'// FUNCTION: .*?\("([^"]+)"\)'
        r'.*?// COMPRESSION: (\w+)'
        r'.*?// DATA SIZE \(bytes\): (\d+)'
        r'.*?static BINDATA_CONST[^=]+=\s*\{([^}]+)\};',
        re.S,
    )
    out = {}
    for m in pat.finditer(txt):
        label, comp, dsz, body = m.group(1), m.group(2), int(m.group(3)), m.group(4)
        raw = bytes(int(x, 0) for x in re.findall(r'0x[0-9a-fA-F]+|\d+', body))
        data = zlib.decompress(raw, -15) if comp == 'YES' else raw
        if len(data) != dsz:
            raise SystemExit(f"{path} {label}: decoded {len(data)} != expected {dsz}")
        out[label] = data
    return out

def extract_hs(path: pathlib.Path):
    d = parse_bindata(path)
    img = d['BINDATA_LABEL_IMAGE_PROD']
    sigs = d['BINDATA_LABEL_SIG_PROD']
    hdr = struct.unpack('<' + 'I' * (len(d['BINDATA_LABEL_HEADER_PROD']) // 4), d['BINDATA_LABEL_HEADER_PROD'])
    patch_loc = struct.unpack('<I', d['BINDATA_LABEL_PATCH_LOC'][:4])[0]
    pmeta = struct.unpack('<' + 'I' * (len(d['BINDATA_LABEL_PATCH_META']) // 4), d['BINDATA_LABEL_PATCH_META'])
    num_sigs = struct.unpack('<I', d['BINDATA_LABEL_NUM_SIGS'][:4])[0]
    sig_size = len(sigs) // num_sigs
    if num_sigs * sig_size != len(sigs) or sig_size != 384:
        raise SystemExit(f"{path}: unexpected sig table {len(sigs)} / {num_sigs}")
    code_off = hdr[5]
    imem_size = hdr[6]
    data_off = hdr[2]
    dmem_size = hdr[3]
    sig_dmem = patch_loc - data_off
    eng_mask = pmeta[0]
    ucode_id = pmeta[2]
    assert patch_loc >= data_off
    assert code_off + imem_size <= len(img)
    assert data_off + dmem_size <= len(img)
    assert patch_loc + sig_size <= len(img)
    return {
        'img': img,
        'sigs': sigs,
        'code_off': code_off,
        'imem_size': imem_size,
        'data_off': data_off,
        'dmem_size': dmem_size,
        'patch_loc': patch_loc,
        'sig_dmem': sig_dmem,
        'eng_mask': eng_mask,
        'ucode_id': ucode_id,
        'num_sigs': num_sigs,
        'sig_size': sig_size,
    }

def extract_rmboot(path: pathlib.Path):
    d = parse_bindata(path)
    img = d['BINDATA_LABEL_UCODE_IMAGE_PROD']
    desc = struct.unpack('<' + 'I' * (len(d['BINDATA_LABEL_UCODE_DESC_PROD']) // 4), d['BINDATA_LABEL_UCODE_DESC_PROD'])
    return {
        'img': img,
        'app_ver': desc[7],
        'manifest_off': desc[8],
        'data_off': desc[10],
        'code_off': desc[12],
    }

if arch == 'ad10x':
    arch_sass = 0x89
    bl = extract_hs(find_file(['g_bindata_kgspGetBinArchiveBooterLoadUcode_AD102.c', 'bl_ad102.c']))
    rb = extract_rmboot(find_file(['g_bindata_kgspGetBinArchiveGspRmBoot_AD102.c', 'rb_ad102.c']))
    sc = extract_hs(find_file(['g_bindata_ksec2GetBinArchiveSecurescrubUcode_AD10X.c', 'scrub_ad10x.c']))
else:
    arch_sass = 0x86
    bl = extract_hs(find_file(['g_bindata_kgspGetBinArchiveBooterLoadUcode_GA102.c', 'bl_ga102.c']))
    rb = extract_rmboot(find_file(['g_bindata_kgspGetBinArchiveGspRmBoot_GA102.c', 'rb_ga102.c']))
    sc = None

buf = bytearray(4096) # header page (first 160B used, blobs start 4K-aligned)
def append_aligned(data: bytes) -> int:
    pad = (-len(buf)) & 4095
    if pad:
        buf.extend(b'\x00' * pad)
    off = len(buf)
    buf.extend(data)
    return off

bl_img_off = append_aligned(bl['img'])
bl_sigs_off = append_aligned(bl['sigs'])
rb_img_off = append_aligned(rb['img'])
if sc is not None:
    sc_img_off = append_aligned(sc['img'])
    sc_sigs_off = append_aligned(sc['sigs'])
else:
    sc_img_off = 0
    sc_sigs_off = 0

total_len = len(buf)

def pack_hs_spec(spec, img_off, sigs_off):
    if spec is None:
        return b'\x00' * 52
    return struct.pack(
        '<13I',
        img_off, len(spec['img']),
        spec['code_off'], spec['imem_size'],
        spec['data_off'], spec['dmem_size'],
        spec['patch_loc'], spec['sig_dmem'],
        spec['eng_mask'], spec['ucode_id'],
        spec['num_sigs'], spec['sig_size'],
        sigs_off,
    )

hdr = bytearray()
hdr.extend(b'OABL1\x00\x00\x00')                      # 0..7
hdr.extend(struct.pack('<3I', 1, arch_sass, total_len)) # 8..19
hdr.extend(pack_hs_spec(bl, bl_img_off, bl_sigs_off))   # 20..71
hdr.extend(struct.pack(
    '<6I',
    rb_img_off, len(rb['img']),
    rb['app_ver'], rb['manifest_off'], rb['data_off'], rb['code_off'],
))                                                      # 72..95
hdr.extend(pack_hs_spec(sc, sc_img_off, sc_sigs_off))   # 96..147
hdr.extend(b'\x00' * (160 - len(hdr)))                  # 148..159
assert len(hdr) == 160
buf[0:160] = hdr

out_path.parent.mkdir(parents=True, exist_ok=True)
out_path.write_bytes(buf)
print(
    f"OABL1 OK: arch={arch} (sass=0x{arch_sass:x}) total={total_len}B "
    f"booter_load={len(bl['img'])}B rmboot={len(rb['img'])}B "
    f"scrubber={len(sc['img']) if sc else 0}B -> {out_path}"
)
PY
fi

if [[ "$PACK_ONLY" == "1" ]]; then
  exit 0
fi

[[ -n "$OUT_IMG" ]] || { echo "mk_vfio_esp.sh: --out PATH is required unless --pack-only" >&2; exit 2; }
[[ -f "$EFI_BIN" ]] || { echo "mk_vfio_esp.sh: missing EFI binary: $EFI_BIN" >&2; exit 1; }
if [[ -n "$GSP_DAT" && ! -f "$GSP_DAT" ]]; then
  echo "mk_vfio_esp.sh: missing --gsp file: $GSP_DAT" >&2; exit 1
fi
if [[ -n "$BOOTER_BIN" && ! -f "$BOOTER_BIN" ]]; then
  echo "mk_vfio_esp.sh: missing --booter file: $BOOTER_BIN" >&2; exit 1
fi
if [[ -n "$SMOKE_CGP" && ! -f "$SMOKE_CGP" ]]; then
  echo "mk_vfio_esp.sh: missing --smoke file: $SMOKE_CGP" >&2; exit 1
fi

command -v mkfs.vfat >/dev/null 2>&1 || { echo "mk_vfio_esp.sh: mkfs.vfat not found on PATH" >&2; exit 1; }
command -v mmd >/dev/null 2>&1 || { echo "mk_vfio_esp.sh: mtools (mmd/mcopy) not found on PATH" >&2; exit 1; }
command -v mcopy >/dev/null 2>&1 || { echo "mk_vfio_esp.sh: mtools (mmd/mcopy) not found on PATH" >&2; exit 1; }

# Partition layout: LBA 0..2047 (1 MiB) GPT + alignment, LBA 2048..(end-34) FAT32 ESP, last 33 LBAs backup GPT.
TOTAL_SECTORS=$(( IMG_MIB * 2048 ))
PART_START=2048
PART_END=$(( TOTAL_SECTORS - 34 ))
PART_SECTORS=$(( PART_END - PART_START + 1 ))
PART_IMG="$WORK/esp_part.fat32"

echo "==> Formatting FAT32 ESP partition (${PART_SECTORS} sectors)"
truncate -s $(( PART_SECTORS * 512 )) "$PART_IMG"
mkfs.vfat -F 32 -n "OAOS_M2_ESP" "$PART_IMG" >/dev/null

mmd -i "$PART_IMG" ::/EFI ::/EFI/BOOT
mcopy -i "$PART_IMG" "$EFI_BIN" ::/EFI/BOOT/BOOTX64.EFI
if [[ -n "$GSP_DAT" ]]; then
  mcopy -i "$PART_IMG" "$GSP_DAT" ::/GSP.DAT
fi
if [[ -n "$BOOTER_BIN" ]]; then
  mcopy -i "$PART_IMG" "$BOOTER_BIN" ::/BOOTER.BIN
fi
if [[ -n "$SMOKE_CGP" ]]; then
  mcopy -i "$PART_IMG" "$SMOKE_CGP" ::/SMOKE.CGP
fi

echo "==> Wrapping FAT32 ESP inside UEFI GPT disk image ($OUT_IMG, ${IMG_MIB} MiB)"
mkdir -p "$(dirname "$OUT_IMG")"
python3 - "$OUT_IMG" "$PART_IMG" "$TOTAL_SECTORS" "$PART_START" "$PART_END" <<'PY'
import pathlib, struct, sys, uuid, zlib

out_path = pathlib.Path(sys.argv[1])
part_path = pathlib.Path(sys.argv[2])
total_lba = int(sys.argv[3])
part_start = int(sys.argv[4])
part_end = int(sys.argv[5])

def crc32_u32(b: bytes) -> int:
    return zlib.crc32(b) & 0xFFFFFFFF

# EFI System Partition Type GUID: C12A7328-F81F-11D2-BA4B-00A0C93EC93B (mixed-endian)
ESP_TYPE_GUID = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le
DISK_GUID = uuid.UUID("4f414f53-4d32-4750-5500-000000000001").bytes_le
PART_GUID = uuid.UUID("4f414f53-4d32-4750-5500-000000000002").bytes_le

# Protective MBR (LBA 0)
mbr = bytearray(512)
mbr_lba_cnt = min(total_lba - 1, 0xFFFFFFFF)
mbr[446:462] = struct.pack('<BBBBBBBBII', 0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF, 1, mbr_lba_cnt)
mbr[510:512] = b'\x55\xAA'

# Partition entry array: 128 entries * 128B = 16384B (32 LBAs)
entries = bytearray(128 * 128)
name_utf16 = "OAOS_M2_ESP".encode("utf-16le").ljust(72, b'\x00')
entries[0:128] = struct.pack(
    '<16s16sQQQ72s',
    ESP_TYPE_GUID,
    PART_GUID,
    part_start,
    part_end,
    0,
    name_utf16,
)
entries_crc = crc32_u32(entries)

def make_gpt_header(my_lba: int, alt_lba: int, part_entry_lba: int) -> bytes:
    hdr = bytearray(struct.pack(
        '<8sIIIIQQQQ16sQIII',
        b'EFI PART',
        0x00010000,
        92,
        0,
        0,
        my_lba,
        alt_lba,
        34,
        total_lba - 34,
        DISK_GUID,
        part_entry_lba,
        128,
        128,
        entries_crc,
    ))
    struct.pack_into('<I', hdr, 16, crc32_u32(hdr))
    return bytes(hdr).ljust(512, b'\x00')

pri_hdr = make_gpt_header(1, total_lba - 1, 2)
bak_hdr = make_gpt_header(total_lba - 1, 1, total_lba - 33)

with out_path.open('wb') as f:
    f.truncate(total_lba * 512)
    f.seek(0)
    f.write(mbr)
    f.write(pri_hdr)
    f.write(entries)
    f.seek(part_start * 512)
    with part_path.open('rb') as pf:
        while True:
            chunk = pf.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
    f.seek((total_lba - 33) * 512)
    f.write(entries)
    f.write(bak_hdr)

print(f"GPT ESP OK: {out_path} ({total_lba * 512 // (1024 * 1024)} MiB, ESP LBA {part_start}..{part_end})")
PY

echo "DONE: VFIO ESP disk ready at $OUT_IMG"
