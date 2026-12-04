#!/usr/bin/env bash
# Firm reason: 5 (thin offline build pipeline invoking coax cuda, NVIDIA nvcc -cubin, and compiled build/pack-coaxgpu)
# Compiles smoke_kernel.coax and vendor/psionic/psionic/lib/qwen4/kernels-cuda.coax
# for SM86 and SM89, extracts and audits every SASS kernel via #authority
# core/policy/sass-audit-policy.coax, and writes verified `.coaxgpu` packs:
#   <OUT_DIR>/smoke-sm86.coaxgpu
#   <OUT_DIR>/smoke-sm89.coaxgpu
#   <OUT_DIR>/qwen4-sm86.coaxgpu
#   <OUT_DIR>/qwen4-sm89.coaxgpu
#
# Usage:
#   bare/tools/pack_qwen4.sh [OUT_DIR]
#   CUDA_SSH_HOST=<remote-cuda-host> bare/tools/pack_qwen4.sh [OUT_DIR]
#   KEEP_CUBINS=1 bare/tools/pack_qwen4.sh [OUT_DIR]
set -euo pipefail

repo="$(cd "$(dirname "$0")/../.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
out_dir="${1:-${OUT_DIR:-$repo/build/coaxgpu}}"
build_dir="${BUILD_DIR:-$repo/build}"
packer="$build_dir/pack-coaxgpu"
arches="${ARCHES:-sm_86 sm_89}"
targets="${TARGETS:-smoke qwen4}"
keep_cubins="${KEEP_CUBINS:-0}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

mkdir -p "$out_dir" "$build_dir"

# Ensure native pack-coaxgpu binary is built and up to date
if [[ ! -x "$packer" || "$repo/bare/tools/pack_coaxgpu.coax" -nt "$packer" \
   || "$repo/bare/tools/coaxgpu_format.coax" -nt "$packer" \
   || "$repo/core/policy/sass-audit-policy.coax" -nt "$packer" ]]; then
  OUT_DIR="$build_dir" COAX="$coax" "$repo/bare/tools/build.sh"
fi

work="$(mktemp -d "${TMPDIR:-/tmp}/oaos-pack-qwen4.XXXXXX")"
trap 'rm -rf "$work"' EXIT

# Normalize coax cuda output for nvcc (use standard <stdint.h> instead of inline typedefs)
prep_cu_for_nvcc() {
  local raw_cu="$1"
  local fixed_cu="$2"
  python3 - "$raw_cu" "$fixed_cu" << 'PY'
import sys
src_path, dst_path = sys.argv[1], sys.argv[2]
with open(src_path, "r", encoding="utf-8") as f:
    lines = f.readlines()
out = ["#include <stdint.h>\n"]
for ln in lines:
    if ln.startswith((
        "typedef signed char int8_t;",
        "typedef unsigned char uint8_t;",
        "#define INT64_",
        "#define UINT64_",
    )):
        continue
    if "mma.sync.aligned.m16n8k16.row.col.f32.bf16.bf16.f32" in ln:
        out.append("#if defined(__CUDA_ARCH__) && __CUDA_ARCH__ >= 800\n")
        out.append(ln)
        out.append("#else\n__trap();\n#endif\n")
    else:
        out.append(ln)
with open(dst_path, "w", encoding="utf-8") as f:
    f.writelines(out)
PY
}

resolve_local_nvcc() {
  local cand="${NVCC:-}"
  if [[ -z "$cand" ]]; then
    if command -v nvcc >/dev/null 2>&1; then
      cand="$(command -v nvcc)"
    elif [[ -n "${CUDA_TOOLKIT_PATH:-}" && -x "${CUDA_TOOLKIT_PATH}/bin/nvcc" ]]; then
      cand="${CUDA_TOOLKIT_PATH}/bin/nvcc"
    elif [[ -n "${CUDA_HOME:-}" && -x "${CUDA_HOME}/bin/nvcc" ]]; then
      cand="${CUDA_HOME}/bin/nvcc"
    elif [[ -x "/usr/local/cuda/bin/nvcc" ]]; then
      cand="/usr/local/cuda/bin/nvcc"
    fi
  fi
  if [[ -z "$cand" || ! -x "$cand" ]]; then
    return 1
  fi
  if command -v readlink >/dev/null 2>&1; then
    local resolved
    resolved="$(readlink -f "$cand" 2>/dev/null || true)"
    if [[ -n "$resolved" && -x "$resolved" ]]; then
      cand="$resolved"
    fi
  fi
  printf '%s' "$cand"
}

compile_cubin_local() {
  local fixed_cu="$1"
  local arch="$2"
  local cubin_out="$3"
  local nvcc_bin
  nvcc_bin="$(resolve_local_nvcc)" || {
    echo "error: nvcc not found locally (install CUDA toolkit or set NVCC / CUDA_SSH_HOST)" >&2
    exit 1
  }
  local nvcc_flags=(-cubin --fmad=false --prec-div=true --prec-sqrt=true --ftz=false --std=c++17)
  local nvcc_root
  nvcc_root="$(cd "$(dirname "$nvcc_bin")/.." && pwd)"
  if [[ ! -f "$nvcc_root/include/cuda_runtime.h" && -n "${CUDA_TOOLKIT_PATH:-}" && -f "${CUDA_TOOLKIT_PATH}/include/cuda_runtime.h" ]]; then
    nvcc_flags+=(-I"${CUDA_TOOLKIT_PATH}/include")
  fi
  "$nvcc_bin" "${nvcc_flags[@]}" -arch="$arch" "$fixed_cu" -o "$cubin_out"
}

# Compile a .cu file into all requested arches (in parallel when remote or local)
compile_target_cubins() {
  local name="$1"
  local fixed_cu="$2"
  local cubin_dir="$3"

  if [[ -n "${CUDA_SSH_HOST:-}" ]]; then
    echo "==> [$name] compiling ($arches) via CUDA_SSH_HOST=${CUDA_SSH_HOST}"
    local remote_script='
set -euo pipefail
d="$(mktemp -d /tmp/oaos-m2-sass.XXXXXX)"
trap "rm -rf \"$d\"" EXIT
cat > "$d/kernel.cu"
nvcc_bin="${NVCC:-}"
if [[ -z "$nvcc_bin" ]]; then
  if command -v nvcc >/dev/null 2>&1; then nvcc_bin="$(command -v nvcc)"
  elif [[ -n "${CUDA_TOOLKIT_PATH:-}" && -x "${CUDA_TOOLKIT_PATH}/bin/nvcc" ]]; then nvcc_bin="${CUDA_TOOLKIT_PATH}/bin/nvcc"
  elif [[ -n "${CUDA_HOME:-}" && -x "${CUDA_HOME}/bin/nvcc" ]]; then nvcc_bin="${CUDA_HOME}/bin/nvcc"
  elif [[ -x "/usr/local/cuda/bin/nvcc" ]]; then nvcc_bin="/usr/local/cuda/bin/nvcc"
  fi
fi
[[ -n "$nvcc_bin" && -x "$nvcc_bin" ]] || { echo "remote nvcc not found" >&2; exit 1; }
resolved="$(readlink -f "$nvcc_bin" 2>/dev/null || true)"
[[ -n "$resolved" && -x "$resolved" ]] && nvcc_bin="$resolved"
nvcc_flags=(-cubin --fmad=false --prec-div=true --prec-sqrt=true --ftz=false --std=c++17)
nvcc_root="$(cd "$(dirname "$nvcc_bin")/.." && pwd)"
if [[ ! -f "$nvcc_root/include/cuda_runtime.h" && -n "${CUDA_TOOLKIT_PATH:-}" && -f "${CUDA_TOOLKIT_PATH}/include/cuda_runtime.h" ]]; then
  nvcc_flags+=(-I"${CUDA_TOOLKIT_PATH}/include")
fi
pids=()
for arch in "$@"; do
  "$nvcc_bin" "${nvcc_flags[@]}" -arch="$arch" "$d/kernel.cu" -o "$d/${arch}.cubin" >&2 &
  pids+=($!)
done
failed=0
for p in "${pids[@]}"; do
  if ! wait "$p"; then failed=1; fi
done
[[ "$failed" -eq 0 ]] || exit 1
tar -cf - -C "$d" $(for a in "$@"; do printf "%s.cubin " "$a"; done)
'
    # shellcheck disable=SC2086
    ssh -o ConnectTimeout=15 -o BatchMode=yes "$CUDA_SSH_HOST" \
      "bash -c $(printf '%q' "$remote_script") _ $arches" \
      < "$fixed_cu" \
      | tar -xf - -C "$cubin_dir"
    for arch in $arches; do
      mv "$cubin_dir/${arch}.cubin" "$cubin_dir/${name}-${arch}.cubin"
    done
  else
    echo "==> [$name] compiling ($arches) locally with nvcc"
    local pids=()
    for arch in $arches; do
      compile_cubin_local "$fixed_cu" "$arch" "$cubin_dir/${name}-${arch}.cubin" &
      pids+=($!)
    done
    local failed=0
    for p in "${pids[@]}"; do
      if ! wait "$p"; then failed=1; fi
    done
    [[ "$failed" -eq 0 ]] || { echo "error: local nvcc compilation failed for $name" >&2; exit 1; }
  fi
}

pack_one_target() {
  local name="$1"
  local src_coax="$2"
  local raw_cu="$work/${name}-raw.cu"
  local fixed_cu="$work/${name}.cu"
  local cubin_dir="$work/cubins-${name}"
  mkdir -p "$cubin_dir"

  echo "==> [$name] emitting CUDA C via coax cuda ($src_coax)"
  (
    cd "$repo"
    "$coax" cuda "$src_coax" --pkg "coax=$repo/vendor/coax/coax/lib" --release > "$raw_cu"
  )
  prep_cu_for_nvcc "$raw_cu" "$fixed_cu"
  compile_target_cubins "$name" "$fixed_cu" "$cubin_dir"

  for arch in $arches; do
    local tag="${arch/_/}" # sm_86 -> sm86
    local cubin="$cubin_dir/${name}-${arch}.cubin"
    local pack_out="$out_dir/${name}-${tag}.coaxgpu"
    echo "==> [$name/$arch] packing & auditing -> $pack_out"
    "$packer" "$cubin" -o "$pack_out" --arch "$arch"
    "$packer" --verify "$pack_out"
    if [[ "$keep_cubins" == "1" ]]; then
      cp "$cubin" "$out_dir/${name}-${tag}.cubin"
    fi
  done
}

for tgt in $targets; do
  case "$tgt" in
    smoke)
      pack_one_target smoke "bare/tools/smoke_kernel.coax"
      ;;
    qwen4)
      pack_one_target qwen4 "vendor/psionic/psionic/lib/qwen4/kernels-cuda.coax"
      ;;
    *)
      echo "error: unknown target '$tgt' (expected smoke or qwen4)" >&2
      exit 2
      ;;
  esac
done

echo "ALL PACKS BUILT & VERIFIED IN $out_dir"
ls -lh "$out_dir"/*.coaxgpu
