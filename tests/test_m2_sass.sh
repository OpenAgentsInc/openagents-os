#!/usr/bin/env bash
# Firm reason: 5 (end-to-end verification harness running Coax mutation gates, negative SASS hazard refusals, real CUDA SM86/SM89 builds, and differential cuobjdump/nvdisasm slot checks)
# Usage:
#   tests/test_m2_sass.sh
#   CUDA_SSH_HOST=<cuda-host> tests/test_m2_sass.sh
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
build_dir="${BUILD_DIR:-$repo/build}"
packer="$build_dir/pack-coaxgpu"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

work="$(mktemp -d "/tmp/oaos-m2-sass.XXXXXX")"
trap 'rm -rf "$work"' EXIT

cd "$repo"

echo "==> [1/5] Checking #authority SASS audit policy (check + test + mutate == 0 survived)"
"$coax" check core/policy/sass-audit-policy.coax
"$coax" test core/policy/sass-audit-policy.coax
"$coax" mutate core/policy/sass-audit-policy.coax

echo "==> [2/5] Checking .coaxgpu format, pure-Coax ELF64 CUBIN packer, and smoke kernel"
"$coax" check bare/tools/coaxgpu_format.coax
"$coax" test bare/tools/coaxgpu_format.coax
"$coax" check bare/tools/pack_coaxgpu.coax --library
"$coax" test bare/tools/pack_coaxgpu.coax --library --only "ELF64"
"$coax" check bare/tools/smoke_kernel.coax
"$coax" test bare/tools/smoke_kernel.coax

echo "==> [3/5] Building native pack-coaxgpu binary"
OUT_DIR="$build_dir" COAX="$coax" "$repo/bare/tools/build.sh"

echo "==> [4/5] Verifying synthetic negative hazard refusals (raw SASS + full ELF64 CUBIN + tamper)"
python3 - "$packer" "$work" << 'PY'
import os, struct, subprocess, sys

packer, work = sys.argv[1], sys.argv[2]

def ctrl_hi(stall=2, no_yield=1, wr=7, rd=7, wait=0, reuse=0):
    return ((stall << 41) | (no_yield << 45) | (wr << 46) |
            (rd << 49) | (wait << 52) | (reuse << 58))

def insn(op, guard=7, hi_extra=0, lo_extra=0):
    lo = (op & 0xfff) | ((guard & 0xf) << 12) | lo_extra
    return struct.pack("<QQ", lo, hi_extra)

def bra_insn(disp, guard=7, ctrl=None):
    if ctrl is None:
        ctrl = ctrl_hi(5, 1, 7, 7, 0, 0)
    u = disp & ((1 << 50) - 1)
    lo = 0x947 | ((guard & 0xf) << 12) | ((u & 0xffffffff) << 32)
    hi = ((u >> 32) & 0x3ffff) | 0x03800000 | ctrl
    return struct.pack("<QQ", lo, hi)

NOP_OK = insn(0x918, 7, ctrl_hi(1, 1))
EXIT_OK = insn(0x94d, 7, ctrl_hi(5, 1))

def make_min_cubin(code_bytes, sm=86, kname=b"synth_kern"):
    shstr = b"\x00.shstrtab\x00.text." + kname + b"\x00"
    off_shstr = 64
    off_text = (off_shstr + len(shstr) + 15) & ~15
    off_shdr = (off_text + len(code_bytes) + 15) & ~15
    total = off_shdr + 3 * 64
    buf = bytearray(total)
    # ELF64 header
    buf[0:4] = b"\x7fELF"
    buf[4], buf[5], buf[6], buf[7], buf[8] = 2, 1, 1, 0x41, 8
    struct.pack_into("<HHI", buf, 16, 2, 190, 1)
    struct.pack_into("<QI", buf, 40, off_shdr, 0x06000004 | (sm << 8))
    struct.pack_into("<HHHH", buf, 52, 64, 0, 0, 64)
    struct.pack_into("<HH", buf, 60, 3, 1)
    buf[off_shstr:off_shstr+len(shstr)] = shstr
    buf[off_text:off_text+len(code_bytes)] = code_bytes
    # Sec 1: .shstrtab
    struct.pack_into("<IIQQQQIIQQ", buf, off_shdr + 64, 1, 3, 0, 0, off_shstr, len(shstr), 0, 0, 1, 0)
    # Sec 2: .text.<kname>
    name_off = 1 + len(b".shstrtab\x00")
    struct.pack_into("<IIQQQQIIQQ", buf, off_shdr + 128, name_off, 1, 6, 0, off_text, len(code_bytes), 0, 8 << 24, 128, 0)
    return bytes(buf)

cases = [
    ("reserved_wr6", insn(0x918, 7, ctrl_hi(2, 1, wr=6)) + EXIT_OK, "reserved_barrier"),
    ("reserved_rd6", NOP_OK + insn(0x94d, 7, ctrl_hi(5, 1, rd=6)), "reserved_barrier"),
    ("illegal_stall0_noyield", insn(0x918, 7, ctrl_hi(0, 1)) + EXIT_OK, "illegal_stall_yield"),
    ("illegal_stall13_noyield", insn(0x918, 7, ctrl_hi(13, 1)) + EXIT_OK, "illegal_stall_yield"),
    ("bra_oob_past", bra_insn(16) + EXIT_OK, "branch_out_of_bounds"),
    ("bra_oob_neg", bra_insn(-32) + EXIT_OK, "branch_out_of_bounds"),
    ("bra_misaligned", bra_insn(4) + EXIT_OK, "branch_misaligned"),
    ("xu_adjacent_mufu", insn(0x308, 7, ctrl_hi(4, 1, wr=3)) + insn(0x308, 7, ctrl_hi(4, 1, wr=3)) + EXIT_OK, "xu_barrier_reuse"),
    ("xu_loop_popc", insn(0x309, 7, ctrl_hi(4, 1, wr=2)) + bra_insn(-32, guard=0) + EXIT_OK, "xu_barrier_reuse"),
    ("missing_exit", NOP_OK + NOP_OK, "missing_exit"),
    ("unaligned_len", NOP_OK + b"\x00\x01\x02", "unaligned_size"),
    ("empty_kernel", b"", "empty_kernel"),
]

for name, blob, expect_err in cases:
    raw_path = os.path.join(work, f"neg_{name}.bin")
    with open(raw_path, "wb") as f:
        f.write(blob)
    r = subprocess.run([packer, "--audit-raw", raw_path, "--arch", "sm_86"],
                       capture_output=True, text=True)
    assert r.returncode != 0, f"FAIL: raw {name} unexpectedly passed: {r.stdout}"
    assert expect_err in r.stdout, f"FAIL: raw {name} expected {expect_err}, got: {r.stdout!r} / {r.stderr!r}"

    # Also verify full ELF64 CUBIN packing fails closed and writes NO output file
    cubin_path = os.path.join(work, f"neg_{name}.cubin")
    out_path = os.path.join(work, f"neg_{name}.coaxgpu")
    with open(cubin_path, "wb") as f:
        f.write(make_min_cubin(blob, sm=86))
    r2 = subprocess.run([packer, cubin_path, "-o", out_path, "--arch", "sm_86"],
                        capture_output=True, text=True)
    assert r2.returncode != 0, f"FAIL: cubin {name} unexpectedly packed: {r2.stdout}"
    assert not os.path.exists(out_path), f"FAIL: refused cubin {name} still created {out_path}"
    assert expect_err in r2.stdout, f"FAIL: cubin {name} expected {expect_err}, got: {r2.stdout!r}"

# Positive control: valid synthetic CUBIN packs, verifies, and refuses 1-bit tamper
good_blob = insn(0x308, 7, ctrl_hi(4, 1, wr=2)) + insn(0x308, 7, ctrl_hi(4, 1, wr=2, wait=4)) + EXIT_OK
good_cubin = os.path.join(work, "pos_good.cubin")
good_pack = os.path.join(work, "pos_good.coaxgpu")
with open(good_cubin, "wb") as f:
    f.write(make_min_cubin(good_blob, sm=89))
rp = subprocess.run([packer, good_cubin, "-o", good_pack, "--arch", "sm_89"], capture_output=True, text=True)
assert rp.returncode == 0, f"FAIL: good synthetic cubin refused: {rp.stdout} {rp.stderr}"
rv = subprocess.run([packer, "--verify", good_pack], capture_output=True, text=True)
assert rv.returncode == 0 and "VERIFY OK" in rv.stdout, f"FAIL: verify failed: {rv.stdout}"

# Flip 1 bit in packed payload -> --verify MUST refuse!
raw = bytearray(open(good_pack, "rb").read())
raw[-1] ^= 0x01
bad_pack = os.path.join(work, "pos_tampered.coaxgpu")
with open(bad_pack, "wb") as f:
    f.write(raw)
rt = subprocess.run([packer, "--verify", bad_pack], capture_output=True, text=True)
assert rt.returncode != 0, f"FAIL: tampered pack unexpectedly verified: {rt.stdout}"

print(f"PASS: all {len(cases)} synthetic negative hazard tests + ELF64 fail-closed + SHA-256 tamper refusal verified")
PY

echo "==> [5/5] Real CUDA SM86 & SM89 build + pack + audit + differential cuobjdump/nvdisasm verification"
pack_dir="$work/packs"
mkdir -p "$pack_dir"
KEEP_CUBINS=1 BUILD_DIR="$build_dir" COAX="$coax" "$repo/bare/tools/pack_qwen4.sh" "$pack_dir"

disasm_cubin() {
  local cubin="$1"
  local out_txt="$2"
  if [[ -n "${CUDA_SSH_HOST:-}" ]]; then
    local remote_dis='
set -euo pipefail
d="$(mktemp -d /tmp/oaos-m2-dis.XXXXXX)"
trap "rm -rf \"$d\"" EXIT
cat > "$d/in.cubin"
find_tool() {
  local name="$1" env_val="$2"
  if [[ -n "$env_val" && -x "$env_val" ]]; then printf "%s" "$env_val"; return 0; fi
  if command -v "$name" >/dev/null 2>&1; then command -v "$name"; return 0; fi
  for p in "${CUDA_TOOLKIT_PATH:-}/bin/$name" "${CUDA_HOME:-}/bin/$name" "/usr/local/cuda/bin/$name" /nix/store/*cuda_"$name"*/bin/"$name"; do
    if [[ -x "$p" ]]; then printf "%s" "$p"; return 0; fi
  done
  return 1
}
cuobj="$(find_tool cuobjdump "${CUOBJDUMP:-}")" || { echo "remote cuobjdump not found" >&2; exit 2; }
nvdis="$(find_tool nvdisasm "${NVDISASM:-}")" || { echo "remote nvdisasm not found" >&2; exit 2; }
export PATH="$(dirname "$nvdis"):$PATH"
"$cuobj" --dump-sass "$d/in.cubin"
'
    ssh -o ConnectTimeout=15 -o BatchMode=yes "$CUDA_SSH_HOST" \
      "bash -c $(printf '%q' "$remote_dis")" < "$cubin" > "$out_txt"
  else
    local cuobj="${CUOBJDUMP:-}" nvdis="${NVDISASM:-}"
    if [[ -z "$cuobj" ]]; then
      if command -v cuobjdump >/dev/null 2>&1; then cuobj="$(command -v cuobjdump)"
      else
        for p in "${CUDA_TOOLKIT_PATH:-}/bin/cuobjdump" "${CUDA_HOME:-}/bin/cuobjdump" /usr/local/cuda/bin/cuobjdump /nix/store/*cuda_cuobjdump*/bin/cuobjdump; do
          [[ -x "$p" ]] && { cuobj="$p"; break; }
        done
      fi
    fi
    if [[ -z "$nvdis" ]]; then
      if command -v nvdisasm >/dev/null 2>&1; then nvdis="$(command -v nvdisasm)"
      else
        for p in "${CUDA_TOOLKIT_PATH:-}/bin/nvdisasm" "${CUDA_HOME:-}/bin/nvdisasm" /usr/local/cuda/bin/nvdisasm /nix/store/*cuda_nvdisasm*/bin/nvdisasm; do
          [[ -x "$p" ]] && { nvdis="$p"; break; }
        done
      fi
    fi
    [[ -x "$cuobj" && -x "$nvdis" ]] || { echo "error: cuobjdump and nvdisasm required for differential verification" >&2; exit 2; }
    PATH="$(dirname "$nvdis"):$PATH" "$cuobj" --dump-sass "$cubin" > "$out_txt"
  fi
}

for target in smoke qwen4; do
  for tag in sm86 sm89; do
    cubin="$pack_dir/${target}-${tag}.cubin"
    pack="$pack_dir/${target}-${tag}.coaxgpu"
    dis_txt="$work/${target}-${tag}.sass.txt"
    hex_txt="$work/${target}-${tag}.packhex.txt"

    echo "==> Differential check: ${target} (${tag})"
    "$packer" --inspect "$pack" | head -n 8
    disasm_cubin "$cubin" "$dis_txt"
    "$packer" --dump-hex "$pack" > "$hex_txt"

    python3 - "${target}-${tag}" "$dis_txt" "$hex_txt" << 'PY'
import re, sys

label, dis_path, hex_path = sys.argv[1], sys.argv[2], sys.argv[3]

# 1) Parse NVIDIA cuobjdump --dump-sass output:
#    Function : <name>
#    /*0000*/  ...  /* 0x<lo_hex> */
#                   /* 0x<hi_hex> */
dis_kernels = {}
cur_fn = None
pending_slot = None
re_fn = re.compile(r"^\s*Function\s*:\s*(\S+)\s*$")
re_lo = re.compile(r"/\*([0-9a-fA-F]+)\*/.*/\*\s*0x([0-9a-fA-F]{16})\s*\*/")
re_hi = re.compile(r"^\s*/\*\s*0x([0-9a-fA-F]{16})\s*\*/\s*$")

with open(dis_path, "r", encoding="utf-8", errors="replace") as f:
    for line in f:
        m_fn = re_fn.match(line)
        if m_fn:
            assert pending_slot is None, f"{label}: dangling lo word before {m_fn.group(1)}"
            cur_fn = m_fn.group(1)
            dis_kernels[cur_fn] = []
            continue
        if cur_fn is None:
            continue
        m_lo = re_lo.search(line)
        if m_lo:
            assert pending_slot is None, f"{label}: consecutive lo word in {cur_fn} at {m_lo.group(1)}"
            pending_slot = (int(m_lo.group(1), 16), int(m_lo.group(2), 16))
            continue
        if pending_slot is not None:
            m_hi = re_hi.match(line)
            if m_hi:
                off, lo = pending_slot
                hi = int(m_hi.group(1), 16)
                dis_kernels[cur_fn].append((off, lo, hi))
                pending_slot = None

assert pending_slot is None, f"{label}: truncated trailing instruction in cuobjdump output"

# 2) Parse pack-coaxgpu --dump-hex output:
#    KERNEL <name> <slots> <bytes>
#    SLOT <dec_offset> 0x<lo_hex> 0x<hi_hex>
pack_kernels = {}
cur_fn = None
with open(hex_path, "r", encoding="utf-8") as f:
    for line in f:
        parts = line.split()
        if not parts:
            continue
        if parts[0] == "KERNEL":
            cur_fn = parts[1]
            pack_kernels[cur_fn] = []
        elif parts[0] == "SLOT":
            pack_kernels[cur_fn].append((int(parts[1]), int(parts[2], 16), int(parts[3], 16)))

assert dis_kernels, f"{label}: cuobjdump parsed 0 kernels!"
assert set(dis_kernels.keys()) == set(pack_kernels.keys()), (
    f"{label}: kernel set mismatch! dis={sorted(dis_kernels.keys())} pack={sorted(pack_kernels.keys())}"
)

total_slots = 0
for kname in sorted(dis_kernels.keys()):
    d_slots = dis_kernels[kname]
    p_slots = pack_kernels[kname]
    assert len(d_slots) == len(p_slots), (
        f"{label}/{kname}: slot count mismatch cuobjdump={len(d_slots)} pack={len(p_slots)}"
    )
    for idx, (ds, ps) in enumerate(zip(d_slots, p_slots)):
        if ds != ps:
            raise AssertionError(
                f"{label}/{kname} slot {idx}: cuobjdump=(off={ds[0]:#x}, lo={ds[1]:#018x}, hi={ds[2]:#018x}) "
                f"!= pack=(off={ps[0]:#x}, lo={ps[1]:#018x}, hi={ps[2]:#018x})"
            )
    total_slots += len(p_slots)

print(
    f"DIFF PASS [{label}]: {len(pack_kernels)} kernels, {total_slots} instruction slots, "
    f"{total_slots * 16} bytes — 100% EXACT agreement with cuobjdump/nvdisasm!"
)
PY
  done
done

echo "ALL M2 SASS PACKER, #AUTHORITY MUTATION, AND DIFFERENTIAL DISASSEMBLER CHECKS PASSED"
