#!/usr/bin/env bash
# Firm reason: 5 (non-exec graphical session wrapper preserving Invariant 7 zero-rebuild escape hatch: Ctrl+Alt+F2..F6 VT release, hold-Escape 3s abort, and fallback recovery shell on compositor exit)
set -u

export XDG_SESSION_TYPE="wayland"
export XDG_CURRENT_DESKTOP="OpenAgentsOS"
export OA_COMPOSITOR_SCREENS="${OA_COMPOSITOR_SCREENS:-/etc/openagents-os/screens.json}"
export OA_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
mkdir -p "$OA_RUNTIME_DIR"
chmod 0700 "$OA_RUNTIME_DIR" 2>/dev/null || true

wl_socket="${OA_WAYLAND_SOCKET:-$OA_RUNTIME_DIR/wayland-0}"
desk_socket="${OA_DESK_SOCKET:-$OA_RUNTIME_DIR/oa-desk-control.sock}"
keymap="${OA_KEYMAP:-/etc/openagents-os/compositor-us.xkb}"
bin="${OA_COMPOSITOR_BIN:-oa-compositor}"

# NEVER use 'exec' here (Invariant 7): keep the parent login shell alive so
# hold-Escape (3s) or any compositor fault returns cleanly to an interactive TTY.
"$bin" \
  --screen \
  --socket "$wl_socket" \
  --desk-socket "$desk_socket" \
  --screens-file "$OA_COMPOSITOR_SCREENS" \
  --keymap "$keymap" \
  "$@"
rc=$?

printf 'oa-session: oa-compositor exited with status %d; Ctrl+Alt+F2..F6 or login shell remains available.\n' "$rc" >&2
if [[ -t 0 ]]; then
  exec "${SHELL:-/bin/sh}" -l
fi
exit "$rc"
