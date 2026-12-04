/* Firm reason: 6 (narrow #boundary C11 OS shim for M5 media & input daemons: V4L2 camera dequeue + post-#lease requeue, v4l2loopback YUYV output, portable AF_UNIX fanout sockets, clock, signals, file I/O, and terminal dimensions) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "oa_media_boundary.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) && __has_include(<linux/videodev2.h>)
#include <linux/videodev2.h>
#define OAM_HAS_V4L2 1
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int oam_cstr(coax_v_u8 s, char *buf, size_t cap) {
  if (!buf || cap == 0 || s.count < 0 || (size_t)s.count >= cap) return -1;
  if (s.count > 0 && s.data) memcpy(buf, s.data, (size_t)s.count);
  buf[s.count] = '\0';
  return 0;
}

static void oam_nonblock_cloexec(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  int fdfl = fcntl(fd, F_GETFD, 0);
  if (fdfl >= 0) fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
}

static int64_t oam_write_all(int fd, coax_v_u8 s) {
  size_t off = 0;
  while (off < (size_t)s.count) {
    ssize_t w = write(fd, s.data + off, (size_t)s.count - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    off += (size_t)w;
  }
  return (int64_t)off;
}

int64_t oam_now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + (int64_t)(ts.tv_nsec / 1000);
}

int64_t oam_wall_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t)ts.tv_sec;
}

int64_t oam_sleep_ms(int64_t ms) {
  if (ms <= 0) return 0;
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
  return 0;
}

int64_t oam_self_pid(void) { return (int64_t)getpid(); }
int64_t oam_pid_alive(int64_t pid) { return (pid > 0 && kill((pid_t)pid, 0) == 0) ? 1 : 0; }
int64_t oam_pid_signal(int64_t pid, int64_t sig) { return (pid > 0 && kill((pid_t)pid, (int)sig) == 0) ? 0 : -1; }

int64_t oam_getenv(coax_v_u8 name, coax_v_u8 out) {
  char k[256];
  if (oam_cstr(name, k, sizeof(k)) < 0) return -1;
  const char *v = getenv(k);
  if (!v) return 0;
  size_t n = strlen(v);
  if ((int64_t)n > out.count) n = (size_t)out.count;
  if (n > 0 && out.data) memcpy(out.data, v, n);
  return (int64_t)n;
}

int64_t oam_stdout(coax_v_u8 s) { return oam_write_all(STDOUT_FILENO, s); }
int64_t oam_stderr(coax_v_u8 s) { return oam_write_all(STDERR_FILENO, s); }

int64_t oam_file_exists(coax_v_u8 path) {
  char p[4096];
  if (oam_cstr(path, p, sizeof(p)) < 0) return 0;
  return access(p, F_OK) == 0 ? 1 : 0;
}

int64_t oam_file_read(coax_v_u8 path, coax_v_u8 out) {
  char p[4096];
  if (oam_cstr(path, p, sizeof(p)) < 0) return -1;
  int fd = open(p, O_RDONLY);
  if (fd < 0) return -1;
  size_t got = 0;
  while (got < (size_t)out.count) {
    ssize_t r = read(fd, out.data + got, (size_t)out.count - got);
    if (r < 0) { if (errno == EINTR) continue; close(fd); return -1; }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  return (int64_t)got;
}

int64_t oam_file_write(coax_v_u8 path, coax_v_u8 data) {
  char p[4096];
  if (oam_cstr(path, p, sizeof(p)) < 0) return -1;
  int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return -1;
  int64_t rc = oam_write_all(fd, data);
  close(fd);
  return rc;
}

int64_t oam_file_remove(coax_v_u8 path) {
  char p[4096];
  if (oam_cstr(path, p, sizeof(p)) < 0) return -1;
  return unlink(p) == 0 ? 0 : -1;
}

int64_t oam_term_cols(void) {
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
  return 80;
}

int64_t oam_term_rows(void) {
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) return ws.ws_row;
  return 24;
}

/* ---- V4L2 camera with separate dequeue & post-#lease requeue ---- */

#define OAM_CAM_BUFS 4
static int g_cam_fd = -1;
static int64_t g_cam_w = 0, g_cam_h = 0, g_cam_fourcc = 0;
static int g_cam_nbufs = 0;
static int g_cam_held_idx = -1;
#ifdef OAM_HAS_V4L2
static void *g_cam_map[OAM_CAM_BUFS];
static size_t g_cam_len[OAM_CAM_BUFS];
static int oam_xioctl(int fd, unsigned long req, void *arg) {
  int r;
  do { r = ioctl(fd, req, arg); } while (r < 0 && errno == EINTR);
  return r;
}
#endif

int64_t oam_cam_close(void) {
#ifdef OAM_HAS_V4L2
  if (g_cam_fd >= 0) {
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    oam_xioctl(g_cam_fd, VIDIOC_STREAMOFF, &t);
    for (int i = 0; i < g_cam_nbufs; i++) {
      if (g_cam_map[i] && g_cam_map[i] != MAP_FAILED) munmap(g_cam_map[i], g_cam_len[i]);
      g_cam_map[i] = NULL;
    }
    close(g_cam_fd);
  }
#endif
  g_cam_fd = -1;
  g_cam_nbufs = 0;
  g_cam_held_idx = -1;
  return 0;
}

int64_t oam_cam_open(coax_v_u8 path, int64_t w, int64_t h, int64_t fps) {
  oam_cam_close();
#ifdef OAM_HAS_V4L2
  char p[256];
  if (oam_cstr(path, p, sizeof(p)) < 0) return -EINVAL;
  g_cam_fd = open(p, O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (g_cam_fd < 0) return -(int64_t)errno;
  struct v4l2_format f;
  memset(&f, 0, sizeof(f));
  f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  f.fmt.pix.width = (uint32_t)w;
  f.fmt.pix.height = (uint32_t)h;
  f.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
  if (oam_xioctl(g_cam_fd, VIDIOC_S_FMT, &f) < 0) {
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    if (oam_xioctl(g_cam_fd, VIDIOC_S_FMT, &f) < 0) { int e = errno; oam_cam_close(); return -(int64_t)e; }
  }
  g_cam_w = f.fmt.pix.width;
  g_cam_h = f.fmt.pix.height;
  g_cam_fourcc = f.fmt.pix.pixelformat;
  struct v4l2_streamparm sp;
  memset(&sp, 0, sizeof(sp));
  sp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  sp.parm.capture.timeperframe.numerator = 1;
  sp.parm.capture.timeperframe.denominator = (uint32_t)(fps > 0 ? fps : 30);
  (void)oam_xioctl(g_cam_fd, VIDIOC_S_PARM, &sp);
  struct v4l2_requestbuffers rb;
  memset(&rb, 0, sizeof(rb));
  rb.count = OAM_CAM_BUFS;
  rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  rb.memory = V4L2_MEMORY_MMAP;
  if (oam_xioctl(g_cam_fd, VIDIOC_REQBUFS, &rb) < 0) { int e = errno; oam_cam_close(); return -(int64_t)e; }
  g_cam_nbufs = rb.count > OAM_CAM_BUFS ? OAM_CAM_BUFS : (int)rb.count;
  for (int i = 0; i < g_cam_nbufs; i++) {
    struct v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = (uint32_t)i;
    if (oam_xioctl(g_cam_fd, VIDIOC_QUERYBUF, &b) < 0) { int e = errno; oam_cam_close(); return -(int64_t)e; }
    g_cam_len[i] = b.length;
    g_cam_map[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, g_cam_fd, b.m.offset);
    if (g_cam_map[i] == MAP_FAILED) { int e = errno; oam_cam_close(); return -(int64_t)e; }
    if (oam_xioctl(g_cam_fd, VIDIOC_QBUF, &b) < 0) { int e = errno; oam_cam_close(); return -(int64_t)e; }
  }
  enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (oam_xioctl(g_cam_fd, VIDIOC_STREAMON, &t) < 0) { int e = errno; oam_cam_close(); return -(int64_t)e; }
  return 0;
#else
  (void)path; (void)w; (void)h; (void)fps;
  return -(int64_t)ENOSYS;
#endif
}

int64_t oam_cam_width(void) { return g_cam_w; }
int64_t oam_cam_height(void) { return g_cam_h; }
int64_t oam_cam_fourcc(void) { return g_cam_fourcc; }

int64_t oam_cam_dequeue(coax_v_u8 out) {
#ifdef OAM_HAS_V4L2
  if (g_cam_fd < 0) return -EBADF;
  struct v4l2_buffer b;
  memset(&b, 0, sizeof(b));
  b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  b.memory = V4L2_MEMORY_MMAP;
  if (oam_xioctl(g_cam_fd, VIDIOC_DQBUF, &b) < 0) return errno == EAGAIN ? 0 : -(int64_t)errno;
  size_t n = b.bytesused ? b.bytesused : g_cam_len[b.index];
  if (n > g_cam_len[b.index]) n = g_cam_len[b.index];
  if ((int64_t)n > out.count) n = (size_t)out.count;
  if (n > 0) memcpy(out.data, g_cam_map[b.index], n);
  g_cam_held_idx = (int)b.index;
  return (int64_t)n;
#else
  (void)out;
  return -(int64_t)ENOSYS;
#endif
}

int64_t oam_cam_requeue(int64_t buf_idx) {
#ifdef OAM_HAS_V4L2
  if (g_cam_fd < 0) return -EBADF;
  int idx = buf_idx >= 0 ? (int)buf_idx : g_cam_held_idx;
  if (idx < 0 || idx >= g_cam_nbufs) return 0;
  struct v4l2_buffer b;
  memset(&b, 0, sizeof(b));
  b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  b.memory = V4L2_MEMORY_MMAP;
  b.index = (uint32_t)idx;
  g_cam_held_idx = -1;
  return oam_xioctl(g_cam_fd, VIDIOC_QBUF, &b) == 0 ? 0 : -(int64_t)errno;
#else
  (void)buf_idx;
  return 0;
#endif
}

/* ---- v4l2loopback output ---- */

static int g_loop_fd = -1;

int64_t oam_loop_close(void) {
  if (g_loop_fd >= 0) close(g_loop_fd);
  g_loop_fd = -1;
  return 0;
}

int64_t oam_loop_open(coax_v_u8 path, int64_t w, int64_t h) {
  oam_loop_close();
#ifdef OAM_HAS_V4L2
  char p[256];
  if (oam_cstr(path, p, sizeof(p)) < 0) return -EINVAL;
  g_loop_fd = open(p, O_RDWR | O_CLOEXEC);
  if (g_loop_fd < 0) return -(int64_t)errno;
  struct v4l2_format f;
  memset(&f, 0, sizeof(f));
  f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
  f.fmt.pix.width = (uint32_t)w;
  f.fmt.pix.height = (uint32_t)h;
  f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
  f.fmt.pix.sizeimage = (uint32_t)(w * h * 2);
  if (oam_xioctl(g_loop_fd, VIDIOC_S_FMT, &f) < 0) { int e = errno; oam_loop_close(); return -(int64_t)e; }
  return 0;
#else
  (void)path; (void)w; (void)h;
  return -(int64_t)ENOSYS;
#endif
}

int64_t oam_loop_write(coax_v_u8 data) {
  if (g_loop_fd < 0) return -EBADF;
  return oam_write_all(g_loop_fd, data);
}

/* ---- Portable AF_UNIX fanout sockets ---- */

#define OAM_LISTENERS 2
#define OAM_CONNS 16
static int g_lis[OAM_LISTENERS] = { -1, -1 };
static int g_conn_fd[OAM_CONNS];
static int g_conn_used[OAM_CONNS];

int64_t oam_listen(int64_t which, coax_v_u8 path) {
  signal(SIGPIPE, SIG_IGN);
  if (which < 0 || which >= OAM_LISTENERS) return -EINVAL;
  struct sockaddr_un a;
  memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  if (oam_cstr(path, a.sun_path, sizeof(a.sun_path)) < 0) return -ENAMETOOLONG;
  unlink(a.sun_path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -(int64_t)errno;
  oam_nonblock_cloexec(fd);
  if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 8) < 0) {
    int e = errno; close(fd); return -(int64_t)e;
  }
  chmod(a.sun_path, 0600);
  g_lis[which] = fd;
  return 0;
}

int64_t oam_unlisten(int64_t which, coax_v_u8 path) {
  if (which >= 0 && which < OAM_LISTENERS && g_lis[which] >= 0) {
    close(g_lis[which]);
    g_lis[which] = -1;
  }
  char p[256];
  if (oam_cstr(path, p, sizeof(p)) == 0) unlink(p);
  return 0;
}

int64_t oam_accept(int64_t which) {
  if (which < 0 || which >= OAM_LISTENERS || g_lis[which] < 0) return -1;
  int fd = accept(g_lis[which], NULL, NULL);
  if (fd < 0) return -1;
  oam_nonblock_cloexec(fd);
  for (int i = 0; i < OAM_CONNS; i++) {
    if (!g_conn_used[i]) { g_conn_used[i] = 1; g_conn_fd[i] = fd; return i; }
  }
  close(fd);
  return -1;
}

int64_t oam_sock_read(int64_t h, coax_v_u8 out) {
  if (h < 0 || h >= OAM_CONNS || !g_conn_used[h]) return -1;
  ssize_t n = read(g_conn_fd[h], out.data, (size_t)out.count);
  if (n > 0) return (int64_t)n;
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
  return -1;
}

int64_t oam_sock_write(int64_t h, coax_v_u8 data) {
  if (h < 0 || h >= OAM_CONNS || !g_conn_used[h]) return -1;
  ssize_t n = send(g_conn_fd[h], data.data, (size_t)data.count, MSG_NOSIGNAL);
  if (n >= 0) return (int64_t)n;
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
  return -1;
}

int64_t oam_sock_close(int64_t h) {
  if (h < 0 || h >= OAM_CONNS || !g_conn_used[h]) return -1;
  close(g_conn_fd[h]);
  g_conn_used[h] = 0;
  g_conn_fd[h] = -1;
  return 0;
}

int64_t oam_poll(int64_t timeout_ms) {
  struct pollfd pfds[OAM_LISTENERS + OAM_CONNS + 1];
  int n = 0;
  if (g_cam_fd >= 0) { pfds[n].fd = g_cam_fd; pfds[n].events = POLLIN; n++; }
  for (int i = 0; i < OAM_LISTENERS; i++) {
    if (g_lis[i] >= 0) { pfds[n].fd = g_lis[i]; pfds[n].events = POLLIN; n++; }
  }
  for (int i = 0; i < OAM_CONNS; i++) {
    if (g_conn_used[i]) { pfds[n].fd = g_conn_fd[i]; pfds[n].events = POLLIN; n++; }
  }
  if (n == 0) { if (timeout_ms > 0) oam_sleep_ms(timeout_ms); return 0; }
  int r = poll(pfds, (nfds_t)n, (int)timeout_ms);
  return r < 0 ? 0 : r;
}
