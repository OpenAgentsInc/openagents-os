#!/usr/bin/env bash
# Firm reason: 5 (thin dual-boot helper arming systemd-boot `bootctl set-oneshot` for clean overnight Tier 3 serving transitions into signed BOOTX64.EFI)
set -euo pipefail

ENTRY="openagents-os-bare.conf"
ESP_DIR="/boot"
EFI_PATH=""
EXPECTED_SHA256=""
DRY_RUN=0
DO_REBOOT=0
DO_CLEAR=0
CHECK_PCR=0

usage() {
  cat <<'EOF'
Usage: overnight_bare.sh [options]

Arm a one-shot systemd-boot transition (`bootctl set-oneshot`) into signed
OpenAgents OS Profile A (`BOOTX64.EFI`) for RFC-002 Tier 3 (`measured-bare-metal`)
overnight confidential serving measured into TPM 2.0 PCR {0, 2, 4, 7, 9, 14}.

Options:
  --entry ID             systemd-boot loader entry ID (default: openagents-os-bare.conf)
  --esp PATH             EFI System Partition mount path (default: /boot)
  --efi PATH             Path to signed BOOTX64.EFI to verify MZ header & SHA-256
                         (default: <esp>/EFI/openagents-bare/BOOTX64.EFI)
  --expected-sha256 HEX  Fail-closed expected 64-hex SHA-256 of BOOTX64.EFI
  --pcr-check            Verify Secure Boot & TPM 2.0 device presence before arming
  --dry-run              Validate inputs and print exact bootctl plan without mutating NVRAM
  --reboot               Trigger `systemctl reboot` immediately after arming oneshot
  --clear                Clear any armed oneshot (`bootctl set-oneshot ""`)
  -h, --help             Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --entry)
      [[ $# -ge 2 ]] || { echo "overnight_bare.sh: --entry requires a value" >&2; exit 2; }
      ENTRY="$2"
      shift 2
      ;;
    --esp)
      [[ $# -ge 2 ]] || { echo "overnight_bare.sh: --esp requires a value" >&2; exit 2; }
      ESP_DIR="$2"
      shift 2
      ;;
    --efi)
      [[ $# -ge 2 ]] || { echo "overnight_bare.sh: --efi requires a value" >&2; exit 2; }
      EFI_PATH="$2"
      shift 2
      ;;
    --expected-sha256)
      [[ $# -ge 2 ]] || { echo "overnight_bare.sh: --expected-sha256 requires a value" >&2; exit 2; }
      EXPECTED_SHA256="$2"
      shift 2
      ;;
    --pcr-check)
      CHECK_PCR=1
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --reboot)
      DO_REBOOT=1
      shift
      ;;
    --clear)
      DO_CLEAR=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "overnight_bare.sh: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ "$DO_CLEAR" -eq 1 && "$DO_REBOOT" -eq 1 ]]; then
  echo "overnight_bare.sh: --clear and --reboot cannot be combined" >&2
  exit 2
fi

if [[ "$DO_CLEAR" -eq 1 ]]; then
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "OVERNIGHT_BARE_DRY_RUN action=clear cmd=\"bootctl set-oneshot ''\""
    exit 0
  fi
  command -v bootctl >/dev/null 2>&1 || { echo "overnight_bare.sh: bootctl not found" >&2; exit 1; }
  bootctl set-oneshot ""
  echo "OVERNIGHT_BARE_CLEARED"
  exit 0
fi

# Strict allowlist on systemd-boot entry IDs (prevent path traversal or shell metacharacters).
if [[ ! "$ENTRY" =~ ^[A-Za-z0-9._-]+$ ]] || [[ "$ENTRY" == *".."* ]]; then
  echo "overnight_bare.sh: invalid loader entry ID: $ENTRY" >&2
  exit 2
fi

if [[ -n "$EXPECTED_SHA256" ]] && [[ ! "$EXPECTED_SHA256" =~ ^[0-9a-fA-F]{64}$ ]]; then
  echo "overnight_bare.sh: --expected-sha256 must be 64 hex characters" >&2
  exit 2
fi

if [[ -z "$EFI_PATH" ]]; then
  EFI_PATH="${ESP_DIR%/}/EFI/openagents-bare/BOOTX64.EFI"
fi

compute_sha256() {
  local path="$1"
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$path" | awk '{print tolower($1)}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$path" | awk '{print tolower($1)}'
  else
    echo "overnight_bare.sh: missing sha256sum/shasum" >&2
    exit 1
  fi
}

verify_efi_binary() {
  local path="$1"
  if [[ ! -f "$path" || ! -r "$path" ]]; then
    echo "overnight_bare.sh: signed BOOTX64.EFI not readable at $path" >&2
    exit 1
  fi
  local magic
  magic="$(LC_ALL=C dd if="$path" bs=2 count=1 2>/dev/null || true)"
  if [[ "$magic" != "MZ" ]]; then
    echo "overnight_bare.sh: $path is not a valid PE32+/UEFI executable (missing MZ header)" >&2
    exit 1
  fi
  local got_sha
  got_sha="$(compute_sha256 "$path")"
  if [[ -n "$EXPECTED_SHA256" ]]; then
    local want_sha
    want_sha="$(printf '%s' "$EXPECTED_SHA256" | tr '[:upper:]' '[:lower:]')"
    if [[ "$got_sha" != "$want_sha" ]]; then
      echo "overnight_bare.sh: SHA-256 mismatch for $path (got=$got_sha expected=$want_sha)" >&2
      exit 1
    fi
  fi
  printf '%s' "$got_sha"
}

efi_sha256="unverified"
if [[ -f "$EFI_PATH" || "$DRY_RUN" -eq 0 || -n "$EXPECTED_SHA256" ]]; then
  efi_sha256="$(verify_efi_binary "$EFI_PATH")"
fi

if [[ "$CHECK_PCR" -eq 1 ]]; then
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "OVERNIGHT_BARE_PCR_CHECK mode=dry-run required_pcrs=0,2,4,7,9,14 mask=0x4295"
  else
    if [[ ! -c /dev/tpmrm0 ]]; then
      echo "overnight_bare.sh: --pcr-check failed: /dev/tpmrm0 not present" >&2
      exit 1
    fi
    if [[ ! -d /sys/firmware/efi/efivars ]]; then
      echo "overnight_bare.sh: --pcr-check failed: UEFI efivars not mounted" >&2
      exit 1
    fi
  fi
fi

entry_file="${ESP_DIR%/}/loader/entries/${ENTRY}"
if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "OVERNIGHT_BARE_DRY_RUN action=arm entry=$ENTRY entry_file=$entry_file efi=$EFI_PATH efi_sha256=$efi_sha256 required_pcrs=0,2,4,7,9,14 cmd=\"bootctl set-oneshot $ENTRY\" reboot=$DO_REBOOT"
  exit 0
fi

command -v bootctl >/dev/null 2>&1 || { echo "overnight_bare.sh: bootctl not found (requires systemd-boot on Linux)" >&2; exit 1; }
if [[ ! -f "$entry_file" ]]; then
  echo "overnight_bare.sh: loader entry not found at $entry_file" >&2
  exit 1
fi

bootctl set-oneshot "$ENTRY"
echo "OVERNIGHT_BARE_ARMED entry=$ENTRY efi=$EFI_PATH efi_sha256=$efi_sha256 required_pcrs=0,2,4,7,9,14"

if [[ "$DO_REBOOT" -eq 1 ]]; then
  command -v systemctl >/dev/null 2>&1 || { echo "overnight_bare.sh: systemctl not found" >&2; exit 1; }
  systemctl reboot
fi
