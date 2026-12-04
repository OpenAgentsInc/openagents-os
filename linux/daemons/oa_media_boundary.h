/* Firm reason: 6 (narrow #boundary C header declaring OS syscall effects for M5 media & input daemons: V4L2 camera dequeue/requeue, v4l2loopback output, portable AF_UNIX fanout sockets, monotonic/wall clock, process/PID signals, file I/O, and terminal geometry) */
#ifndef OA_MEDIA_BOUNDARY_H
#define OA_MEDIA_BOUNDARY_H

#include <stdint.h>
#include "tool-native.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Clock, process, env, stdio, files */
int64_t oam_now_us(void);
int64_t oam_wall_sec(void);
int64_t oam_sleep_ms(int64_t ms);
int64_t oam_self_pid(void);
int64_t oam_pid_alive(int64_t pid);
int64_t oam_pid_signal(int64_t pid, int64_t sig);
int64_t oam_getenv(coax_v_u8 name, coax_v_u8 out);
int64_t oam_stdout(coax_v_u8 s);
int64_t oam_stderr(coax_v_u8 s);
int64_t oam_file_exists(coax_v_u8 path);
int64_t oam_file_read(coax_v_u8 path, coax_v_u8 out);
int64_t oam_file_write(coax_v_u8 path, coax_v_u8 data);
int64_t oam_file_remove(coax_v_u8 path);
int64_t oam_term_cols(void);
int64_t oam_term_rows(void);

/* V4L2 single-owner camera capture with separate dequeue & post-#lease requeue */
int64_t oam_cam_open(coax_v_u8 path, int64_t w, int64_t h, int64_t fps);
int64_t oam_cam_width(void);
int64_t oam_cam_height(void);
int64_t oam_cam_fourcc(void);
int64_t oam_cam_dequeue(coax_v_u8 out);
int64_t oam_cam_requeue(int64_t buf_idx);
int64_t oam_cam_close(void);

/* v4l2loopback output */
int64_t oam_loop_open(coax_v_u8 path, int64_t w, int64_t h);
int64_t oam_loop_write(coax_v_u8 data);
int64_t oam_loop_close(void);

/* Portable AF_UNIX fanout sockets */
int64_t oam_listen(int64_t which, coax_v_u8 path);
int64_t oam_unlisten(int64_t which, coax_v_u8 path);
int64_t oam_accept(int64_t which);
int64_t oam_sock_read(int64_t h, coax_v_u8 out);
int64_t oam_sock_write(int64_t h, coax_v_u8 data);
int64_t oam_sock_close(int64_t h);
int64_t oam_poll(int64_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif
