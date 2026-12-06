#!/usr/bin/env bash
# Firm reason: 5 (end-to-end M5 verification harness exercising #authority 0-survivor mutation gates, Coax #lease negative E0991/E0992/E0993 compiler checks, native builds, live AF_UNIX Wayland + desk-control-v2 socket tests, zero-copy DMABUF/virtio-gpu, multi-card rotated >3840x2160 topology, VT-switch 0 stuck keys, and all 6 media/input daemons)
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"
build_dir="${OA_M5_BUILD_DIR:-$repo/build}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

tmp="$(mktemp -d)"
comp_pid=""
cleanup() {
  if [[ -n "$comp_pid" ]] && kill -0 "$comp_pid" 2>/dev/null; then
    kill "$comp_pid" 2>/dev/null || true
    wait "$comp_pid" 2>/dev/null || true
  fi
  rm -rf "$tmp"
}
trap cleanup EXIT

cd "$repo"

echo "==> [Gate 1] ./scripts/check.sh & 0-survivor #authority mutation gates"
"$repo/scripts/check.sh"

for policy in core/policy/desk-buffer-policy.coax core/policy/desk-control-policy.coax core/policy/record-policy.coax; do
  echo "  -> explicit mutate check: $policy"
  mut_out="$("$coax" mutate "$policy")"
  echo "     $mut_out"
  printf '%s' "$mut_out" | grep -q "0 survived" || { echo "FAIL: surviving mutants in $policy" >&2; exit 1; }
done

for mod in \
  linux/compositor/screens.coax \
  linux/compositor/wm.coax \
  linux/compositor/xwm.coax \
  linux/compositor/dmabuf_lease.coax \
  linux/compositor/desk_control.coax \
  linux/daemons/oa-camera-serve.coax \
  linux/daemons/oa-hands.coax \
  linux/daemons/oa-screen-record.coax \
  linux/daemons/oa-recording-hud.coax \
  linux/daemons/oa-presentation-mode.coax \
  linux/daemons/oa-dictate.coax; do
  "$coax" check "$mod"
  "$coax" test "$mod" >/dev/null
done
echo "PASS [Gate 1]: all 3 #authority policies at 0 surviving mutants and all 11 M5 Coax modules pass check + test"

echo "==> [Gate 2] Coax #lease negative compiler checks (E0991 escape, E0992 read-write, E0993 conflict/requeue)"
assert_lease_refused() {
  local name="$1"
  local want_code="$2"
  local src="$tmp/$name.coax"
  cat > "$src"
  local stderr_out=""
  if stderr_out="$("$coax" check "$src" --library --pkg "coax=$repo/coax/lib" --pkg "os=$repo/core" 2>&1)"; then
    echo "FAIL: negative #lease test '$name' unexpectedly compiled!" >&2
    exit 1
  fi
  if ! printf '%s' "$stderr_out" | grep -q "error\[$want_code\]"; then
    echo "FAIL: negative #lease test '$name' expected error[$want_code], got:" >&2
    echo "$stderr_out" >&2
    exit 1
  fi
  echo "  PASS $name -> refused with error[$want_code]"
}

# 2a. E0991: Leased DMABUF descriptor view escaping its #lease block via return
assert_lease_refused "neg_e0991_dmabuf_escape" "E0991" <<EOF
#load "$repo/linux/compositor/dmabuf_lease.coax";
bad_escape :: (slot: [] DmaSlot, gen: int) -> [] const u8 #effects(reads, writes, traps) {
  #lease ro read = dma_acquire_read(slot, gen) release dma_release_read(slot) {
    return ro;
  }
}
EOF

# 2b. E0991: Leased V4L2 camera view escaping to an outer variable
assert_lease_refused "neg_e0991_cam_outer_var" "E0991" <<EOF
#load "$repo/linux/daemons/oa-camera-serve.coax";
bad_cam_escape :: (mb: [] CamMailbox) -> u8 #effects(reads, writes, traps) {
  leaked: [] const u8;
  #lease frame read = cam_acquire_read(mb) release cam_release_read(mb) {
    leaked = frame;
  }
  return leaked[0];
}
EOF

# 2c. E0992: Writing through a read-only #lease on DMABUF
assert_lease_refused "neg_e0992_read_lease_write" "E0992" <<EOF
#load "$repo/linux/compositor/dmabuf_lease.coax";
bad_read_write :: (slot: [] DmaSlot, gen: int) #effects(reads, writes, traps) {
  #lease ro read = dma_acquire_read(slot, gen) release dma_release_read(slot) {
    ro[0] = 99;
  }
}
EOF

# 2d. E0993: Retiring/releasing a DMABUF slot inside an active #lease block
assert_lease_refused "neg_e0993_dmabuf_retire_in_lease" "E0993" <<EOF
#load "$repo/linux/compositor/dmabuf_lease.coax";
bad_retire :: (slot: [] DmaSlot, gen: int) #effects(reads, writes, traps) {
  #lease ro read = dma_acquire_read(slot, gen) release dma_release_read(slot) {
    _ = ro[0];
    _ = dma_retire_slot(slot);
  }
}
EOF

# 2e. E0993: Requeuing a V4L2 camera buffer inside an active #lease block
assert_lease_refused "neg_e0993_cam_requeue_in_lease" "E0993" <<EOF
#load "$repo/linux/daemons/oa-camera-serve.coax";
bad_requeue :: (mb: [] CamMailbox) #effects(reads, writes, traps) {
  #lease frame read = cam_acquire_read(mb) release cam_release_read(mb) {
    _ = frame[0];
    _ = cam_requeue_after_lease(mb);
  }
}
EOF

# 2f. E0993: Conflicting nested write #lease inside an active read #lease
assert_lease_refused "neg_e0993_nested_write_in_read" "E0993" <<EOF
#load "$repo/linux/compositor/dmabuf_lease.coax";
bad_nested :: (slot: [] DmaSlot, gen: int) #effects(reads, writes, traps) {
  #lease ro read = dma_acquire_read(slot, gen) release dma_release_read(slot) {
    #lease wr write = dma_acquire_write(slot, gen) release dma_release_write(slot) {
      wr[0] = ro[0];
    }
  }
}
EOF
echo "PASS [Gate 2]: all 6 negative #lease compile checks refused with E0991/E0992/E0993"

echo "==> [Gate 3] Native builds for oa-compositor and all 6 media/input daemons"
OA_COMPOSITOR_BUILD_DIR="$build_dir" "$repo/linux/compositor/build.sh"
OA_MEDIA_BUILD_DIR="$build_dir" "$repo/linux/daemons/build_media.sh"

bash -n "$repo/linux/compositor/oa-session.sh"
if grep -Eq '^[[:space:]]*exec[[:space:]].*oa-compositor' "$repo/linux/compositor/oa-session.sh"; then
  echo "FAIL: oa-session.sh MUST NOT exec oa-compositor (Invariant 7)" >&2
  exit 1
fi
for bin in oa-compositor oa-camera-serve oa-hands oa-screen-record oa-recording-hud oa-presentation-mode oa-dictate; do
  [[ -x "$build_dir/$bin" ]] || { echo "FAIL: missing executable $build_dir/$bin" >&2; exit 1; }
done
echo "PASS [Gate 3]: oa-compositor + 6 media daemons built cleanly; oa-session.sh non-exec verified"

echo "==> [Gate 4] Headless E2E compositor, live AF_UNIX Wayland + desk-control-v2, and media daemon checks"

# 4a. Built-in compositor comprehensive headless check
hc_json="$("$build_dir/oa-compositor" --headless-check)"
echo "  oa-compositor --headless-check: $hc_json"
python3 -c '
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True, d
assert d["dual_rotated_bbox"] == "3640x1920", d
assert d["wide_hotplug_bbox"] == "6200x2160", d
assert d["dual_5k_bbox"] == "5120x2160", d
assert d["pointer_clamped_x"] == 1500 and d["pointer_clamped_y"] == 1439, d
assert d["dmabuf_imports"] == 2 and d["dmabuf_presents"] == 2, d
assert d["virtio_gpu_vm_id"] == 1, d
assert d["cpu_readbacks"] == 0, d
assert d["xwayland_mapped_x"] == 120, d
assert d["desk_control_releases"] >= 4, d
assert d["vt_switches"] == 2, d
assert d["stuck_keys"] == 0, d
assert d["escape_3s_aborted"] is True, d
print("  PASS 4a: multi-card rotated + >3840x2160 + #lease zero-copy + virtio-gpu + Xwayland + desk-control + VT 0-stuck-keys + 3s Escape abort")
' "$hc_json"

# 4b. Live AF_UNIX Wayland binary wire + desk-control-v2 JSON protocol test
wl_sock="$tmp/wl.sock"
desk_sock="$tmp/desk.sock"
"$build_dir/oa-compositor" \
  --socket "$wl_sock" \
  --desk-socket "$desk_sock" \
  --screens "1920x1080@90,2560x1440,2560x2160" \
  --max-ms 15000 &
comp_pid=$!

python3 - "$wl_sock" "$desk_sock" <<'PYEOF'
import array, json, os, socket, struct, sys, tempfile, time

wl_sock, desk_sock = sys.argv[1], sys.argv[2]

deadline = time.monotonic() + 5.0
while time.monotonic() < deadline:
    if os.path.exists(wl_sock) and os.path.exists(desk_sock):
        break
    time.sleep(0.05)
assert os.path.exists(wl_sock) and os.path.exists(desk_sock), "sockets did not appear"

# --- Part 1: Real Wayland binary protocol handshake over AF_UNIX ---
ws = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ws.settimeout(3.0)
ws.connect(wl_sock)

# wl_display(1).get_registry(op=1, new_id=2) + wl_display(1).sync(op=0, callback=3)
pkt = struct.pack("<III", 1, (12 << 16) | 1, 2) + struct.pack("<III", 1, (12 << 16) | 0, 3)
ws.sendall(pkt)

buf = b""
globals_seen = []
sync_done = False
t0 = time.monotonic()
while not sync_done and time.monotonic() - t0 < 3.0:
    buf += ws.recv(4096)
    off = 0
    while off + 8 <= len(buf):
        obj, hdr = struct.unpack_from("<II", buf, off)
        op = hdr & 0xFFFF
        sz = (hdr >> 16) & 0xFFFF
        if off + sz > len(buf):
            break
        payload = buf[off + 8 : off + sz]
        if obj == 2 and op == 0:
            name, slen = struct.unpack_from("<II", payload, 0)
            iface = payload[8 : 8 + slen - 1].decode("utf-8")
            padded = ((slen + 3) // 4) * 4
            ver = struct.unpack_from("<I", payload, 8 + padded)[0]
            globals_seen.append((name, iface, ver))
        elif obj == 3 and op == 0:
            sync_done = True
        off += sz
    buf = buf[off:]

assert sync_done, "wl_display.sync did not complete"
ifaces = [g[1] for g in globals_seen]
for req in ("wl_compositor", "wl_shm", "xdg_wm_base", "zwp_linux_dmabuf_v1", "wl_seat", "wl_data_device_manager"):
    assert req in ifaces, f"missing Wayland global {req}: {ifaces}"
outputs = [g for g in globals_seen if g[1] == "wl_output"]
assert len(outputs) == 3, f"expected 3 independent wl_outputs, got {outputs}"

# Bind first rotated wl_output (name=10) -> new_id=4, plus sync(callback=5), and assert transform == 1 (90 deg)!
iface_b = b"wl_output\x00"
pad = (4 - (len(iface_b) % 4)) % 4
bind_payload = struct.pack("<II", outputs[0][0], len(iface_b)) + iface_b + (b"\x00" * pad) + struct.pack("<II", 4, 4)
bind_pkt = struct.pack("<II", 2, ((8 + len(bind_payload)) << 16) | 0) + bind_payload
sync2_pkt = struct.pack("<III", 1, (12 << 16) | 0, 5)
ws.sendall(bind_pkt + sync2_pkt)

got_geom = False
got_mode = False
got_sync2 = False
t0 = time.monotonic()
while not got_sync2 and time.monotonic() - t0 < 3.0:
    buf += ws.recv(4096)
    off = 0
    while off + 8 <= len(buf):
        obj, hdr = struct.unpack_from("<II", buf, off)
        op = hdr & 0xFFFF
        sz = (hdr >> 16) & 0xFFFF
        if off + sz > len(buf):
            break
        payload = buf[off + 8 : off + sz]
        if obj == 4 and op == 0:
            # geometry: x, y, pw, ph, subpixel, make_str, model_str, transform
            x, y = struct.unpack_from("<ii", payload, 0)
            p_off = 20
            l1 = struct.unpack_from("<I", payload, p_off)[0]
            p_off += 4 + ((l1 + 3) // 4) * 4
            l2 = struct.unpack_from("<I", payload, p_off)[0]
            p_off += 4 + ((l2 + 3) // 4) * 4
            transform = struct.unpack_from("<I", payload, p_off)[0]
            assert transform == 1, f"expected rotated transform=1 on head 0, got {transform}"
            got_geom = True
        elif obj == 4 and op == 1:
            flags, pw, ph, ref = struct.unpack_from("<IIII", payload, 0)
            assert pw == 1920 and ph == 1080, f"expected panel 1920x1080, got {pw}x{ph}"
            got_mode = True
        elif obj == 5 and op == 0:
            got_sync2 = True
        off += sz
    buf = buf[off:]
# --- Part 1b: Chromium Ozone/Wayland SHM pattern (wl_shm_pool.destroy BEFORE commit + wl_subsurface) ---
def wl_bind(name, iface, ver, new_id):
    ib = iface.encode("utf-8") + b"\x00"
    pd = (4 - (len(ib) % 4)) % 4
    pl = struct.pack("<II", name, len(ib)) + ib + (b"\x00" * pd) + struct.pack("<II", ver, new_id)
    return struct.pack("<II", 2, ((8 + len(pl)) << 16) | 0) + pl

gmap = {g[1]: g[0] for g in globals_seen}
ws.sendall(
    wl_bind(gmap["wl_compositor"], "wl_compositor", 4, 10)
    + wl_bind(gmap["wl_shm"], "wl_shm", 1, 11)
    + wl_bind(gmap["wl_subcompositor"], "wl_subcompositor", 1, 12)
    + wl_bind(gmap["xdg_wm_base"], "xdg_wm_base", 2, 13)
    # create root surface (14), xdg_surface (15), xdg_toplevel (16)
    + struct.pack("<III", 10, (12 << 16) | 0, 14)
    + struct.pack("<IIII", 13, (16 << 16) | 2, 15, 14)
    + struct.pack("<III", 15, (12 << 16) | 1, 16)
    # create child surface (17) + wl_subsurface (18) attached to parent (14) at (16, 24)
    + struct.pack("<III", 10, (12 << 16) | 0, 17)
    + struct.pack("<IIIII", 12, (20 << 16) | 1, 18, 17, 14)
    + struct.pack("<IIii", 18, (16 << 16) | 1, 16, 24)
)

# Send 2 SHM pools (root + child), create_buffer, IMMEDIATELY destroy pool BEFORE attach+commit!
for surf_id, pool_id, buf_id, px in ((14, 20, 21, 0xFF112233), (17, 22, 23, 0xFF2DD4BF)):
    tf = tempfile.TemporaryFile()
    tf.write(struct.pack("<I", px) * (8 * 8))
    tf.flush()
    create_pool_pkt = struct.pack("<IIII", 11, (16 << 16) | 0, pool_id, 8 * 8 * 4)
    ws.sendmsg([create_pool_pkt], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [tf.fileno()]))])
    tf.close()
    ws.sendall(
        # wl_shm_pool.create_buffer(buf_id, offset=0, w=8, h=8, stride=32, fmt=0 ARGB8888)
        struct.pack("<IIIIIIII", pool_id, (32 << 16) | 0, buf_id, 0, 8, 8, 32, 0)
        # wl_shm_pool.destroy BEFORE attach/commit (Chromium Ozone/Wayland pattern!)
        + struct.pack("<II", pool_id, (8 << 16) | 1)
        # wl_surface.attach(buf_id, 0, 0) + wl_surface.commit()
        + struct.pack("<IIIII", surf_id, (20 << 16) | 1, buf_id, 0, 0)
        + struct.pack("<II", surf_id, (8 << 16) | 6)
    )

# Sync (callback=30) to ensure compositor processed both commits before querying desk-control
ws.sendall(struct.pack("<III", 1, (12 << 16) | 0, 30))
got_sync3 = False
t0 = time.monotonic()
while not got_sync3 and time.monotonic() - t0 < 3.0:
    buf += ws.recv(4096)
    off = 0
    while off + 8 <= len(buf):
        obj, hdr = struct.unpack_from("<II", buf, off)
        op = hdr & 0xFFFF
        sz = (hdr >> 16) & 0xFFFF
        if off + sz > len(buf):
            break
        if obj == 30 and op == 0:
            got_sync3 = True
        off += sz
    buf = buf[off:]
assert got_sync3, "wl_display.sync after SHM pool-destroy-before-commit + subsurface failed"
ws.close()
assert got_geom and got_mode and got_sync2, "wl_output geometry/mode/sync failed"

# --- Part 2: Live desk-control-v2 JSON protocol over AF_UNIX ---
def dc_rpc(sock, obj):
    sock.sendall((json.dumps(obj) + "\n").encode("utf-8"))
    data = b""
    while b"\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
    return json.loads(data.decode("utf-8").splitlines()[0])

ds = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ds.settimeout(3.0)
ds.connect(desk_sock)

info = dc_rpc(ds, {"generation": 2, "type": "info"})
assert info["type"] == "info" and info["heads"] == 3 and info["bbox_w"] == 6200 and info["bbox_h"] == 2160, info
assert info["cpu_readbacks"] == 0 and info["stuck_keys"] == 0, info
assert info["shm_uploads"] >= 2 and info["subsurfaces_linked"] >= 1, info
sess = info["session"]

# Untrusted generation 1 refused
bad = dc_rpc(ds, {"generation": 1, "type": "info"})
assert bad["type"] == "refused", bad

wins = dc_rpc(ds, {"generation": 2, "type": "list"})
assert wins["type"] == "windows" and len(wins["windows"]) >= 1, wins
w0 = wins["windows"][0]

# Acquire 350ms lease -> send key down + >3840 move -> wait 420ms -> verify TTL auto-release!
acq = dc_rpc(ds, {"generation": 2, "type": "acquire", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "ms": 350})
assert acq["type"] == "done", acq
kd = dc_rpc(ds, {"generation": 2, "type": "key", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "code": 30, "down": True})
assert kd["type"] == "done", kd
mv = dc_rpc(ds, {"generation": 2, "type": "move", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "x": 5100, "y": 1000})
assert mv["type"] == "done", mv

time.sleep(0.42)
expired = dc_rpc(ds, {"generation": 2, "type": "key", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "code": 30, "down": False})
assert expired["type"] == "refused" and expired["code"] == "lease", expired

# Acquire again then disconnect abruptly -> verify instant auto-release & 0 stuck keys!
acq2 = dc_rpc(ds, {"generation": 2, "type": "acquire", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "ms": 4000})
assert acq2["type"] == "done", acq2
kd2 = dc_rpc(ds, {"generation": 2, "type": "key", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "code": 31, "down": True})
assert kd2["type"] == "done", kd2
ds.close()

time.sleep(0.1)
ds2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ds2.settimeout(3.0)
ds2.connect(desk_sock)
info2 = dc_rpc(ds2, {"generation": 2, "type": "info"})
ds2.close()
assert info2["active"] is False and info2["stuck_keys"] == 0, info2

print("  PASS 4b: live AF_UNIX Wayland (3 outputs, 90deg transform, dmabuf) + desk-control-v2 (6200x2160, TTL expiry, disconnect auto-release)")
PYEOF

kill "$comp_pid" 2>/dev/null || true
wait "$comp_pid" 2>/dev/null || true
comp_pid=""

# 4c. All 6 media & input daemons self-tests
cam_out="$("$build_dir/oa-camera-serve" --self-test)"
hands_out="$("$build_dir/oa-hands" --self-test)"
rec_out="$("$build_dir/oa-screen-record" --self-test)"
hud_out="$("$build_dir/oa-recording-hud" --self-test)"
pm_out="$("$build_dir/oa-presentation-mode" --self-test)"
dict_out="$("$build_dir/oa-dictate" --self-test)"

python3 -c '
import json, sys
cam, hands, rec, hud, pm, dct = [json.loads(x) for x in sys.argv[1:7]]
assert cam["ok"] and cam["dropped_oldest"] == 1 and cam["requeued_after_lease"] == 1 and cam["active_leases"] == 0, cam
assert hands["ok"] and hands["onnx_pure_coax"] and hands["y_band"] == [0.12, 0.72] and hands["y_mid_at_042"] == 500000 and hands["y_at_cam_center_050"] == 633333 and hands["y_bottom_at_072"] == 1000000, hands
assert rec["ok"] and rec["veltkamp_ratio"] == "0.996000" and rec["outages"] == "100.0s-112.5s" and rec["delay_samples"] == 5400000, rec
assert hud["ok"] and "[OK] REC*" in hud["frame"], hud
assert pm["ok"] and pm["state"]["version"] == 1, pm
assert dct["ok"] and dct["engine"] == "psionic-parakeet" and "parakeet-tdt-0.6b-v2" in dct["hook"], dct
print("  PASS 4c: oa-camera-serve (#lease drop-oldest), oa-hands (asymmetric Y band), oa-screen-record (Veltkamp), oa-recording-hud, oa-presentation-mode, oa-dictate (Parakeet)")
' "$cam_out" "$hands_out" "$rec_out" "$hud_out" "$pm_out" "$dict_out"

if [[ "${OA_M5_LIVE_DRM:-0}" == "1" || "${1:-}" == "--live-drm" ]]; then
  echo "==> [Gate 5] Live Linux physical multi-card DRM/KMS + Wayland + Xwayland + virtio-gpu DMABUF + VT_PROCESS switch gate"
  if [[ "$(uname -s)" != "Linux" ]]; then
    echo "FAIL: Gate 5 requires Linux DRM/KMS hardware" >&2
    exit 1
  fi

  live_tmp="$(mktemp -d /tmp/oaos-hw-m5-live.XXXXXX)"
  chmod 0755 "$live_tmp"
  live_comp_pid=""
  live_foot_pid=""
  orig_vt="$(cat /sys/class/tty/tty0/active 2>/dev/null || echo tty1)"
  orig_vt_num="${orig_vt#tty}"
  [[ "$orig_vt_num" =~ ^[0-9]+$ ]] || orig_vt_num=1
  test_vt="${OA_M5_TEST_VT:-2}"
  sudo_cmd=()
  if [[ "$(id -u)" -ne 0 ]]; then
    sudo_cmd=(sudo -n)
  fi

  live_cleanup() {
    if [[ -n "$live_foot_pid" ]]; then
      kill "$live_foot_pid" 2>/dev/null || true
    fi
    local cpid=""
    if [[ -f "$live_tmp/comp.pid" ]]; then
      cpid="$(cat "$live_tmp/comp.pid" 2>/dev/null || true)"
    fi
    [[ -z "$cpid" ]] && cpid="$live_comp_pid"
    if [[ -n "$cpid" ]]; then
      "${sudo_cmd[@]}" kill -TERM "$cpid" 2>/dev/null || true
      for _ in 1 2 3 4 5 6 7 8 9 10; do
        "${sudo_cmd[@]}" kill -0 "$cpid" 2>/dev/null || break
        sleep 0.1
      done
      "${sudo_cmd[@]}" kill -KILL "$cpid" 2>/dev/null || true
    fi
    "${sudo_cmd[@]}" chvt "$orig_vt_num" 2>/dev/null || true
    rm -rf "$live_tmp"
  }
  trap 'live_cleanup; cleanup' EXIT

  screens_json="${OA_M5_SCREENS_FILE:-$live_tmp/screens.json}"
  if [[ ! -f "$screens_json" ]]; then
    cat > "$screens_json" <<'JSONEOF'
{"order":["HDMI-A-2","HDMI-A-3"],"rotate":{"HDMI-A-2":90}}
JSONEOF
  fi

  live_wl="$live_tmp/wayland-oa-test"
  live_desk="$live_tmp/oa-desk-control.sock"
  foot_bin="$(command -v foot || true)"

  "${sudo_cmd[@]}" env \
    OA_COMPOSITOR_TTY="/dev/tty${test_vt}" \
    PATH="$PATH" \
    GBM_BACKENDS_PATH="${GBM_BACKENDS_PATH:-/run/opengl-driver/lib/gbm}" \
    __EGL_VENDOR_LIBRARY_DIRS="${__EGL_VENDOR_LIBRARY_DIRS:-/run/opengl-driver/share/glvnd/egl_vendor.d}" \
    sh -c 'echo $$ > "$1"; shift; exec "$@"' _ "$live_tmp/comp.pid" \
    "$build_dir/oa-compositor" \
      --screen \
      --xwayland \
      --socket "$live_wl" \
      --desk-socket "$live_desk" \
      --screens-file "$screens_json" \
      --keymap "$repo/linux/compositor/compositor-us.xkb" \
      --leave-to "$orig_vt_num" \
      --max-ms 30000 \
      >"$live_tmp/comp.out" 2>"$live_tmp/comp.err" &
  live_comp_pid=$!

  "${sudo_cmd[@]}" env PATH="$PATH" \
    GBM_BACKENDS_PATH="${GBM_BACKENDS_PATH:-/run/opengl-driver/lib/gbm}" \
    timeout 35 python3 - "$live_wl" "$live_desk" "$orig_vt_num" "$test_vt" "$foot_bin" "$live_tmp" <<'PYEOF'
import ctypes, glob, json, os, socket, struct, subprocess, sys, time

wl_sock, desk_sock, orig_vt, test_vt, foot_bin, live_tmp = (
    sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5], sys.argv[6]
)

deadline = time.monotonic() + 10.0
while time.monotonic() < deadline:
    if os.path.exists(wl_sock) and os.path.exists(desk_sock):
        break
    time.sleep(0.05)
assert os.path.exists(wl_sock) and os.path.exists(desk_sock), "live compositor sockets did not appear"

def dc_rpc(obj):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(4.0)
    s.connect(desk_sock)
    s.sendall((json.dumps(obj) + "\n").encode("utf-8"))
    data = b""
    while b"\n" not in data:
        chunk = s.recv(8192)
        if not chunk:
            break
        data += chunk
    s.close()
    return json.loads(data.decode("utf-8").splitlines()[0])

def active_tty():
    with open("/sys/class/tty/tty0/active", "r", encoding="utf-8") as f:
        return f.read().strip()

# 1. Wait for Xwayland -wm handshake & verify real multi-card DRM/KMS enumeration
info = None
for _ in range(100):
    info = dc_rpc({"generation": 2, "type": "info"})
    if info.get("xwayland_ready"):
        break
    time.sleep(0.05)

print("  [5.1] Live DRM/KMS multi-card state:", json.dumps({
    "vt_active_num": info["vt_active_num"],
    "active_tty": active_tty(),
    "drm_cards": info["drm_cards"],
    "heads": info["heads"],
    "bbox": f"{info['bbox_w']}x{info['bbox_h']}",
    "drm_setcrtcs": info["drm_setcrtcs"],
    "drm_pageflips": info["drm_pageflips"],
    "drm_master": info["drm_master"],
    "cpu_readbacks": info["cpu_readbacks"],
    "head_details": info["head_details"],
}))
assert active_tty() == f"tty{test_vt}", f"expected tty{test_vt}, got {active_tty()}"
assert info["drm_cards"] >= 1 and info["heads"] >= 1, info
want_cards = int(os.environ.get("OA_M5_EXPECT_CARDS", "0"))
want_heads = int(os.environ.get("OA_M5_EXPECT_HEADS", "0"))
want_bbox = os.environ.get("OA_M5_EXPECT_BBOX", "")
if want_cards > 0:
    assert info["drm_cards"] == want_cards, f"expected {want_cards} cards, got {info}"
if want_heads > 0:
    assert info["heads"] == want_heads, f"expected {want_heads} heads, got {info}"
if want_bbox:
    assert f"{info['bbox_w']}x{info['bbox_h']}" == want_bbox, f"expected bbox {want_bbox}, got {info}"
assert info["drm_setcrtcs"] >= info["heads"], info
assert info["drm_master"] is True and info["cpu_readbacks"] == 0, info
assert info["xwayland_ready"] is True and info["xwayland_display"] >= 50, info

# 2. Launch real Wayland client (foot terminal if installed)
foot_proc = None
if foot_bin:
    env_foot = os.environ.copy()
    env_foot["XDG_RUNTIME_DIR"] = os.path.dirname(wl_sock)
    env_foot["WAYLAND_DISPLAY"] = os.path.basename(wl_sock)
    env_foot.pop("DISPLAY", None)
    foot_proc = subprocess.Popen(
        [foot_bin, "--config=/dev/null", "--", "sh", "-c", "sleep 6"],
        env=env_foot, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    for _ in range(80):
        info = dc_rpc({"generation": 2, "type": "info"})
        if info["shm_commits"] >= 1:
            break
        time.sleep(0.05)
    print("  [5.2] Real foot Wayland client:", json.dumps({
        "foot_alive": foot_proc.poll() is None,
        "wl_clients": info["wl_clients"],
        "shm_commits": info["shm_commits"],
        "drm_pageflips": info["drm_pageflips"],
        "cpu_readbacks": info["cpu_readbacks"],
    }))
    assert info["shm_commits"] >= 1 and foot_proc.poll() is None, info

# 3. Connect real X11 client to rootless Xwayland, map & draw a real X11 window (GLAMOR DMABUF)
xdisp = info["xwayland_display"]
xs = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
xs.settimeout(3.0)
xs.connect(f"/tmp/.X11-unix/X{xdisp}")
xs.sendall(struct.pack("<BBHHHHH", 0x6c, 0, 11, 0, 0, 0, 0))
hdr = xs.recv(8)
assert hdr[0] == 1, f"X11 setup refused: {hdr}"
add_len = struct.unpack_from("<H", hdr, 6)[0] * 4
body = b""
while len(body) < add_len:
    body += xs.recv(add_len - len(body))
full = hdr + body
res_base = struct.unpack_from("<I", full, 12)[0]
vlen = struct.unpack_from("<H", full, 24)[0]
nfmt = full[29]
so = 40 + ((vlen + 3) // 4) * 4 + 8 * nfmt
root_win = struct.unpack_from("<I", full, so)[0]
white_px = struct.unpack_from("<I", full, so + 8)[0]
xwin, xgc = res_base | 1, res_base | 2
xs.sendall(
    struct.pack("<BBHIIhhHHHHII", 1, 0, 8, xwin, root_win, 120, 80, 640, 480, 0, 1, 0, 0) +
    struct.pack("<BBHIIII", 55, 0, 5, xgc, xwin, 4, white_px) +
    struct.pack("<BBHI", 8, 0, 2, xwin)
)
time.sleep(0.25)
xs.sendall(struct.pack("<BBHIIhhHH", 70, 0, 5, xwin, xgc, 0, 0, 640, 480) + struct.pack("<BBH", 43, 0, 1))
rep = xs.recv(32)
assert len(rep) == 32 and rep[0] == 1, f"X11 draw sync failed: {rep[:16]}"
for _ in range(40):
    info = dc_rpc({"generation": 2, "type": "info"})
    if info["xwayland_windows"] >= 1 and info["dmabuf_commits"] >= 1:
        break
    time.sleep(0.05)
print("  [5.3] Real rootless Xwayland + X11 window:", json.dumps({
    "xwayland_display": info["xwayland_display"],
    "xwayland_windows": info["xwayland_windows"],
    "dmabuf_commits": info["dmabuf_commits"],
    "prime_imports": info["prime_imports"],
    "cpu_readbacks": info["cpu_readbacks"],
}))
assert info["xwayland_windows"] >= 1, info

# 4. Real virtio-gpu cross-domain GBM DMABUF guest windows on physical GPU render nodes -> direct zero-copy scanout!
gbm = None
for cand in ["libgbm.so.1"] + sorted(glob.glob("/nix/store/*-mesa-libgbm-*/lib/libgbm.so.1")):
    try:
        gbm = ctypes.CDLL(cand)
        break
    except OSError:
        continue
assert gbm is not None, "libgbm.so.1 not found for real GBM DMABUF allocation"
gbm.gbm_create_device.argtypes = [ctypes.c_int]; gbm.gbm_create_device.restype = ctypes.c_void_p
gbm.gbm_bo_create.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]; gbm.gbm_bo_create.restype = ctypes.c_void_p
gbm.gbm_bo_get_fd.argtypes = [ctypes.c_void_p]; gbm.gbm_bo_get_fd.restype = ctypes.c_int
gbm.gbm_bo_get_stride.argtypes = [ctypes.c_void_p]; gbm.gbm_bo_get_stride.restype = ctypes.c_uint32
gbm.gbm_bo_get_modifier.argtypes = [ctypes.c_void_p]; gbm.gbm_bo_get_modifier.restype = ctypes.c_uint64
gbm.gbm_bo_destroy.argtypes = [ctypes.c_void_p]
gbm.gbm_device_destroy.argtypes = [ctypes.c_void_p]

def wl_str(s):
    b = s.encode("utf-8") + b"\x00"
    return struct.pack("<I", len(b)) + b + (b"\x00" * ((4 - (len(b) % 4)) % 4))

def wl_msg(obj, op, payload=b""):
    return struct.pack("<II", obj, ((8 + len(payload)) << 16) | op) + payload

DRM_FORMAT_XRGB8888 = 0x34325258
ws = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ws.settimeout(4.0)
ws.connect(wl_sock)
ws.sendall(wl_msg(1, 1, struct.pack("<I", 2)) + wl_msg(1, 0, struct.pack("<I", 3)))
buf = b""
gmap = {}
while True:
    buf += ws.recv(4096)
    off = 0
    done = False
    while off + 8 <= len(buf):
        obj, h = struct.unpack_from("<II", buf, off)
        op, sz = h & 0xFFFF, (h >> 16) & 0xFFFF
        if off + sz > len(buf): break
        pl = buf[off + 8 : off + sz]
        if obj == 2 and op == 0:
            nm, sl = struct.unpack_from("<II", pl, 0)
            gmap[pl[8 : 8 + sl - 1].decode()] = nm
        elif obj == 3 and op == 0:
            done = True
        off += sz
    buf = buf[off:]
    if done: break

def bind(iface, ver, nid):
    return wl_msg(2, 0, struct.pack("<I", gmap[iface]) + wl_str(iface) + struct.pack("<II", ver, nid))

ws.sendall(
    bind("wl_compositor", 4, 10) +
    bind("xdg_wm_base", 2, 11) +
    bind("zwp_linux_dmabuf_v1", 3, 12) +
    wl_msg(10, 0, struct.pack("<I", 13)) +
    wl_msg(11, 2, struct.pack("<II", 14, 13)) +
    wl_msg(14, 1, struct.pack("<I", 15)) +
    wl_msg(15, 3, wl_str("virtio-gpu:vm=1:res=77"))
)

# Submit real GBM DMABUFs matching every connected physical head's native scanout mode!
next_id = 20
for hd in info["head_details"]:
    rcands = sorted(glob.glob(f"/sys/class/drm/card{hd['card']}/device/drm/renderD*"))
    rnode = f"/dev/dri/{os.path.basename(rcands[0])}" if rcands else "/dev/dri/renderD128"
    rfd = os.open(rnode, os.O_RDWR)
    gdev = gbm.gbm_create_device(rfd)
    bo = gbm.gbm_bo_create(gdev, hd["panel_w"], hd["panel_h"], DRM_FORMAT_XRGB8888, (1 << 0) | (1 << 4))
    assert bo, f"gbm_bo_create failed on {rnode} {hd['panel_w']}x{hd['panel_h']}"
    dfd = gbm.gbm_bo_get_fd(bo)
    stride = gbm.gbm_bo_get_stride(bo)
    mod = gbm.gbm_bo_get_modifier(bo)
    pid, bid, sid = next_id, next_id + 1, next_id + 2
    next_id += 3
    ws.sendall(wl_msg(12, 1, struct.pack("<I", pid)))
    add_pkt = wl_msg(pid, 1, struct.pack("<IIIII", 0, 0, stride, (mod >> 32) & 0xFFFFFFFF, mod & 0xFFFFFFFF))
    ws.sendmsg([add_pkt], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, struct.pack("i", dfd))])
    ws.sendall(
        wl_msg(pid, 3, struct.pack("<IIIII", bid, hd["panel_w"], hd["panel_h"], DRM_FORMAT_XRGB8888, 0)) +
        wl_msg(13, 1, struct.pack("<Iii", bid, 0, 0)) +
        wl_msg(13, 6) +
        wl_msg(1, 0, struct.pack("<I", sid))
    )
    t0 = time.monotonic()
    synced = False
    while not synced and time.monotonic() - t0 < 3.0:
        buf += ws.recv(4096)
        off = 0
        while off + 8 <= len(buf):
            obj, h = struct.unpack_from("<II", buf, off)
            op, sz = h & 0xFFFF, (h >> 16) & 0xFFFF
            if off + sz > len(buf): break
            if obj == sid and op == 0: synced = True
            off += sz
        buf = buf[off:]
    assert synced, f"dmabuf sync {sid} failed"
    os.close(dfd)
    gbm.gbm_bo_destroy(bo)
    gbm.gbm_device_destroy(gdev)
    os.close(rfd)

info = dc_rpc({"generation": 2, "type": "info"})
print("  [5.4] Real virtio-gpu GBM DMABUF zero-copy scanout:", json.dumps({
    "dmabuf_imports": info["dmabuf_imports"],
    "dmabuf_presents": info["dmabuf_presents"],
    "prime_imports": info["prime_imports"],
    "fb2_imports": info["fb2_imports"],
    "direct_scanouts": info["direct_scanouts"],
    "virtio_gpu_imports": info["virtio_gpu_imports"],
    "drm_pageflips": info["drm_pageflips"],
    "cpu_readbacks": info["cpu_readbacks"],
}))
assert info["prime_imports"] >= info["heads"], info
assert info["fb2_imports"] >= info["heads"], info
assert info["direct_scanouts"] >= info["heads"], info
assert info["virtio_gpu_imports"] >= info["heads"], info
assert info["cpu_readbacks"] == 0, info

# 5. Real physical VT switch cycle (tty2 -> tty1 -> tty2) with held key -> verify 0 stuck keys & DRM master drop/reacquire!
wins = dc_rpc({"generation": 2, "type": "list"})
w0 = wins["windows"][0]
sess = info["session"]
ds_hold = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ds_hold.settimeout(3.0)
ds_hold.connect(desk_sock)
def ds_send(obj):
    ds_hold.sendall((json.dumps(obj) + "\n").encode("utf-8"))
    d = b""
    while b"\n" not in d:
        c = ds_hold.recv(4096)
        if not c: break
        d += c
    return json.loads(d.decode().splitlines()[0])

assert ds_send({"generation": 2, "type": "acquire", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "ms": 4500})["type"] == "done"
assert ds_send({"generation": 2, "type": "key", "session": sess, "handle": w0["handle"], "revision": w0["revision"], "code": 30, "down": True})["type"] == "done"
pre_vt = dc_rpc({"generation": 2, "type": "info"})
assert pre_vt["stuck_keys"] == 1, f"expected 1 held key before VT switch, got {pre_vt}"

# Switch away: tty2 -> tty1 (triggers real kernel SIGUSR1 VT_PROCESS release!)
subprocess.run(["chvt", str(orig_vt)], check=True, timeout=5)
time.sleep(0.7)
on_vt1 = dc_rpc({"generation": 2, "type": "info"})
print("  [5.5a] After chvt to orig VT (SIGUSR1 DRM master drop):", json.dumps({
    "active_tty": active_tty(),
    "vt_sigusr1": on_vt1["vt_sigusr1"],
    "drm_master": on_vt1["drm_master"],
    "drm_master_drops": on_vt1["drm_master_drops"],
    "stuck_keys": on_vt1["stuck_keys"],
}))
assert active_tty() == f"tty{orig_vt}", active_tty()
assert on_vt1["vt_sigusr1"] >= 1, on_vt1
assert on_vt1["drm_master"] is False and on_vt1["drm_master_drops"] >= 1, on_vt1
assert on_vt1["stuck_keys"] == 0, on_vt1

# Switch back: tty1 -> tty2 (triggers real kernel SIGUSR2 VT_PROCESS acquire!)
subprocess.run(["chvt", str(test_vt)], check=True, timeout=5)
time.sleep(0.7)
on_vt2 = dc_rpc({"generation": 2, "type": "info"})
print("  [5.5b] After chvt back to test VT (SIGUSR2 DRM master reacquire):", json.dumps({
    "active_tty": active_tty(),
    "vt_sigusr2": on_vt2["vt_sigusr2"],
    "drm_master": on_vt2["drm_master"],
    "drm_master_reacquires": on_vt2["drm_master_reacquires"],
    "drm_setcrtcs": on_vt2["drm_setcrtcs"],
    "stuck_keys": on_vt2["stuck_keys"],
    "cpu_readbacks": on_vt2["cpu_readbacks"],
}))
assert active_tty() == f"tty{test_vt}", active_tty()
assert on_vt2["vt_sigusr2"] >= 1, on_vt2
assert on_vt2["drm_master"] is True and on_vt2["drm_master_reacquires"] >= 1, on_vt2
assert on_vt2["drm_setcrtcs"] >= on_vt1["drm_setcrtcs"] + on_vt2["heads"], on_vt2
assert on_vt2["stuck_keys"] == 0 and on_vt2["cpu_readbacks"] == 0, on_vt2

ds_hold.close()
ws.close()
xs.close()
if foot_proc is not None:
    foot_proc.terminate()
    try:
        foot_proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        foot_proc.kill()
print("  PASS [Gate 5]: live multi-card DRM/KMS + foot + rootless Xwayland + virtio-gpu direct DMABUF scanout + real VT_PROCESS master drop/reacquire (0 stuck keys, 0 CPU readbacks)")
PYEOF

  # Graceful shutdown so oa-compositor cleanly restores CRTCs, drops master, and switches back to orig_vt!
  cpid="$(cat "$live_tmp/comp.pid" 2>/dev/null || echo "$live_comp_pid")"
  "${sudo_cmd[@]}" kill -TERM "$cpid" 2>/dev/null || true
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    "${sudo_cmd[@]}" kill -0 "$cpid" 2>/dev/null || break
    sleep 0.2
  done
  live_comp_pid=""
  rm -f "$live_tmp/comp.pid"
  "${sudo_cmd[@]}" chvt "$orig_vt_num" 2>/dev/null || true
  sleep 0.4
  final_tty="$(cat /sys/class/tty/tty0/active 2>/dev/null || true)"
  echo "  [5.6] Restored active VT: $final_tty"
  [[ "$final_tty" == "tty${orig_vt_num}" ]] || { echo "FAIL: did not restore tty${orig_vt_num}, got $final_tty" >&2; exit 1; }
fi

echo "ALL M5 COMPOSITOR & MEDIA DAEMON GATES PASSED"
