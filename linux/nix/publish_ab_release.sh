#!/usr/bin/env bash
# Firm reason: 5 (release publisher orchestrating Nix image.repart artifact extraction, xz compression, SHA256SUMS generation, and real GPG + OpenSSL Ed25519 cryptographic signing for systemd-sysupdate A/B HTTP channels)
set -euo pipefail

usage() {
  cat <<'EOF'
usage:
  publish_ab_release.sh init-keys --key-dir DIR [--gpg-bin PATH] [--openssl-bin PATH]

  publish_ab_release.sh publish \
    --version X.Y.Z \
    --out-dir CHANNEL_DIR \
    --key-dir KEY_DIR \
    (--raw-image DISK.raw | --uki FILE (--root-raw FILE | --root-xz FILE) | --build-flake NIX_DIR) \
    [--host-file HOST.json] [--channel stable] [--boot-tries 3] \
    [--xz-level 1] [--append] \
    [--gpg-bin PATH] [--openssl-bin PATH] [--xz-bin PATH] \
    [--sfdisk-bin PATH] [--mcopy-bin PATH] [--mdir-bin PATH]

Publishes a cryptographically signed systemd-sysupdate A/B HTTP channel layout:
  openagents-os_<ver>.efi               (Type #2 UKI for 10-uki.transfer)
  openagents-os_<ver>.root.raw.xz       (ext4 rootfs for 20-root.transfer)
  SHA256SUMS                            (sha256sum manifest for systemd-sysupdate)
  SHA256SUMS.gpg                        (GPG Ed25519 detached signature)
  manifest.json                         (openagents.os.release.v1 signed manifest)
  manifest.json.sig                     (RFC 8032 Ed25519 hex signature over manifest.json)
  openagents-os_<ver>.manifest.json     (versioned copy of manifest.json)
  openagents-os_<ver>.manifest.json.sig (versioned copy of manifest.json.sig)
EOF
}

if [[ $# -lt 1 ]]; then
  usage >&2
  exit 2
fi

SUBCMD="$1"
shift

if [[ "$SUBCMD" == "--help" || "$SUBCMD" == "-h" ]]; then
  usage
  exit 0
fi

GPG_BIN="${GPG_BIN:-$(command -v gpg || true)}"
OPENSSL_BIN="${OPENSSL_BIN:-$(command -v openssl || true)}"
XZ_BIN="${XZ_BIN:-$(command -v xz || true)}"
SFDISK_BIN="${SFDISK_BIN:-$(command -v sfdisk || true)}"
MCOPY_BIN="${MCOPY_BIN:-$(command -v mcopy || true)}"
MDIR_BIN="${MDIR_BIN:-$(command -v mdir || true)}"
SHA256_BIN=""
if command -v sha256sum >/dev/null 2>&1; then
  SHA256_BIN="sha256sum"
elif command -v shasum >/dev/null 2>&1; then
  SHA256_BIN="shasum -a 256"
fi

sha256_of_file() {
  local f="$1"
  if [[ "$SHA256_BIN" == "sha256sum" ]]; then
    sha256sum "$f" | awk '{print $1}'
  else
    shasum -a 256 "$f" | awk '{print $1}'
  fi
}

die() {
  echo "publish_ab_release.sh: $*" >&2
  exit 1
}

require_bin() {
  local name="$1"
  local path="$2"
  [[ -n "$path" && -x "$path" ]] || die "required tool '$name' not found (pass --${name}-bin or put on PATH)"
}

validate_semver() {
  local v="$1"
  [[ "$v" =~ ^(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})$ ]] \
    || die "invalid semver '$v' (expected canonical major.minor.patch)"
}

validate_channel() {
  local c="$1"
  [[ "$c" =~ ^[a-z0-9]([a-z0-9-]{0,30}[a-z0-9])?$ ]] \
    || die "invalid channel '$c' (expected 1..32 chars from [a-z0-9-])"
}

KEY_DIR=""
VERSION=""
OUT_DIR=""
CHANNEL="stable"
BOOT_TRIES="3"
XZ_LEVEL="1"
APPEND="0"
RAW_IMAGE=""
UKI_SRC=""
ROOT_RAW_SRC=""
ROOT_XZ_SRC=""
BUILD_FLAKE=""
HOST_FILE=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --key-dir) KEY_DIR="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --channel) CHANNEL="$2"; shift 2 ;;
    --boot-tries) BOOT_TRIES="$2"; shift 2 ;;
    --xz-level) XZ_LEVEL="$2"; shift 2 ;;
    --append) APPEND="1"; shift ;;
    --raw-image) RAW_IMAGE="$2"; shift 2 ;;
    --uki) UKI_SRC="$2"; shift 2 ;;
    --root-raw) ROOT_RAW_SRC="$2"; shift 2 ;;
    --root-xz) ROOT_XZ_SRC="$2"; shift 2 ;;
    --build-flake) BUILD_FLAKE="$2"; shift 2 ;;
    --host-file) HOST_FILE="$2"; shift 2 ;;
    --gpg-bin) GPG_BIN="$2"; shift 2 ;;
    --openssl-bin) OPENSSL_BIN="$2"; shift 2 ;;
    --xz-bin) XZ_BIN="$2"; shift 2 ;;
    --sfdisk-bin) SFDISK_BIN="$2"; shift 2 ;;
    --mcopy-bin) MCOPY_BIN="$2"; shift 2 ;;
    --mdir-bin) MDIR_BIN="$2"; shift 2 ;;
    --help|-h) usage; exit 0 ;;
    *) die "unknown option: $1" ;;
  esac
done

# ---------------------------------------------------------------------------
# Subcommand: init-keys
# ---------------------------------------------------------------------------
if [[ "$SUBCMD" == "init-keys" ]]; then
  [[ -n "$KEY_DIR" ]] || die "init-keys requires --key-dir DIR"
  require_bin gpg "$GPG_BIN"
  require_bin openssl "$OPENSSL_BIN"

  mkdir -p "$KEY_DIR/gnupg"
  chmod 700 "$KEY_DIR/gnupg"

  # 1. Real GPG Ed25519 keypair + binary OpenPGP public keyring for systemd-sysupdate
  GNUPGHOME="$KEY_DIR/gnupg" "$GPG_BIN" --batch --generate-key <<'EOF'
%echo Generating OpenAgents OS Release Signing Key (Ed25519)
%no-protection
Key-Type: EdDSA
Key-Curve: ed25519
Name-Real: OpenAgents OS Release Signing Key
Name-Email: releases@openagents.com
Expire-Date: 0
%commit
EOF
  GNUPGHOME="$KEY_DIR/gnupg" "$GPG_BIN" --export releases@openagents.com > "$KEY_DIR/import-pubring.gpg"
  [[ -s "$KEY_DIR/import-pubring.gpg" ]] || die "failed to export GPG public keyring"

  # Clean ephemeral gpg-agent sockets so key dir can be copied cleanly
  GNUPGHOME="$KEY_DIR/gnupg" "${GPG_BIN%gpg}gpgconf" --kill gpg-agent 2>/dev/null || true
  rm -f "$KEY_DIR/gnupg"/S.gpg-agent* 2>/dev/null || true

  # 2. Real OpenSSL Ed25519 keypair + raw 32-byte public key hex for pure-Coax oa-update
  "$OPENSSL_BIN" genpkey -algorithm ED25519 -out "$KEY_DIR/release-ed25519.key.pem"
  chmod 600 "$KEY_DIR/release-ed25519.key.pem"
  "$OPENSSL_BIN" pkey -in "$KEY_DIR/release-ed25519.key.pem" -pubout -out "$KEY_DIR/release-ed25519.pub.pem"
  der_hex="$("$OPENSSL_BIN" pkey -in "$KEY_DIR/release-ed25519.key.pem" -pubout -outform DER | od -An -tx1 | tr -d ' \n')"
  [[ "${#der_hex}" -eq 88 ]] || die "unexpected Ed25519 SPKI DER length (${#der_hex} hex chars; expected 88)"
  pub_hex="${der_hex:24:64}"
  [[ "${#pub_hex}" -eq 64 ]] || die "failed to extract 32-byte Ed25519 public key hex"
  printf '%s\n' "$pub_hex" > "$KEY_DIR/release-ed25519.pub.hex"

  echo "Initialized OpenAgents OS release signing keys in $KEY_DIR:"
  echo "  GPG public keyring: $KEY_DIR/import-pubring.gpg"
  echo "  Ed25519 pubkey hex: $pub_hex"
  exit 0
fi

if [[ "$SUBCMD" != "publish" ]]; then
  die "unknown subcommand '$SUBCMD' (expected init-keys or publish)"
fi

# ---------------------------------------------------------------------------
# Subcommand: publish
# ---------------------------------------------------------------------------
[[ -n "$VERSION" ]] || die "publish requires --version X.Y.Z"
[[ -n "$OUT_DIR" ]] || die "publish requires --out-dir DIR"
[[ -n "$KEY_DIR" ]] || die "publish requires --key-dir DIR"
validate_semver "$VERSION"
validate_channel "$CHANNEL"
[[ "$BOOT_TRIES" =~ ^[0-9]+$ && "$BOOT_TRIES" -ge 1 && "$BOOT_TRIES" -le 10 ]] \
  || die "invalid --boot-tries '$BOOT_TRIES' (expected 1..10)"

require_bin gpg "$GPG_BIN"
require_bin openssl "$OPENSSL_BIN"
[[ -n "$SHA256_BIN" ]] || die "missing sha256sum/shasum"

[[ -d "$KEY_DIR/gnupg" ]] || die "missing GPG home at $KEY_DIR/gnupg (run init-keys first)"
[[ -f "$KEY_DIR/import-pubring.gpg" ]] || die "missing $KEY_DIR/import-pubring.gpg"
[[ -f "$KEY_DIR/release-ed25519.key.pem" ]] || die "missing $KEY_DIR/release-ed25519.key.pem"
[[ -f "$KEY_DIR/release-ed25519.pub.pem" ]] || die "missing $KEY_DIR/release-ed25519.pub.pem"
[[ -f "$KEY_DIR/release-ed25519.pub.hex" ]] || die "missing $KEY_DIR/release-ed25519.pub.hex"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/oa-publish-ab.XXXXXX")"
cleanup() {
  rm -rf "$WORK"
}
trap cleanup EXIT

# Optional Nix flake appliance build mode
if [[ -n "$BUILD_FLAKE" ]]; then
  command -v nix >/dev/null 2>&1 || die "--build-flake requires nix on PATH"
  flake_abs="$(cd "$BUILD_FLAKE" && pwd -P)"
  host_abs=""
  if [[ -n "$HOST_FILE" ]]; then
    host_abs="$(cd "$(dirname "$HOST_FILE")" && pwd -P)/$(basename "$HOST_FILE")"
  else
    host_abs="$flake_abs/fixtures/workstation.json"
  fi
  cat > "$WORK/build-release.nix" <<EOF
let
  flake = builtins.getFlake "path:${flake_abs}";
  sys = flake.lib.mkApplianceSystem {
    hostFile = ${host_abs};
    version = "${VERSION}";
    extraModules = [
      {
        openagentsOs.image.releaseChannel = "${CHANNEL}";
        openagentsOs.image.releasePubringFile = ${KEY_DIR}/import-pubring.gpg;
        openagentsOs.image.releaseEd25519PubkeyFile = ${KEY_DIR}/release-ed25519.pub.hex;
      }
    ];
  };
in
sys.config.system.build.image
EOF
  img_out="$(timeout 900 nix build --no-link --print-out-paths --impure -f "$WORK/build-release.nix" | tail -n 1)"
  RAW_IMAGE="$(find "$img_out" -maxdepth 2 -name '*.raw' | head -n 1)"
  [[ -f "$RAW_IMAGE" ]] || die "no .raw image produced by flake build in $img_out"
fi

mkdir -p "$OUT_DIR"
UKI_NAME="openagents-os_${VERSION}.efi"
ROOT_NAME="openagents-os_${VERSION}.root.raw.xz"
UKI_DEST="$OUT_DIR/$UKI_NAME"
ROOT_DEST="$OUT_DIR/$ROOT_NAME"

# Extract UKI + ext4 rootfs partition from a full image.repart .raw disk image
if [[ -n "$RAW_IMAGE" ]]; then
  [[ -f "$RAW_IMAGE" ]] || die "raw image not found: $RAW_IMAGE"
  require_bin sfdisk "$SFDISK_BIN"
  require_bin mcopy "$MCOPY_BIN"
  require_bin mdir "$MDIR_BIN"
  require_bin xz "$XZ_BIN"

  read -r esp_off root_start root_size sec_size < <(
    python3 - "$SFDISK_BIN" "$RAW_IMAGE" "$VERSION" <<'PY'
import json, subprocess, sys
sfdisk_bin, raw_img, ver = sys.argv[1], sys.argv[2], sys.argv[3]
out = subprocess.check_output([sfdisk_bin, "-J", raw_img], text=True)
pt = json.loads(out)["partitiontable"]
sec = int(pt.get("sectorsize", 512))
esp_off = None
root_part = None
want_label = f"openagents-os_{ver}"
for p in pt["partitions"]:
    name = p.get("name") or ""
    ptype = (p.get("type") or "").upper()
    if name.upper() == "OA-ESP" or ptype == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B":
        esp_off = int(p["start"]) * sec
    if name == want_label or (root_part is None and ptype == "4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709"):
        root_part = (int(p["start"]), int(p["size"]))
if esp_off is None or root_part is None:
    sys.stderr.write("failed to locate ESP and root partition in raw image\n")
    sys.exit(1)
print(esp_off, root_part[0], root_part[1], sec)
PY
  )

  esp_img="${RAW_IMAGE}@@${esp_off}"
  esp_uki_entry="$(MTOOLS_SKIP_CHECK=1 "$MDIR_BIN" -b -i "$esp_img" ::/EFI/Linux \
    | grep -E "openagents-os_${VERSION}(\+[0-9]+(-[0-9]+)?)?\.efi$" | head -n 1 || true)"
  [[ -n "$esp_uki_entry" ]] || die "could not locate openagents-os_${VERSION}*.efi in ESP /EFI/Linux"
  MTOOLS_SKIP_CHECK=1 "$MCOPY_BIN" -o -i "$esp_img" "$esp_uki_entry" "$UKI_DEST"
  chmod 0644 "$UKI_DEST"

  # Extract exact ext4 root partition and compress directly to .root.raw.xz
  dd if="$RAW_IMAGE" bs="$sec_size" skip="$root_start" count="$root_size" status=none \
    | "$XZ_BIN" -T0 "-${XZ_LEVEL}" -c > "$ROOT_DEST"
else
  [[ -n "$UKI_SRC" && -f "$UKI_SRC" ]] || die "publish requires --raw-image, --build-flake, or --uki + (--root-raw | --root-xz)"
  cp -f "$UKI_SRC" "$UKI_DEST"
  chmod 0644 "$UKI_DEST"
  if [[ -n "$ROOT_XZ_SRC" ]]; then
    [[ -f "$ROOT_XZ_SRC" ]] || die "root xz not found: $ROOT_XZ_SRC"
    cp -f "$ROOT_XZ_SRC" "$ROOT_DEST"
    chmod 0644 "$ROOT_DEST"
  elif [[ -n "$ROOT_RAW_SRC" ]]; then
    [[ -f "$ROOT_RAW_SRC" ]] || die "root raw not found: $ROOT_RAW_SRC"
    require_bin xz "$XZ_BIN"
    "$XZ_BIN" -T0 "-${XZ_LEVEL}" -c "$ROOT_RAW_SRC" > "$ROOT_DEST"
  else
    die "publish with --uki requires either --root-raw or --root-xz"
  fi
fi

UKI_SHA="$(sha256_of_file "$UKI_DEST")"
ROOT_SHA="$(sha256_of_file "$ROOT_DEST")"
PUBKEY_HEX="$(tr -d '[:space:]' < "$KEY_DIR/release-ed25519.pub.hex")"
[[ "${#UKI_SHA}" -eq 64 && "${#ROOT_SHA}" -eq 64 && "${#PUBKEY_HEX}" -eq 64 ]] \
  || die "unexpected digest or pubkey length"

# Build deterministic SHA256SUMS (supports --append to retain prior versions)
SUMS_TMP="$WORK/SHA256SUMS.unsorted"
: > "$SUMS_TMP"
if [[ "$APPEND" == "1" && -f "$OUT_DIR/SHA256SUMS" ]]; then
  grep -Ev "  (${UKI_NAME}|${ROOT_NAME})$" "$OUT_DIR/SHA256SUMS" >> "$SUMS_TMP" || true
fi
printf '%s  %s\n' "$UKI_SHA" "$UKI_NAME" >> "$SUMS_TMP"
printf '%s  %s\n' "$ROOT_SHA" "$ROOT_NAME" >> "$SUMS_TMP"
LC_ALL=C sort -k2,2 "$SUMS_TMP" > "$OUT_DIR/SHA256SUMS"
SUMS_SHA="$(sha256_of_file "$OUT_DIR/SHA256SUMS")"

# Cryptographically sign SHA256SUMS with GPG (detached signature for systemd-sysupdate)
WORK_GPG="$WORK/gnupg"
cp -R "$KEY_DIR/gnupg" "$WORK_GPG"
chmod 700 "$WORK_GPG"
rm -f "$WORK_GPG"/S.gpg-agent* 2>/dev/null || true
GNUPGHOME="$WORK_GPG" "$GPG_BIN" --batch --yes --sign --detach-sign \
  --output "$OUT_DIR/SHA256SUMS.gpg" "$OUT_DIR/SHA256SUMS"

# Self-verify GPG detached signature against binary public keyring
VERIFY_GPG="$WORK/verify-gpg"
mkdir -p "$VERIFY_GPG"
chmod 700 "$VERIFY_GPG"
GNUPGHOME="$VERIFY_GPG" "$GPG_BIN" --batch --no-default-keyring \
  --keyring "$KEY_DIR/import-pubring.gpg" \
  --verify "$OUT_DIR/SHA256SUMS.gpg" "$OUT_DIR/SHA256SUMS" >/dev/null 2>&1 \
  || die "GPG self-verification of SHA256SUMS.gpg failed"

# Emit canonical openagents.os.release.v1 manifest.json
PUBLISHED_AT="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
cat > "$OUT_DIR/manifest.json" <<EOF
{
  "schema": "openagents.os.release.v1",
  "version": "${VERSION}",
  "channel": "${CHANNEL}",
  "boot_tries": ${BOOT_TRIES},
  "uki_file": "${UKI_NAME}",
  "uki_sha256": "${UKI_SHA}",
  "root_file": "${ROOT_NAME}",
  "root_sha256": "${ROOT_SHA}",
  "sha256sums_sha256": "${SUMS_SHA}",
  "pubkey_hex": "${PUBKEY_HEX}",
  "published_at": "${PUBLISHED_AT}"
}
EOF

# Cryptographically sign manifest.json with RFC 8032 Ed25519 (pure-Coax oa-update gate)
"$OPENSSL_BIN" pkeyutl -sign -inkey "$KEY_DIR/release-ed25519.key.pem" \
  -rawin -in "$OUT_DIR/manifest.json" -out "$WORK/manifest.sig.bin"
"$OPENSSL_BIN" pkeyutl -verify -pubin -inkey "$KEY_DIR/release-ed25519.pub.pem" \
  -rawin -in "$OUT_DIR/manifest.json" -sigfile "$WORK/manifest.sig.bin" >/dev/null 2>&1 \
  || die "OpenSSL Ed25519 self-verification of manifest.json.sig failed"

SIG_HEX="$(od -An -tx1 "$WORK/manifest.sig.bin" | tr -d ' \n')"
[[ "${#SIG_HEX}" -eq 128 ]] || die "unexpected Ed25519 signature hex length (${#SIG_HEX})"
printf '%s\n' "$SIG_HEX" > "$OUT_DIR/manifest.json.sig"

# Versioned manifest copies for multi-version channel inspection
cp -f "$OUT_DIR/manifest.json" "$OUT_DIR/openagents-os_${VERSION}.manifest.json"
cp -f "$OUT_DIR/manifest.json.sig" "$OUT_DIR/openagents-os_${VERSION}.manifest.json.sig"

echo "Published signed OpenAgents OS A/B release ${VERSION} (channel=${CHANNEL}) to ${OUT_DIR}:"
echo "  ${UKI_NAME}      sha256=${UKI_SHA}"
echo "  ${ROOT_NAME}  sha256=${ROOT_SHA}"
echo "  SHA256SUMS                sha256=${SUMS_SHA} (GPG verified)"
echo "  manifest.json             Ed25519 verified (pubkey=${PUBKEY_HEX})"
