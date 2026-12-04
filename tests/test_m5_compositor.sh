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
import json, os, socket, struct, sys, time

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

echo "ALL M5 COMPOSITOR & MEDIA DAEMON GATES PASSED"
