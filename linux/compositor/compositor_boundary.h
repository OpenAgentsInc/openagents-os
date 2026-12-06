/* Firm reason: 6 (narrow #boundary C header declaring OS syscall effects for oa-compositor: portable AF_UNIX SCM_RIGHTS Wayland & desk-control-v2 sockets, memfd/SHM, zero-copy DRM PRIME DMABUF fence sync & direct scanout, multi-card DRM/KMS modesetting, logind seat ownership, VT_PROCESS signals, evdev input, and rootless Xwayland -wm) */
#ifndef OA_COMPOSITOR_BOUNDARY_H
#define OA_COMPOSITOR_BOUNDARY_H

#include <stdint.h>
#include "tool-native.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Clock, I/O, env, filesystem */
int64_t oa_now_ms(void);
int64_t oa_sleep_ms(int64_t ms);
int64_t oa_getenv(coax_v_u8 name, coax_v_u8 out);
int64_t oa_stdout_write(coax_v_u8 s);
int64_t oa_stderr_write(coax_v_u8 s);
int64_t oa_file_read(coax_v_u8 path, coax_v_u8 out);
int64_t oa_file_write(coax_v_u8 path, coax_v_u8 data);
int64_t oa_signal_install(void);
int64_t oa_signal_stopped(void);

/* Wayland AF_UNIX socket + SCM_RIGHTS + SHM/memfd */
int64_t oa_wl_listen(coax_v_u8 path);
int64_t oa_wl_unlisten(coax_v_u8 path);
int64_t oa_wl_accept(void);
int64_t oa_wl_recv(int64_t h, coax_v_u8 out);
int64_t oa_wl_fd_count(void);
int64_t oa_wl_fd(int64_t i);
int64_t oa_wl_send(int64_t h, coax_v_u8 s, int64_t fd);
int64_t oa_wl_hangup(int64_t h);
int64_t oa_wl_close_fd(int64_t fd);
int64_t oa_wl_memfd(coax_v_u8 data);
int64_t oa_wl_map(int64_t fd, int64_t size);
int64_t oa_wl_unmap(int64_t m);
int64_t oa_wl_read(int64_t m, int64_t offset, coax_v_u8 out);
int64_t oa_poll(int64_t timeout_ms);

/* desk-control-v2 AF_UNIX socket (chmod 0600) */
int64_t oa_desk_listen(coax_v_u8 path);
int64_t oa_desk_unlisten(coax_v_u8 path);
int64_t oa_desk_accept(void);
int64_t oa_desk_recv(int64_t h, coax_v_u8 out);
int64_t oa_desk_send(int64_t h, coax_v_u8 s);
int64_t oa_desk_close(int64_t h);

/* Zero-copy DRM PRIME DMABUF & virtio-gpu boundary (ZERO CPU pixel readback!) */
int64_t oa_gpu_open(coax_v_u8 node);
int64_t oa_gpu_format_count(void);
int64_t oa_gpu_format(int64_t idx, int64_t field);
int64_t oa_gpu_device(void);
int64_t oa_gpu_import_dmabuf(int64_t fd, int64_t w, int64_t h, int64_t stride, int64_t offset, int64_t fmt, int64_t mod_hi, int64_t mod_lo);
int64_t oa_gpu_wait_fence(int64_t slot);
int64_t oa_gpu_present_zero_copy(int64_t slot, int64_t head);
int64_t oa_gpu_present_tile(int64_t slot, int64_t head, int64_t dst_x, int64_t dst_y, int64_t dst_w, int64_t dst_h);
int64_t oa_gpu_drop(int64_t slot);
int64_t oa_gpu_cpu_readbacks(void);
int64_t oa_gpu_stat(int64_t field);
int64_t oa_gpu_close(void);

/* logind seat ownership & non-root DRM/input fd handoff */
int64_t oa_logind_take_control(void);
int64_t oa_logind_release_control(void);
int64_t oa_logind_take_device(int64_t major, int64_t minor);
int64_t oa_logind_release_device(int64_t major, int64_t minor);

/* Multi-card DRM/KMS modesetting, page-flip & hotplug + VT_PROCESS switching + evdev input */
int64_t oa_drm_open_all(void);
int64_t oa_drm_card_count(void);
int64_t oa_drm_head_count(void);
int64_t oa_drm_head_w(int64_t i);
int64_t oa_drm_head_h(int64_t i);
int64_t oa_drm_head_refresh(int64_t i);
int64_t oa_drm_head_card(int64_t i);
int64_t oa_drm_head_conn(int64_t i);
int64_t oa_drm_head_crtc(int64_t i);
int64_t oa_drm_head_fb(int64_t i);
int64_t oa_drm_head_name(int64_t i, coax_v_u8 out);
int64_t oa_drm_begin_frame(int64_t i);
int64_t oa_surf_upload_shm(int64_t surf_idx, int64_t pool_fd, int64_t pool_size, int64_t offset, int64_t stride, int64_t buf_w, int64_t buf_h, int64_t fmt);
int64_t oa_surf_drop_shm(int64_t surf_idx);
int64_t oa_drm_blit_surf(int64_t i, int64_t surf_idx, int64_t dst_x, int64_t dst_y, int64_t clip_x, int64_t clip_y, int64_t clip_w, int64_t clip_h, int64_t quarter, int64_t is_subsurface);
int64_t oa_drm_draw_tile_border(int64_t i, int64_t dst_x, int64_t dst_y, int64_t dst_w, int64_t dst_h, int64_t quarter, int64_t focused);
int64_t oa_drm_blit_shm(int64_t i, int64_t pool_fd, int64_t pool_size, int64_t offset, int64_t stride, int64_t buf_w, int64_t buf_h, int64_t dst_x, int64_t dst_y, int64_t dst_w, int64_t dst_h, int64_t quarter, int64_t focused);
int64_t oa_drm_draw_cursor(int64_t i, int64_t lx, int64_t ly, int64_t quarter);
int64_t oa_drm_move_cursor(int64_t i, int64_t lx, int64_t ly, int64_t quarter, int64_t visible);
int64_t oa_drm_clear_overlay(int64_t i);
int64_t oa_drm_present_head(int64_t i);
int64_t oa_drm_drop_master(void);
int64_t oa_drm_set_master(void);
int64_t oa_drm_poll_hotplug(void);
int64_t oa_drm_stat(int64_t field);
int64_t oa_drm_close(void);

int64_t oa_vt_open(void);
int64_t oa_vt_poll(void);
int64_t oa_vt_switch(int64_t vt);
int64_t oa_vt_close(int64_t leave_to);

int64_t oa_in_open(coax_v_u8 path);
int64_t oa_in_read(void);
int64_t oa_in_type(int64_t i);
int64_t oa_in_code(int64_t i);
int64_t oa_in_value(int64_t i);
int64_t oa_in_close(void);
int64_t oa_in_count(void);
int64_t oa_spawn_cmd(coax_v_u8 cmd, coax_v_u8 wl_socket, int64_t x_display);

/* Rootless Xwayland (-rootless -listenfd -wm) */
int64_t oa_xwayland_start(coax_v_u8 wl_socket);
int64_t oa_xwayland_display(void);
int64_t oa_xwayland_client_handle(void);
int64_t oa_xwm_send(coax_v_u8 data);
int64_t oa_xwm_recv(coax_v_u8 out);
int64_t oa_xwayland_stop(void);

#ifdef __cplusplus
}
#endif

#endif
