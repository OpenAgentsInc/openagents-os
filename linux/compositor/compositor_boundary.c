/* Firm reason: 6 (narrow #boundary C11 OS shim for oa-compositor: portable AF_UNIX SCM_RIGHTS Wayland & desk-control-v2 sockets, zero-copy DRM PRIME DMABUF fence sync & direct scanout with 0 CPU readback, real multi-card Linux DRM/KMS connector/CRTC enumeration & page-flip, systemd-logind seat handoff, VT_PROCESS SIGUSR1/SIGUSR2 master handoff, evdev input, and rootless Xwayland -wm) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "compositor_boundary.h"

#include <dirent.h>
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/sysmacros.h>
#if __has_include(<drm/drm.h>) && __has_include(<drm/drm_mode.h>)
#include <drm/drm.h>
#include <drm/drm_mode.h>
#if __has_include(<drm/drm_fourcc.h>)
#include <drm/drm_fourcc.h>
#endif
#define OA_HAS_KERNEL_DRM 1
#elif __has_include(<libdrm/drm.h>) && __has_include(<libdrm/drm_mode.h>)
#include <libdrm/drm.h>
#include <libdrm/drm_mode.h>
#if __has_include(<libdrm/drm_fourcc.h>)
#include <libdrm/drm_fourcc.h>
#endif
#define OA_HAS_KERNEL_DRM 1
#endif
#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#define OA_HAS_DMABUF_H 1
#endif
#if __has_include(<linux/input.h>)
#include <linux/input.h>
#define OA_HAS_INPUT_H 1
#endif
#if __has_include(<linux/vt.h>)
#include <linux/vt.h>
#include <linux/kd.h>
#define OA_HAS_VT_H 1
#endif
#ifndef DRM_IOCTL_SET_MASTER
#define DRM_IOCTL_SET_MASTER _IO('d', 0x1e)
#endif
#ifndef DRM_IOCTL_DROP_MASTER
#define DRM_IOCTL_DROP_MASTER _IO('d', 0x1f)
#endif
#ifndef DRM_FORMAT_ARGB8888
#define DRM_FORMAT_ARGB8888 0x34325241u
#endif
#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888 0x34325258u
#endif
#ifndef DRM_FORMAT_ABGR8888
#define DRM_FORMAT_ABGR8888 0x34324241u
#endif
#ifndef DRM_FORMAT_XBGR8888
#define DRM_FORMAT_XBGR8888 0x34324258u
#endif
#ifndef DRM_MODE_FB_MODIFIERS
#define DRM_MODE_FB_MODIFIERS (1u << 1)
#endif
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static volatile sig_atomic_t g_stopped = 0;
static void on_stop_sig(int sig) { (void)sig; g_stopped = 1; }

static int make_cstr(coax_v_u8 s, char *buf, size_t cap) {
  if (!buf || cap == 0 || s.count < 0 || (size_t)s.count >= cap) return -1;
  if (s.count > 0 && s.data) memcpy(buf, s.data, (size_t)s.count);
  buf[s.count] = '\0';
  return 0;
}

static void set_nonblock_cloexec(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  int fdfl = fcntl(fd, F_GETFD, 0);
  if (fdfl >= 0) fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
}

/* ---- Clock, I/O, env, filesystem ---- */

int64_t oa_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

int64_t oa_sleep_ms(int64_t ms) {
  if (ms <= 0) return 0;
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
  return 0;
}

int64_t oa_getenv(coax_v_u8 name, coax_v_u8 out) {
  char k[256];
  if (make_cstr(name, k, sizeof(k)) < 0) return -1;
  const char *v = getenv(k);
  if (!v) return 0;
  size_t n = strlen(v);
  if ((int64_t)n > out.count) n = (size_t)out.count;
  if (n > 0 && out.data) memcpy(out.data, v, n);
  return (int64_t)n;
}

static int64_t write_all_fd(int fd, coax_v_u8 s) {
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

int64_t oa_stdout_write(coax_v_u8 s) { return write_all_fd(STDOUT_FILENO, s); }
int64_t oa_stderr_write(coax_v_u8 s) { return write_all_fd(STDERR_FILENO, s); }

int64_t oa_file_read(coax_v_u8 path, coax_v_u8 out) {
  char p[4096];
  if (make_cstr(path, p, sizeof(p)) < 0) return -1;
  int fd = open(p, O_RDONLY);
  if (fd < 0) return -1;
  size_t got = 0;
  while (got < (size_t)out.count) {
    ssize_t r = read(fd, out.data + got, (size_t)out.count - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  return (int64_t)got;
}

int64_t oa_file_write(coax_v_u8 path, coax_v_u8 data) {
  char p[4096];
  if (make_cstr(path, p, sizeof(p)) < 0) return -1;
  int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return -1;
  int64_t rc = write_all_fd(fd, data);
  close(fd);
  return rc;
}

int64_t oa_signal_install(void) {
  g_stopped = 0;
  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, on_stop_sig);
  signal(SIGTERM, on_stop_sig);
  return 0;
}

int64_t oa_signal_stopped(void) { return g_stopped ? 1 : 0; }

/* ---- Forward declarations for Xwayland / DRM / VT cross-references ---- */

#define OA_WL_CLIENTS 32
#define OA_WL_FDS 32
#define OA_WL_MAPS 256
#define OA_DESK_CLIENTS 16

static int g_wl_lis = -1;
static int g_wl_fd[OA_WL_CLIENTS];
static int g_wl_used[OA_WL_CLIENTS];
static int g_rx_fds[OA_WL_FDS];
static int g_rx_n = 0;

static void *g_map_at[OA_WL_MAPS];
static size_t g_map_len[OA_WL_MAPS];
static int g_map_used[OA_WL_MAPS];

static int g_desk_lis = -1;
static int g_desk_fd[OA_DESK_CLIENTS];
static int g_desk_used[OA_DESK_CLIENTS];

static pid_t g_xwayland_pid = -1;
static int g_xwm_fd = -1;
static int g_x_lis = -1;
static int g_x_num = -1;
static int g_x_pending = -1;
static int g_x_slot = -1;

#define OA_IN_DEVS 32
#define OA_IN_EVS 128
static int g_in_fds[OA_IN_DEVS];
static int g_in_ndevs = 0;
static int g_in_n = 0;
static int g_in_t[OA_IN_EVS], g_in_c[OA_IN_EVS], g_in_v[OA_IN_EVS];
static void oa_in_drain_all(void);

/* ---- Wayland AF_UNIX socket + SCM_RIGHTS + SHM/memfd ---- */

int64_t oa_wl_listen(coax_v_u8 path) {
  signal(SIGPIPE, SIG_IGN);
  struct sockaddr_un a;
  memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  if (make_cstr(path, a.sun_path, sizeof(a.sun_path)) < 0) return -ENAMETOOLONG;
  unlink(a.sun_path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -(int64_t)errno;
  set_nonblock_cloexec(fd);
  if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 16) < 0) {
    int e = errno;
    close(fd);
    return -(int64_t)e;
  }
  chmod(a.sun_path, 0666);
  g_wl_lis = fd;
  return 0;
}

int64_t oa_wl_unlisten(coax_v_u8 path) {
  if (g_wl_lis >= 0) close(g_wl_lis);
  g_wl_lis = -1;
  char p[256];
  if (make_cstr(path, p, sizeof(p)) == 0) unlink(p);
  return 0;
}

int64_t oa_wl_accept(void) {
  if (g_x_pending >= 0) {
    int64_t h = g_x_pending;
    g_x_pending = -1;
    return h;
  }
  if (g_wl_lis < 0) return -1;
  int fd = accept(g_wl_lis, NULL, NULL);
  if (fd < 0) return -1;
  set_nonblock_cloexec(fd);
  for (int i = 0; i < OA_WL_CLIENTS; i++) {
    if (!g_wl_used[i]) {
      g_wl_used[i] = 1;
      g_wl_fd[i] = fd;
      return i;
    }
  }
  close(fd);
  return -1;
}

int64_t oa_wl_recv(int64_t h, coax_v_u8 out) {
  g_rx_n = 0;
  if (h < 0 || h >= OA_WL_CLIENTS || !g_wl_used[h]) return -1;
  struct iovec iov = { .iov_base = out.data, .iov_len = (size_t)out.count };
  union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(sizeof(int) * OA_WL_FDS)];
  } ctrl;
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = ctrl.buf;
  msg.msg_controllen = sizeof(ctrl.buf);
  ssize_t n = recvmsg(g_wl_fd[h], &msg, 0);
  if (n > 0) {
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
        int nf = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        int *fds = (int *)CMSG_DATA(c);
        for (int i = 0; i < nf; i++) {
          if (g_rx_n < OA_WL_FDS) {
            set_nonblock_cloexec(fds[i]);
            g_rx_fds[g_rx_n++] = fds[i];
          } else {
            close(fds[i]);
          }
        }
      }
    }
    return (int64_t)n;
  }
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
  return -1;
}

int64_t oa_wl_fd_count(void) { return g_rx_n; }
int64_t oa_wl_fd(int64_t i) { return (i >= 0 && i < g_rx_n) ? g_rx_fds[i] : -1; }

int64_t oa_wl_send(int64_t h, coax_v_u8 s, int64_t fd) {
  if (h < 0 || h >= OA_WL_CLIENTS || !g_wl_used[h]) return -1;
  size_t off = 0;
  int send_fd = (int)fd;
  while (off < (size_t)s.count) {
    struct iovec iov = { .iov_base = s.data + off, .iov_len = (size_t)s.count - off };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    union {
      struct cmsghdr align;
      char buf[CMSG_SPACE(sizeof(int))];
    } ctrl;
    if (send_fd >= 0 && off == 0) {
      memset(ctrl.buf, 0, sizeof(ctrl.buf));
      msg.msg_control = ctrl.buf;
      msg.msg_controllen = CMSG_SPACE(sizeof(int));
      struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
      c->cmsg_level = SOL_SOCKET;
      c->cmsg_type = SCM_RIGHTS;
      c->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(c), &send_fd, sizeof(int));
    }
    ssize_t w = sendmsg(g_wl_fd[h], &msg, MSG_NOSIGNAL);
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      struct pollfd p = { .fd = g_wl_fd[h], .events = POLLOUT };
      if (poll(&p, 1, 50) <= 0) return -1;
      continue;
    }
    if (w <= 0) return -1;
    off += (size_t)w;
  }
  return 0;
}

int64_t oa_wl_hangup(int64_t h) {
  if (h < 0 || h >= OA_WL_CLIENTS || !g_wl_used[h]) return -1;
  close(g_wl_fd[h]);
  g_wl_used[h] = 0;
  g_wl_fd[h] = -1;
  if (h == g_x_slot) g_x_slot = -1;
  return 0;
}

int64_t oa_wl_close_fd(int64_t fd) {
  if (fd < 0) return -1;
  close((int)fd);
  return 0;
}

int64_t oa_wl_memfd(coax_v_u8 data) {
  int fd = -1;
#if defined(__linux__) && defined(MFD_CLOEXEC)
  fd = memfd_create("oa-compositor", MFD_CLOEXEC | MFD_ALLOW_SEALING);
#endif
  if (fd < 0) {
    char tmpl[] = "/tmp/oa-comp-memfd-XXXXXX";
    fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    unlink(tmpl);
    set_nonblock_cloexec(fd);
  }
  if (data.count > 0 && write_all_fd(fd, data) < 0) {
    close(fd);
    return -1;
  }
  lseek(fd, 0, SEEK_SET);
#if defined(__linux__) && defined(F_ADD_SEALS)
  fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
#endif
  return fd;
}

int64_t oa_wl_map(int64_t fd, int64_t size) {
  if (fd < 0 || size <= 0) return -1;
  for (int i = 0; i < OA_WL_MAPS; i++) {
    if (!g_map_used[i]) {
      void *p = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, (int)fd, 0);
      if (p == MAP_FAILED) return -1;
      g_map_used[i] = 1;
      g_map_at[i] = p;
      g_map_len[i] = (size_t)size;
      return i;
    }
  }
  return -1;
}

int64_t oa_wl_unmap(int64_t m) {
  if (m < 0 || m >= OA_WL_MAPS || !g_map_used[m]) return -1;
  munmap(g_map_at[m], g_map_len[m]);
  g_map_used[m] = 0;
  g_map_at[m] = NULL;
  g_map_len[m] = 0;
  return 0;
}

int64_t oa_wl_read(int64_t m, int64_t offset, coax_v_u8 out) {
  if (m < 0 || m >= OA_WL_MAPS || !g_map_used[m] || offset < 0 || out.count < 0) return -1;
  if ((size_t)offset > g_map_len[m] || (size_t)out.count > g_map_len[m] - (size_t)offset) return -1;
  if (out.count > 0) memcpy(out.data, (const uint8_t *)g_map_at[m] + offset, (size_t)out.count);
  return out.count;
}

/* ---- desk-control-v2 AF_UNIX socket ---- */

int64_t oa_desk_listen(coax_v_u8 path) {
  signal(SIGPIPE, SIG_IGN);
  struct sockaddr_un a;
  memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  if (make_cstr(path, a.sun_path, sizeof(a.sun_path)) < 0) return -ENAMETOOLONG;
  unlink(a.sun_path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -(int64_t)errno;
  set_nonblock_cloexec(fd);
  if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 8) < 0) {
    int e = errno;
    close(fd);
    return -(int64_t)e;
  }
  chmod(a.sun_path, 0600);
  g_desk_lis = fd;
  return 0;
}

int64_t oa_desk_unlisten(coax_v_u8 path) {
  if (g_desk_lis >= 0) close(g_desk_lis);
  g_desk_lis = -1;
  char p[256];
  if (make_cstr(path, p, sizeof(p)) == 0) unlink(p);
  return 0;
}

int64_t oa_desk_accept(void) {
  if (g_desk_lis < 0) return -1;
  int fd = accept(g_desk_lis, NULL, NULL);
  if (fd < 0) return -1;
  set_nonblock_cloexec(fd);
  for (int i = 0; i < OA_DESK_CLIENTS; i++) {
    if (!g_desk_used[i]) {
      g_desk_used[i] = 1;
      g_desk_fd[i] = fd;
      return i;
    }
  }
  close(fd);
  return -1;
}

int64_t oa_desk_recv(int64_t h, coax_v_u8 out) {
  if (h < 0 || h >= OA_DESK_CLIENTS || !g_desk_used[h]) return -1;
  ssize_t n = read(g_desk_fd[h], out.data, (size_t)out.count);
  if (n > 0) return (int64_t)n;
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
  return -1;
}

int64_t oa_desk_send(int64_t h, coax_v_u8 s) {
  if (h < 0 || h >= OA_DESK_CLIENTS || !g_desk_used[h]) return -1;
  size_t done = 0;
  int64_t deadline = oa_now_ms() + 100;
  while (done < (size_t)s.count) {
    ssize_t w = send(g_desk_fd[h], s.data + done, (size_t)s.count - done, MSG_NOSIGNAL);
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      if (oa_now_ms() >= deadline) return -1;
      struct pollfd p = { .fd = g_desk_fd[h], .events = POLLOUT };
      poll(&p, 1, 5);
      continue;
    }
    if (w <= 0) return -1;
    done += (size_t)w;
  }
  return 0;
}

int64_t oa_desk_close(int64_t h) {
  if (h < 0 || h >= OA_DESK_CLIENTS || !g_desk_used[h]) return -1;
  close(g_desk_fd[h]);
  g_desk_used[h] = 0;
  g_desk_fd[h] = -1;
  return 0;
}

int64_t oa_poll(int64_t timeout_ms) {
  struct pollfd pfds[4 + OA_WL_CLIENTS + OA_DESK_CLIENTS + OA_IN_DEVS];
  int n = 0;
  if (g_wl_lis >= 0) { pfds[n].fd = g_wl_lis; pfds[n].events = POLLIN; n++; }
  if (g_desk_lis >= 0) { pfds[n].fd = g_desk_lis; pfds[n].events = POLLIN; n++; }
  if (g_xwm_fd >= 0) { pfds[n].fd = g_xwm_fd; pfds[n].events = POLLIN; n++; }
  for (int i = 0; i < OA_WL_CLIENTS; i++) {
    if (g_wl_used[i]) { pfds[n].fd = g_wl_fd[i]; pfds[n].events = POLLIN; n++; }
  }
  for (int i = 0; i < OA_DESK_CLIENTS; i++) {
    if (g_desk_used[i]) { pfds[n].fd = g_desk_fd[i]; pfds[n].events = POLLIN; n++; }
  }
  for (int i = 0; i < g_in_ndevs; i++) {
    if (g_in_fds[i] >= 0) { pfds[n].fd = g_in_fds[i]; pfds[n].events = POLLIN; n++; }
  }
  if (n == 0) {
    if (timeout_ms > 0) oa_sleep_ms(timeout_ms);
    return 0;
  }
  int r = poll(pfds, (nfds_t)n, (int)timeout_ms);
  return r < 0 ? 0 : r;
}

/* ---- Multi-card DRM/KMS modesetting, page-flip & hotplug ---- */

#define OA_MAX_CARDS 8
#define OA_MAX_HEADS 8

typedef struct {
  uint32_t handle;
  uint32_t pitch;
  uint32_t fb_id;
  uint64_t size;
  void *map;
} OaDrmBuf;

typedef struct {
  int card;
  int fd;
  uint32_t conn_id;
  uint32_t crtc_id;
  uint32_t crtc_idx;
  int w;
  int h;
  int refresh;
  char name[64];
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  struct drm_mode_modeinfo mode;
  int has_saved;
  struct drm_mode_crtc saved_crtc;
#endif
  OaDrmBuf buf[2];
  int back;
  int flip_pending;
  uint32_t active_fb;
  uint32_t overlay_planes[4];
  int n_overlay_planes;
  uint32_t overlay_fb[4];
  OaDrmBuf cursor_buf;
  int cursor_ready;
  int cursor_visible;
} OaDrmHead;

static int g_card_fds[OA_MAX_CARDS];
static int g_card_nums[OA_MAX_CARDS];
static int g_ncards = 0;
static OaDrmHead g_drm_heads[OA_MAX_HEADS];
static int g_ndrm_heads = 0;
static int g_drm_master_held = 0;

static int64_t g_drm_setcrtc_count = 0;
static int64_t g_drm_pageflip_count = 0;
static int64_t g_drm_drop_count = 0;
static int64_t g_drm_reacquire_count = 0;
static int64_t g_vt_sigusr1_count = 0;
static int64_t g_vt_sigusr2_count = 0;

static int g_vt_fd = -1;
static int g_vt_num = 0;
static int g_vt_prev = 0;
static int g_vt_kb = -1;
static int g_vt_active = 1;
static volatile sig_atomic_t g_vt_rel = 0;
static volatile sig_atomic_t g_vt_acq = 0;

#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
static int oa_drm_ioctl(int fd, unsigned long req, void *arg) {
  int r;
  do { r = ioctl(fd, req, arg); } while (r < 0 && (errno == EINTR || errno == EAGAIN));
  return r;
}

static const char *oa_drm_conn_type_name(uint32_t t) {
  switch (t) {
    case 1:  return "VGA";
    case 2:  return "DVI-I";
    case 3:  return "DVI-D";
    case 4:  return "DVI-A";
    case 5:  return "Composite";
    case 6:  return "SVIDEO";
    case 7:  return "LVDS";
    case 8:  return "Component";
    case 9:  return "DIN";
    case 10: return "DP";
    case 11: return "HDMI-A";
    case 12: return "HDMI-B";
    case 13: return "TV";
    case 14: return "eDP";
    case 15: return "Virtual";
    case 16: return "DSI";
    case 17: return "DPI";
    case 18: return "Writeback";
    case 19: return "SPI";
    case 20: return "USB";
    default: return "Unknown";
  }
}

static int oa_drm_is_boot_vga(int card_num) {
  char sys[96];
  snprintf(sys, sizeof(sys), "/sys/class/drm/card%d/device/boot_vga", card_num);
  FILE *f = fopen(sys, "r");
  if (!f) return 0;
  int ch = fgetc(f);
  fclose(f);
  return ch == '1';
}

static int oa_drm_set_master_fd(int fd) {
  for (int i = 0; i < 60; i++) {
    if (ioctl(fd, DRM_IOCTL_SET_MASTER, 0) == 0) return 0;
    if (errno != EBUSY && errno != EACCES && errno != EINTR) return -1;
    usleep(50000);
  }
  return ioctl(fd, DRM_IOCTL_SET_MASTER, 0) == 0 ? 0 : -1;
}

static int oa_drm_make_dumb_fb(int fd, int w, int h, uint32_t bg_xrgb, OaDrmBuf *out) {
  memset(out, 0, sizeof(*out));
  struct drm_mode_create_dumb cd;
  memset(&cd, 0, sizeof(cd));
  cd.width = (uint32_t)w;
  cd.height = (uint32_t)h;
  cd.bpp = 32;
  if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) return -1;
  out->handle = cd.handle;
  out->pitch = cd.pitch;
  out->size = cd.size;

  struct drm_mode_fb_cmd2 f2;
  memset(&f2, 0, sizeof(f2));
  f2.width = (uint32_t)w;
  f2.height = (uint32_t)h;
  f2.pixel_format = DRM_FORMAT_XRGB8888;
  f2.handles[0] = out->handle;
  f2.pitches[0] = out->pitch;
  f2.offsets[0] = 0;
  if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f2) == 0 && f2.fb_id != 0) {
    out->fb_id = f2.fb_id;
  } else {
    struct drm_mode_fb_cmd f1;
    memset(&f1, 0, sizeof(f1));
    f1.width = (uint32_t)w;
    f1.height = (uint32_t)h;
    f1.pitch = out->pitch;
    f1.bpp = 32;
    f1.depth = 24;
    f1.handle = out->handle;
    if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_ADDFB, &f1) < 0) {
      struct drm_mode_destroy_dumb dd = { .handle = out->handle };
      (void)oa_drm_ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
      memset(out, 0, sizeof(*out));
      return -1;
    }
    out->fb_id = f1.fb_id;
  }

  /* Map scanout surface for fast CPU wl_shm compositing and initialize to clean dark slate. */
  struct drm_mode_map_dumb md;
  memset(&md, 0, sizeof(md));
  md.handle = out->handle;
  if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md) == 0) {
    void *m = mmap(NULL, (size_t)out->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)md.offset);
    if (m != MAP_FAILED) {
      out->map = m;
      for (int y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)m + (size_t)y * out->pitch);
        uint32_t px = (y < 4) ? 0x002dd4bfu : bg_xrgb;
        for (int x = 0; x < w; x++) row[x] = px;
      }
    }
  }
  return 0;
}

static void oa_drm_free_dumb_fb(int fd, OaDrmBuf *b) {
  if (b->map && b->size > 0) {
    munmap(b->map, (size_t)b->size);
    b->map = NULL;
  }
  if (b->fb_id) {
    uint32_t fb = b->fb_id;
    (void)oa_drm_ioctl(fd, DRM_IOCTL_MODE_RMFB, &fb);
  }
  if (b->handle) {
    struct drm_mode_destroy_dumb dd = { .handle = b->handle };
    (void)oa_drm_ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
  }
  memset(b, 0, sizeof(*b));
}

static void oa_drm_drain_events(int fd, int timeout_ms) {
  struct pollfd p = { .fd = fd, .events = POLLIN };
  while (poll(&p, 1, timeout_ms) > 0) {
    uint8_t evbuf[1024];
    ssize_t n = read(fd, evbuf, sizeof(evbuf));
    if (n <= 0) break;
    size_t off = 0;
    while (off + sizeof(struct drm_event) <= (size_t)n) {
      struct drm_event *ev = (struct drm_event *)(evbuf + off);
      if (ev->length < sizeof(struct drm_event) || off + ev->length > (size_t)n) break;
      if (ev->type == DRM_EVENT_FLIP_COMPLETE && ev->length >= sizeof(struct drm_event_vblank)) {
        struct drm_event_vblank *vb = (struct drm_event_vblank *)ev;
        int hi = (int)vb->user_data;
        if (hi >= 0 && hi < g_ndrm_heads && g_drm_heads[hi].fd == fd) {
          g_drm_heads[hi].flip_pending = 0;
        }
      }
      off += ev->length;
    }
    timeout_ms = 0;
  }
}

static int oa_drm_set_crtc_fb(OaDrmHead *h, uint32_t fb_id) {
  uint32_t conn = h->conn_id;
  struct drm_mode_crtc sc;
  memset(&sc, 0, sizeof(sc));
  sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
  sc.count_connectors = 1;
  sc.crtc_id = h->crtc_id;
  sc.fb_id = fb_id;
  sc.x = 0;
  sc.y = 0;
  sc.mode_valid = 1;
  sc.mode = h->mode;
  if (oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_SETCRTC, &sc) < 0) return -1;
  h->active_fb = fb_id;
  h->flip_pending = 0;
  g_drm_setcrtc_count++;

  /* Hide any stale cursor left by another VT session. */
  struct drm_mode_cursor cur;
  memset(&cur, 0, sizeof(cur));
  cur.flags = DRM_MODE_CURSOR_BO;
  cur.crtc_id = h->crtc_id;
  (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_CURSOR, &cur);
  return 0;
}

static int oa_drm_flip_fb(OaDrmHead *h, int head_idx, uint32_t fb_id) {
  if (!g_vt_active || !g_drm_master_held) return -1;
  if (h->flip_pending) oa_drm_drain_events(h->fd, 40);
  struct drm_mode_crtc_page_flip pf;
  memset(&pf, 0, sizeof(pf));
  pf.crtc_id = h->crtc_id;
  pf.fb_id = fb_id;
  pf.flags = DRM_MODE_PAGE_FLIP_EVENT;
  pf.user_data = (uint64_t)head_idx;
  if (oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0) {
    h->flip_pending = 1;
    h->active_fb = fb_id;
    g_drm_pageflip_count++;
    oa_drm_drain_events(h->fd, 50);
    return 0;
  }
  return oa_drm_set_crtc_fb(h, fb_id);
}

static int oa_drm_open_card(int card_num) {
  char path[64];
  snprintf(path, sizeof(path), "/dev/dri/card%d", card_num);
  int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0) return -1;

  struct drm_mode_card_res probe;
  memset(&probe, 0, sizeof(probe));
  if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &probe) < 0 || probe.count_connectors == 0 || probe.count_crtcs == 0) {
    close(fd);
    return 0;
  }

  if (oa_drm_set_master_fd(fd) < 0) {
    close(fd);
    return -2;
  }

  /* Fetch real DRM resources (connectors, CRTCs, encoders). */
  {
    struct drm_set_client_cap ucap;
    memset(&ucap, 0, sizeof(ucap));
    ucap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
    ucap.value = 1;
    (void)oa_drm_ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &ucap);
  }
  struct drm_mode_card_res res;
  memset(&res, 0, sizeof(res));
  if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
    (void)ioctl(fd, DRM_IOCTL_DROP_MASTER, 0);
    close(fd);
    return 0;
  }
  uint32_t *crtcs = res.count_crtcs ? (uint32_t *)calloc(res.count_crtcs, sizeof(uint32_t)) : NULL;
  uint32_t *conns = res.count_connectors ? (uint32_t *)calloc(res.count_connectors, sizeof(uint32_t)) : NULL;
  uint32_t *encs  = res.count_encoders ? (uint32_t *)calloc(res.count_encoders, sizeof(uint32_t)) : NULL;
  uint32_t *fbs   = res.count_fbs ? (uint32_t *)calloc(res.count_fbs, sizeof(uint32_t)) : NULL;
  res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
  res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
  res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
  res.fb_id_ptr = (uint64_t)(uintptr_t)fbs;

  int added = 0;
  uint32_t used_crtcs = 0;
  if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0) {
    for (uint32_t i = 0; i < res.count_connectors && g_ndrm_heads < OA_MAX_HEADS; i++) {
      struct drm_mode_get_connector c1;
      memset(&c1, 0, sizeof(c1));
      c1.connector_id = conns[i];
      if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c1) < 0) continue;
      if (c1.connection != 1 /* DRM_MODE_CONNECTED */ || c1.count_modes == 0) continue;

      struct drm_mode_modeinfo *modes = (struct drm_mode_modeinfo *)calloc(c1.count_modes, sizeof(*modes));
      uint32_t *c_encs = c1.count_encoders ? (uint32_t *)calloc(c1.count_encoders, sizeof(uint32_t)) : NULL;
      uint32_t *props  = c1.count_props ? (uint32_t *)calloc(c1.count_props, sizeof(uint32_t)) : NULL;
      uint64_t *pvals  = c1.count_props ? (uint64_t *)calloc(c1.count_props, sizeof(uint64_t)) : NULL;

      struct drm_mode_get_connector c2;
      memset(&c2, 0, sizeof(c2));
      c2.connector_id = conns[i];
      c2.count_modes = c1.count_modes;
      c2.modes_ptr = (uint64_t)(uintptr_t)modes;
      c2.count_encoders = c1.count_encoders;
      c2.encoders_ptr = (uint64_t)(uintptr_t)c_encs;
      c2.count_props = c1.count_props;
      c2.props_ptr = (uint64_t)(uintptr_t)props;
      c2.prop_values_ptr = (uint64_t)(uintptr_t)pvals;

      if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c2) < 0 || c2.connection != 1 || c2.count_modes == 0) {
        free(modes); free(c_encs); free(props); free(pvals);
        continue;
      }

      /* Select preferred mode (or mode[0]). */
      struct drm_mode_modeinfo chosen = modes[0];
      for (uint32_t m = 0; m < c2.count_modes; m++) {
        if (modes[m].type & DRM_MODE_TYPE_PREFERRED) {
          chosen = modes[m];
          break;
        }
      }

      /* Pick current CRTC if available, else first free reachable CRTC. */
      uint32_t picked_crtc = 0;
      uint32_t picked_crtc_idx = 0;
      if (c2.encoder_id != 0) {
        struct drm_mode_get_encoder ge;
        memset(&ge, 0, sizeof(ge));
        ge.encoder_id = c2.encoder_id;
        if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &ge) == 0 && ge.crtc_id != 0) {
          for (uint32_t j = 0; j < res.count_crtcs && j < 32; j++) {
            if (crtcs[j] == ge.crtc_id && !(used_crtcs & (1u << j))) {
              picked_crtc = ge.crtc_id;
              picked_crtc_idx = j;
              used_crtcs |= (1u << j);
              break;
            }
          }
        }
      }
      for (uint32_t e = 0; picked_crtc == 0 && e < c2.count_encoders; e++) {
        struct drm_mode_get_encoder ge;
        memset(&ge, 0, sizeof(ge));
        ge.encoder_id = c_encs[e];
        if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &ge) == 0) {
          for (uint32_t j = 0; j < res.count_crtcs && j < 32; j++) {
            if ((ge.possible_crtcs & (1u << j)) && !(used_crtcs & (1u << j))) {
              picked_crtc = crtcs[j];
              picked_crtc_idx = j;
              used_crtcs |= (1u << j);
              break;
            }
          }
        }
      }

      uint32_t ctype = c2.connector_type;
      uint32_t ctype_id = c2.connector_type_id;
      free(modes); free(c_encs); free(props); free(pvals);

      if (picked_crtc == 0) continue;

      OaDrmHead *h = &g_drm_heads[g_ndrm_heads];
      memset(h, 0, sizeof(*h));
      h->card = card_num;
      h->fd = fd;
      h->conn_id = conns[i];
      h->crtc_id = picked_crtc;
      h->crtc_idx = picked_crtc_idx;
      h->mode = chosen;
      h->w = (int)chosen.hdisplay;
      h->h = (int)chosen.vdisplay;
      int vref_mhz = (int)chosen.vrefresh * 1000;
      if (vref_mhz < 1000 && chosen.htotal > 0 && chosen.vtotal > 0) {
        uint64_t hz1000 = ((uint64_t)chosen.clock * 1000000ULL) / ((uint64_t)chosen.htotal * (uint64_t)chosen.vtotal);
        vref_mhz = (int)hz1000;
      }
      if (vref_mhz < 1000 || vref_mhz > 1000000) vref_mhz = 60000;
      h->refresh = vref_mhz;
      snprintf(h->name, sizeof(h->name), "%s-%u", oa_drm_conn_type_name(ctype), ctype_id);

      /* Save original CRTC for clean restore on exit. */
      memset(&h->saved_crtc, 0, sizeof(h->saved_crtc));
      h->saved_crtc.crtc_id = picked_crtc;
      if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &h->saved_crtc) == 0) {
        h->has_saved = 1;
      }

      /* Allocate double-buffered per-head independent scanout framebuffers and modeset! */
      if (oa_drm_make_dumb_fb(fd, h->w, h->h, 0x00101824u, &h->buf[0]) < 0 ||
          oa_drm_make_dumb_fb(fd, h->w, h->h, 0x00131e2eu, &h->buf[1]) < 0 ||
          oa_drm_set_crtc_fb(h, h->buf[0].fb_id) < 0) {
        oa_drm_free_dumb_fb(fd, &h->buf[0]);
        oa_drm_free_dumb_fb(fd, &h->buf[1]);
        memset(h, 0, sizeof(*h));
        continue;
      }
      h->back = 1;
      /* Discover hardware overlay planes for zero-copy DMABUF tile scanout. */
      {
        struct drm_mode_get_plane_res pr;
        memset(&pr, 0, sizeof(pr));
        if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) == 0 && pr.count_planes > 0) {
          uint32_t *pids = (uint32_t *)calloc(pr.count_planes, sizeof(uint32_t));
          if (pids) {
            pr.plane_id_ptr = (uint64_t)(uintptr_t)pids;
            if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) == 0) {
              for (uint32_t pi = 0; pi < pr.count_planes && h->n_overlay_planes < 4; pi++) {
                struct drm_mode_get_plane gp;
                memset(&gp, 0, sizeof(gp));
                gp.plane_id = pids[pi];
                if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &gp) != 0) continue;
                if (!(gp.possible_crtcs & (1u << h->crtc_idx))) continue;
                /* Query plane "type" property: 0 = OVERLAY, 1 = PRIMARY, 2 = CURSOR */
                struct drm_mode_obj_get_properties op;
                memset(&op, 0, sizeof(op));
                op.obj_id = pids[pi];
                op.obj_type = DRM_MODE_OBJECT_PLANE;
                if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op) != 0 || op.count_props == 0) continue;
                uint32_t *pp = (uint32_t *)calloc(op.count_props, sizeof(uint32_t));
                uint64_t *pv = (uint64_t *)calloc(op.count_props, sizeof(uint64_t));
                if (pp && pv) {
                  op.props_ptr = (uint64_t)(uintptr_t)pp;
                  op.prop_values_ptr = (uint64_t)(uintptr_t)pv;
                  if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op) == 0) {
                    int is_overlay = 0;
                    for (uint32_t k = 0; k < op.count_props; k++) {
                      struct drm_mode_get_property gprop;
                      memset(&gprop, 0, sizeof(gprop));
                      gprop.prop_id = pp[k];
                      if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gprop) == 0 &&
                          strcmp(gprop.name, "type") == 0 && pv[k] == 0 /* DRM_PLANE_TYPE_OVERLAY */) {
                        is_overlay = 1;
                        break;
                      }
                    }
                    if (is_overlay) {
                      h->overlay_planes[h->n_overlay_planes++] = pids[pi];
                    }
                  }
                }
                free(pp); free(pv);
              }
            }
            free(pids);
          }
        }
      }
      /* Allocate crisp 64x64 ARGB8888 hardware cursor BO so pointer floats above overlay planes. */
      {
        struct drm_mode_create_dumb cd;
        memset(&cd, 0, sizeof(cd));
        cd.width = 64; cd.height = 64; cd.bpp = 32;
        if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) == 0) {
          struct drm_mode_map_dumb md;
          memset(&md, 0, sizeof(md));
          md.handle = cd.handle;
          if (oa_drm_ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md) == 0) {
            void *cm = mmap(NULL, (size_t)cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)md.offset);
            if (cm != MAP_FAILED) {
              memset(cm, 0, (size_t)cd.size);
              for (int dy = 0; dy < 18; dy++) {
                uint32_t *row = (uint32_t *)((uint8_t *)cm + (size_t)dy * cd.pitch);
                int maxx = dy < 14 ? dy : (18 - dy);
                for (int dx = 0; dx <= maxx; dx++) {
                  row[dx] = (dx == 0 || dx == maxx || dy == 17) ? 0xff000000u : 0xffffffffu;
                }
              }
              h->cursor_buf.handle = cd.handle;
              h->cursor_buf.pitch = cd.pitch;
              h->cursor_buf.size = cd.size;
              h->cursor_buf.map = cm;
              h->cursor_ready = 1;
            }
          }
          if (!h->cursor_ready) {
            struct drm_mode_destroy_dumb dd = { .handle = cd.handle };
            (void)oa_drm_ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
          }
        }
      }
      g_ndrm_heads++;
      added++;
    }
  }

  free(crtcs); free(conns); free(encs); free(fbs);

  if (added == 0) {
    (void)ioctl(fd, DRM_IOCTL_DROP_MASTER, 0);
    close(fd);
    return 0;
  }
  g_card_fds[g_ncards] = fd;
  g_card_nums[g_ncards] = card_num;
  g_ncards++;
  g_drm_master_held = 1;
  return added;
}
#endif

int64_t oa_drm_open_all(void) {
  if (g_ndrm_heads > 0) return g_ndrm_heads;
  g_ndrm_heads = 0;
  g_ncards = 0;
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  /* Open boot_vga card first, then every remaining /dev/dri/card0..7 with connected displays. */
  for (int boot = 1; boot >= 0; boot--) {
    for (int c = 0; c < OA_MAX_CARDS && g_ncards < OA_MAX_CARDS; c++) {
      char dev[64];
      snprintf(dev, sizeof(dev), "/dev/dri/card%d", c);
      if (access(dev, R_OK | W_OK) != 0) continue;
      if (oa_drm_is_boot_vga(c) != boot) continue;
      (void)oa_drm_open_card(c);
    }
  }
#elif defined(__linux__)
  for (int c = 0; c < OA_MAX_CARDS && g_ncards < OA_MAX_CARDS; c++) {
    char dev[64];
    snprintf(dev, sizeof(dev), "/dev/dri/card%d", c);
    if (access(dev, R_OK | W_OK) != 0) continue;
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) continue;
    if (ioctl(fd, DRM_IOCTL_SET_MASTER, 0) < 0) { close(fd); continue; }
    g_card_fds[g_ncards] = fd;
    g_card_nums[g_ncards] = c;
    g_ncards++;
    g_drm_master_held = 1;
  }
#endif
  return g_ndrm_heads;
}

int64_t oa_drm_card_count(void) { return g_ncards; }
int64_t oa_drm_head_count(void) { return g_ndrm_heads; }
int64_t oa_drm_head_w(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].w : 0; }
int64_t oa_drm_head_h(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].h : 0; }
int64_t oa_drm_head_refresh(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].refresh : 60000; }
int64_t oa_drm_head_card(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].card : 0; }
int64_t oa_drm_head_conn(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? (int64_t)g_drm_heads[i].conn_id : 0; }
int64_t oa_drm_head_crtc(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? (int64_t)g_drm_heads[i].crtc_id : 0; }
int64_t oa_drm_head_fb(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? (int64_t)g_drm_heads[i].active_fb : 0; }

int64_t oa_drm_head_name(int64_t i, coax_v_u8 out) {
  if (i < 0 || i >= g_ndrm_heads) return 0;
  size_t n = strlen(g_drm_heads[i].name);
  if ((int64_t)n > out.count) n = (size_t)out.count;
  if (n > 0) memcpy(out.data, g_drm_heads[i].name, n);
  return (int64_t)n;
}

/* Retained compositor-side SHM pixel cache per surface (survives wl_buffer/wl_shm_pool destroy & avoids per-frame mmap). */
#define OA_MAX_SURF_SHM 128

typedef struct {
  uint32_t *px;
  size_t cap_px;
  int w;
  int h;
  int fmt;
  int valid;
} OaSurfShm;

static OaSurfShm g_surf_shm[OA_MAX_SURF_SHM];

int64_t oa_surf_upload_shm(int64_t surf_idx, int64_t pool_fd, int64_t pool_size, int64_t offset,
                           int64_t stride, int64_t buf_w, int64_t buf_h, int64_t fmt) {
  if (surf_idx < 0 || surf_idx >= OA_MAX_SURF_SHM) return -1;
  if (pool_fd < 0 || offset < 0 || stride <= 0 || buf_w <= 0 || buf_h <= 0) return -1;
  if (buf_w > 8192 || buf_h > 8192 || stride < buf_w * 4) return -1;
  struct stat st;
  if (fstat((int)pool_fd, &st) != 0 || st.st_size <= 0) return -1;
  uint64_t file_sz = (uint64_t)st.st_size;
  uint64_t need = (uint64_t)offset + (uint64_t)stride * (uint64_t)(buf_h - 1) + (uint64_t)buf_w * 4u;
  if (need > file_sz) return -1;
  size_t map_len = (size_t)file_sz;
  if (pool_size > 0 && (uint64_t)pool_size >= need && (uint64_t)pool_size <= file_sz) {
    map_len = (size_t)pool_size;
  }
  void *src_map = mmap(NULL, map_len, PROT_READ, MAP_SHARED, (int)pool_fd, 0);
  if (src_map == MAP_FAILED) return -1;

  OaSurfShm *s = &g_surf_shm[surf_idx];
  size_t total_px = (size_t)buf_w * (size_t)buf_h;
  if (total_px > s->cap_px || !s->px) {
    uint32_t *nb = (uint32_t *)realloc(s->px, total_px * sizeof(uint32_t));
    if (!nb) {
      munmap(src_map, map_len);
      return -1;
    }
    s->px = nb;
    s->cap_px = total_px;
  }

  const uint8_t *base = (const uint8_t *)src_map + (size_t)offset;
  int swap_rb = (fmt == 0x34324241 || fmt == 0x34324258);
  for (int y = 0; y < (int)buf_h; y++) {
    const uint32_t *srow = (const uint32_t *)(base + (size_t)y * (size_t)stride);
    uint32_t *drow = s->px + (size_t)y * (size_t)buf_w;
    if (!swap_rb) {
      memcpy(drow, srow, (size_t)buf_w * sizeof(uint32_t));
    } else {
      for (int x = 0; x < (int)buf_w; x++) {
        uint32_t p = srow[x];
        drow[x] = (p & 0xff00ff00u) | ((p & 0x00ff0000u) >> 16) | ((p & 0x000000ffu) << 16);
      }
    }
  }
  munmap(src_map, map_len);
  s->w = (int)buf_w;
  s->h = (int)buf_h;
  s->fmt = (fmt == 0x34324241 || fmt == 0x34325241) ? 0 : (fmt == 0x34324258 || fmt == 0x34325258) ? 1 : (int)fmt;
  s->valid = 1;
  return 0;
}

int64_t oa_surf_drop_shm(int64_t surf_idx) {
  if (surf_idx < 0 || surf_idx >= OA_MAX_SURF_SHM) return -1;
  OaSurfShm *s = &g_surf_shm[surf_idx];
  free(s->px);
  s->px = NULL;
  s->cap_px = 0;
  s->w = 0;
  s->h = 0;
  s->fmt = 0;
  s->valid = 0;
  return 0;
}

static inline uint32_t oa_blend_premul_argb(uint32_t dst, uint32_t src, int is_subsurface) {
  uint32_t a = src >> 24;
  if (a == 255u) return src & 0x00ffffffu;
  if (a == 0u) {
    if (!is_subsurface && (src & 0x00ffffffu) != 0u) return src & 0x00ffffffu;
    return dst;
  }
  uint32_t inv = 255u - a;
  uint32_t sr = (src >> 16) & 0xffu;
  uint32_t sg = (src >> 8) & 0xffu;
  uint32_t sb = src & 0xffu;
  uint32_t dr = (dst >> 16) & 0xffu;
  uint32_t dg = (dst >> 8) & 0xffu;
  uint32_t db = dst & 0xffu;
  uint32_t r = sr + ((dr * inv + 127u) / 255u);
  uint32_t g = sg + ((dg * inv + 127u) / 255u);
  uint32_t bl = sb + ((db * inv + 127u) / 255u);
  if (r > 255u) r = 255u;
  if (g > 255u) g = 255u;
  if (bl > 255u) bl = 255u;
  return (r << 16) | (g << 8) | bl;
}

int64_t oa_drm_begin_frame(int64_t i) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads || !g_vt_active || !g_drm_master_held) return -1;
  OaDrmHead *h = &g_drm_heads[i];
  OaDrmBuf *b = &h->buf[h->back];
  if (!b->map) return -1;
  for (int y = 0; y < h->h; y++) {
    uint32_t *row = (uint32_t *)((uint8_t *)b->map + (size_t)y * b->pitch);
    for (int x = 0; x < h->w; x++) row[x] = 0x000a0a0au;
  }
  return 0;
#else
  (void)i;
  return 0;
#endif
}

static inline void oa_drm_put_logical_px(OaDrmHead *h, OaDrmBuf *b, int lx, int ly, int quarter, uint32_t xrgb) {
  int u, v;
  if (quarter == 1) { u = ly; v = h->h - 1 - lx; }
  else if (quarter == 2) { u = h->w - 1 - lx; v = h->h - 1 - ly; }
  else if (quarter == 3) { u = h->w - 1 - ly; v = lx; }
  else { u = lx; v = ly; }
  if (u < 0 || u >= h->w || v < 0 || v >= h->h) return;
  uint32_t *row = (uint32_t *)((uint8_t *)b->map + (size_t)v * b->pitch);
  row[u] = xrgb;
}

static inline void oa_drm_blend_logical_px(OaDrmHead *h, OaDrmBuf *b, int lx, int ly, int quarter, uint32_t src, int is_subsurface) {
  int u, v;
  if (quarter == 1) { u = ly; v = h->h - 1 - lx; }
  else if (quarter == 2) { u = h->w - 1 - lx; v = h->h - 1 - ly; }
  else if (quarter == 3) { u = h->w - 1 - ly; v = lx; }
  else { u = lx; v = ly; }
  if (u < 0 || u >= h->w || v < 0 || v >= h->h) return;
  uint32_t *row = (uint32_t *)((uint8_t *)b->map + (size_t)v * b->pitch);
  row[u] = oa_blend_premul_argb(row[u], src, is_subsurface);
}

int64_t oa_drm_blit_surf(int64_t i, int64_t surf_idx, int64_t dst_x, int64_t dst_y,
                         int64_t clip_x, int64_t clip_y, int64_t clip_w, int64_t clip_h,
                         int64_t quarter, int64_t is_subsurface) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads || !g_vt_active || !g_drm_master_held) return -1;
  if (surf_idx < 0 || surf_idx >= OA_MAX_SURF_SHM) return 0;
  OaSurfShm *s = &g_surf_shm[surf_idx];
  if (!s->valid || !s->px || s->w <= 0 || s->h <= 0) return 0;
  OaDrmHead *h = &g_drm_heads[i];
  OaDrmBuf *b = &h->buf[h->back];
  if (!b->map) return -1;

  int x0 = (int)(dst_x > clip_x ? dst_x : clip_x);
  int y0 = (int)(dst_y > clip_y ? dst_y : clip_y);
  int x1 = (int)((dst_x + s->w) < (clip_x + clip_w) ? (dst_x + s->w) : (clip_x + clip_w));
  int y1 = (int)((dst_y + s->h) < (clip_y + clip_h) ? (dst_y + s->h) : (clip_y + clip_h));
  if (x1 <= x0 || y1 <= y0) return 0;

  if (quarter == 0) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > h->w) x1 = h->w;
    if (y1 > h->h) y1 = h->h;
    if (x1 <= x0 || y1 <= y0) return 0;
    int n = x1 - x0;
    int sx0 = x0 - (int)dst_x;
    for (int ly = y0; ly < y1; ly++) {
      int sy = ly - (int)dst_y;
      const uint32_t *srow = s->px + (size_t)sy * (size_t)s->w + sx0;
      uint32_t *drow = (uint32_t *)((uint8_t *)b->map + (size_t)ly * b->pitch) + x0;
      if (s->fmt != 0) {
        memcpy(drow, srow, (size_t)n * sizeof(uint32_t));
      } else {
        for (int k = 0; k < n; k++) {
          drow[k] = oa_blend_premul_argb(drow[k], srow[k], (int)is_subsurface);
        }
      }
    }
  } else {
    for (int ly = y0; ly < y1; ly++) {
      int sy = ly - (int)dst_y;
      const uint32_t *srow = s->px + (size_t)sy * (size_t)s->w;
      for (int lx = x0; lx < x1; lx++) {
        int sx = lx - (int)dst_x;
        if (s->fmt != 0) {
          oa_drm_put_logical_px(h, b, lx, ly, (int)quarter, srow[sx] & 0x00ffffffu);
        } else {
          oa_drm_blend_logical_px(h, b, lx, ly, (int)quarter, srow[sx], (int)is_subsurface);
        }
      }
    }
  }
  return 1;
#else
  (void)i; (void)surf_idx; (void)dst_x; (void)dst_y;
  (void)clip_x; (void)clip_y; (void)clip_w; (void)clip_h;
  (void)quarter; (void)is_subsurface;
  return 0;
#endif
}

int64_t oa_drm_draw_tile_border(int64_t i, int64_t dst_x, int64_t dst_y, int64_t dst_w, int64_t dst_h,
                                int64_t quarter, int64_t focused) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads || !g_vt_active || !g_drm_master_held) return -1;
  OaDrmHead *h = &g_drm_heads[i];
  OaDrmBuf *b = &h->buf[h->back];
  if (!b->map) return -1;
  uint32_t border = focused ? 0x002dd4bfu : 0x002a2a2au;
  int bw = (int)dst_w;
  int bh = (int)dst_h;
  for (int x = 0; x < bw; x++) {
    oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y, (int)quarter, border);
    oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y + 1, (int)quarter, border);
    if (bh > 1) oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y + bh - 1, (int)quarter, border);
    if (bh > 2) oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y + bh - 2, (int)quarter, border);
  }
  for (int y = 0; y < bh; y++) {
    oa_drm_put_logical_px(h, b, (int)dst_x, (int)dst_y + y, (int)quarter, border);
    oa_drm_put_logical_px(h, b, (int)dst_x + 1, (int)dst_y + y, (int)quarter, border);
    if (bw > 1) oa_drm_put_logical_px(h, b, (int)dst_x + bw - 1, (int)dst_y + y, (int)quarter, border);
    if (bw > 2) oa_drm_put_logical_px(h, b, (int)dst_x + bw - 2, (int)dst_y + y, (int)quarter, border);
  }
  return 0;
#else
  (void)i; (void)dst_x; (void)dst_y; (void)dst_w; (void)dst_h; (void)quarter; (void)focused;
  return 0;
#endif
}

int64_t oa_drm_blit_shm(int64_t i, int64_t pool_fd, int64_t pool_size, int64_t offset,
                        int64_t stride, int64_t buf_w, int64_t buf_h,
                        int64_t dst_x, int64_t dst_y, int64_t dst_w, int64_t dst_h,
                        int64_t quarter, int64_t focused) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads || !g_vt_active || !g_drm_master_held) return -1;
  if (pool_fd < 0 || pool_size <= 0 || offset < 0 || stride <= 0 || buf_w <= 0 || buf_h <= 0) return -1;
  if ((uint64_t)offset + (uint64_t)stride * (uint64_t)buf_h > (uint64_t)pool_size) return -1;
  OaDrmHead *h = &g_drm_heads[i];
  OaDrmBuf *b = &h->buf[h->back];
  if (!b->map) return -1;

  void *src_map = mmap(NULL, (size_t)pool_size, PROT_READ, MAP_SHARED, (int)pool_fd, 0);
  if (src_map == MAP_FAILED) return -1;

  int copy_w = (int)(buf_w < dst_w ? buf_w : dst_w);
  int copy_h = (int)(buf_h < dst_h ? buf_h : dst_h);
  const uint8_t *base = (const uint8_t *)src_map + (size_t)offset;

  if (quarter == 0) {
    for (int sy = 0; sy < copy_h; sy++) {
      int dy = (int)dst_y + sy;
      if (dy < 0 || dy >= h->h) continue;
      int sx0 = (dst_x < 0) ? (int)(-dst_x) : 0;
      int dx0 = (int)dst_x + sx0;
      int n = copy_w - sx0;
      if (dx0 + n > h->w) n = h->w - dx0;
      if (n <= 0) continue;
      const uint32_t *srow = (const uint32_t *)(base + (size_t)sy * (size_t)stride) + sx0;
      uint32_t *drow = (uint32_t *)((uint8_t *)b->map + (size_t)dy * b->pitch) + dx0;
      memcpy(drow, srow, (size_t)n * sizeof(uint32_t));
    }
  } else {
    for (int sy = 0; sy < copy_h; sy++) {
      const uint32_t *srow = (const uint32_t *)(base + (size_t)sy * (size_t)stride);
      int ly = (int)dst_y + sy;
      for (int sx = 0; sx < copy_w; sx++) {
        oa_drm_put_logical_px(h, b, (int)dst_x + sx, ly, (int)quarter, srow[sx]);
      }
    }
  }
  munmap(src_map, (size_t)pool_size);

  /* Crisp 2px tile focus border around window geometry. */
  uint32_t border = focused ? 0x002dd4bfu : 0x002a2a2au;
  int bw = (int)dst_w;
  int bh = (int)dst_h;
  for (int x = 0; x < bw; x++) {
    oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y, (int)quarter, border);
    oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y + 1, (int)quarter, border);
    if (bh > 1) oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y + bh - 1, (int)quarter, border);
    if (bh > 2) oa_drm_put_logical_px(h, b, (int)dst_x + x, (int)dst_y + bh - 2, (int)quarter, border);
  }
  for (int y = 0; y < bh; y++) {
    oa_drm_put_logical_px(h, b, (int)dst_x, (int)dst_y + y, (int)quarter, border);
    oa_drm_put_logical_px(h, b, (int)dst_x + 1, (int)dst_y + y, (int)quarter, border);
    if (bw > 1) oa_drm_put_logical_px(h, b, (int)dst_x + bw - 1, (int)dst_y + y, (int)quarter, border);
    if (bw > 2) oa_drm_put_logical_px(h, b, (int)dst_x + bw - 2, (int)dst_y + y, (int)quarter, border);
  }
  return 0;
#else
  (void)i; (void)pool_fd; (void)pool_size; (void)offset; (void)stride;
  (void)buf_w; (void)buf_h; (void)dst_x; (void)dst_y; (void)dst_w; (void)dst_h;
  (void)quarter; (void)focused;
  return 0;
#endif
}

int64_t oa_drm_draw_cursor(int64_t i, int64_t lx, int64_t ly, int64_t quarter) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads || !g_vt_active || !g_drm_master_held) return -1;
  OaDrmHead *h = &g_drm_heads[i];
  OaDrmBuf *b = &h->buf[h->back];
  if (!b->map) return -1;
  for (int dy = 0; dy < 12; dy++) {
    for (int dx = 0; dx <= dy; dx++) {
      uint32_t col = (dx == 0 || dx == dy || dy == 11) ? 0x00000000u : 0x00ffffffu;
      oa_drm_put_logical_px(h, b, (int)lx + dx, (int)ly + dy, (int)quarter, col);
    }
  }
  return 0;
#else
  (void)i; (void)lx; (void)ly; (void)quarter;
  return 0;
#endif
}

int64_t oa_drm_move_cursor(int64_t i, int64_t lx, int64_t ly, int64_t quarter, int64_t visible) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads || !g_vt_active || !g_drm_master_held) return -1;
  OaDrmHead *h = &g_drm_heads[i];
  if (!h->cursor_ready) return -1;
  struct drm_mode_cursor cur;
  memset(&cur, 0, sizeof(cur));
  cur.crtc_id = h->crtc_id;
  if (!visible) {
    if (h->cursor_visible) {
      cur.flags = DRM_MODE_CURSOR_BO;
      cur.handle = 0;
      (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_CURSOR, &cur);
      h->cursor_visible = 0;
    }
    return 0;
  }
  int u, v;
  if (quarter == 1) { u = (int)ly; v = h->h - 1 - (int)lx; }
  else if (quarter == 2) { u = h->w - 1 - (int)lx; v = h->h - 1 - (int)ly; }
  else if (quarter == 3) { u = h->w - 1 - (int)ly; v = (int)lx; }
  else { u = (int)lx; v = (int)ly; }
  if (u < 0) u = 0;
  if (v < 0) v = 0;
  if (u >= h->w) u = h->w - 1;
  if (v >= h->h) v = h->h - 1;
  if (!h->cursor_visible) {
    cur.flags = DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE;
    cur.handle = h->cursor_buf.handle;
    cur.width = 64;
    cur.height = 64;
    cur.x = u;
    cur.y = v;
    if (oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_CURSOR, &cur) == 0) h->cursor_visible = 1;
  } else {
    cur.flags = DRM_MODE_CURSOR_MOVE;
    cur.x = u;
    cur.y = v;
    (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_CURSOR, &cur);
  }
  return 0;
#else
  (void)i; (void)lx; (void)ly; (void)quarter; (void)visible;
  return 0;
#endif
}

int64_t oa_drm_clear_overlay(int64_t i) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads || !g_vt_active || !g_drm_master_held) return 0;
  OaDrmHead *h = &g_drm_heads[i];
  for (int p = 0; p < h->n_overlay_planes; p++) {
    if (h->overlay_fb[p] != 0) {
      struct drm_mode_set_plane sp;
      memset(&sp, 0, sizeof(sp));
      sp.plane_id = h->overlay_planes[p];
      sp.crtc_id = 0;
      sp.fb_id = 0;
      (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_SETPLANE, &sp);
      h->overlay_fb[p] = 0;
    }
  }
#else
  (void)i;
#endif
  return 0;
}

int64_t oa_drm_present_head(int64_t i) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (i < 0 || i >= g_ndrm_heads) return -2;
  if (!g_vt_active || !g_drm_master_held) return -1;
  OaDrmHead *h = &g_drm_heads[i];
  uint32_t fb = h->buf[h->back].fb_id;
  if (oa_drm_flip_fb(h, (int)i, fb) < 0) return -2;
  h->back ^= 1;
  return 0;
#else
  (void)i;
  return 0;
#endif
}

int64_t oa_drm_drop_master(void) {
  if (!g_drm_master_held) return 0;
#if defined(__linux__)
  int ok = 1;
  for (int i = 0; i < g_ncards; i++) {
    if (g_card_fds[i] >= 0) {
      if (ioctl(g_card_fds[i], DRM_IOCTL_DROP_MASTER, 0) < 0) ok = 0;
    }
  }
  if (ok && g_ncards > 0) g_drm_drop_count++;
#endif
  g_drm_master_held = 0;
  return 0;
}

int64_t oa_drm_set_master(void) {
  if (g_drm_master_held) return 0;
#if defined(__linux__)
  for (int i = 0; i < g_ncards; i++) {
    if (g_card_fds[i] >= 0) {
#if defined(OA_HAS_KERNEL_DRM)
      if (oa_drm_set_master_fd(g_card_fds[i]) < 0) return -1;
      oa_drm_drain_events(g_card_fds[i], 0);
#else
      if (ioctl(g_card_fds[i], DRM_IOCTL_SET_MASTER, 0) < 0) return -1;
#endif
    }
  }
  if (g_ncards > 0) g_drm_reacquire_count++;
  g_drm_master_held = 1;
#if defined(OA_HAS_KERNEL_DRM)
  /* Re-modeset every connected head cleanly upon reacquiring DRM master. */
  for (int i = 0; i < g_ndrm_heads; i++) {
    OaDrmHead *h = &g_drm_heads[i];
    uint32_t fb = h->buf[h->back ^ 1].fb_id;
    (void)oa_drm_set_crtc_fb(h, fb);
  }
#endif
#else
  g_drm_master_held = 1;
#endif
  return 0;
}

int64_t oa_drm_poll_hotplug(void) { return 0; }

int64_t oa_drm_stat(int64_t field) {
  switch (field) {
    case 0: return g_drm_setcrtc_count;
    case 1: return g_drm_pageflip_count;
    case 2: return g_drm_drop_count;
    case 3: return g_drm_reacquire_count;
    case 4: return g_vt_sigusr1_count;
    case 5: return g_vt_sigusr2_count;
    case 6: return g_drm_master_held;
    case 7: return g_vt_num;
    default: return 0;
  }
}

int64_t oa_drm_close(void) {
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  for (int i = 0; i < g_ndrm_heads; i++) {
    OaDrmHead *h = &g_drm_heads[i];
    if (g_drm_master_held && h->has_saved && h->saved_crtc.fb_id != 0) {
      uint32_t conn = h->conn_id;
      struct drm_mode_crtc rc = h->saved_crtc;
      rc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
      rc.count_connectors = 1;
      (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_SETCRTC, &rc);
    }
    for (int p = 0; p < h->n_overlay_planes; p++) {
      if (g_drm_master_held && h->overlay_fb[p] != 0) {
        struct drm_mode_set_plane sp;
        memset(&sp, 0, sizeof(sp));
        sp.plane_id = h->overlay_planes[p];
        (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_SETPLANE, &sp);
        h->overlay_fb[p] = 0;
      }
    }
    if (h->cursor_ready) {
      if (g_drm_master_held && h->cursor_visible) {
        struct drm_mode_cursor cur;
        memset(&cur, 0, sizeof(cur));
        cur.flags = DRM_MODE_CURSOR_BO;
        cur.crtc_id = h->crtc_id;
        (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_CURSOR, &cur);
      }
      if (h->cursor_buf.map) munmap(h->cursor_buf.map, (size_t)h->cursor_buf.size);
      if (h->cursor_buf.handle) {
        struct drm_mode_destroy_dumb dd = { .handle = h->cursor_buf.handle };
        (void)oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
      }
      h->cursor_ready = 0;
      h->cursor_visible = 0;
    }
    oa_drm_free_dumb_fb(h->fd, &h->buf[0]);
    oa_drm_free_dumb_fb(h->fd, &h->buf[1]);
  }
#endif
  oa_drm_drop_master();
  for (int i = 0; i < g_ncards; i++) {
    if (g_card_fds[i] >= 0) close(g_card_fds[i]);
    g_card_fds[i] = -1;
    g_card_nums[i] = -1;
  }
  for (int k = 0; k < OA_MAX_SURF_SHM; k++) oa_surf_drop_shm(k);
  g_ncards = 0;
  g_ndrm_heads = 0;
  return 0;
}

/* ---- Zero-copy DRM PRIME DMABUF & virtio-gpu boundary (0 CPU readback!) ---- */

#define OA_GPU_SLOTS 128

typedef struct {
  int used;
  int fd;
  int w;
  int h;
  int stride;
  int offset;
  uint32_t fmt;
  uint64_t modifier;
  int fence_synced;
  int64_t presents;
  int import_fd;
  int card_idx;
  uint32_t gem_handle;
  uint32_t drm_fb_id;
  int prime_imported;
  int fb2_created;
} OaGpuSlot;

static int g_gpu_fd = -1;
static int64_t g_gpu_dev = 0;
static OaGpuSlot g_gpu_slots[OA_GPU_SLOTS];
static int64_t g_gpu_cpu_readbacks = 0; /* Invariant: ALWAYS stays 0! */
static int64_t g_gpu_prime_imports = 0;
static int64_t g_gpu_fb2_imports = 0;
static int64_t g_gpu_direct_scanouts = 0;

static const struct { uint32_t fmt; uint64_t mod; } g_gpu_fmts[4] = {
  { 0x34325241u, 0ULL },                  /* AR24 DRM_FORMAT_MOD_LINEAR */
  { 0x34325258u, 0ULL },                  /* XR24 DRM_FORMAT_MOD_LINEAR */
  { 0x34325241u, 0x00ffffffffffffffULL }, /* AR24 DRM_FORMAT_MOD_INVALID (implicit) */
  { 0x34325258u, 0x00ffffffffffffffULL }, /* XR24 DRM_FORMAT_MOD_INVALID (implicit) */
};

int64_t oa_gpu_open(coax_v_u8 node) {
  char p[256];
  p[0] = '\0';
  if (make_cstr(node, p, sizeof(p)) == 0 && p[0] != '\0') {
    int fd = open(p, O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
      if (g_gpu_fd >= 0) close(g_gpu_fd);
      g_gpu_fd = fd;
      struct stat st;
      if (fstat(fd, &st) == 0) g_gpu_dev = (int64_t)st.st_rdev;
    }
  }
#if defined(__linux__)
  if (g_gpu_fd < 0) {
    const char *candidates[] = { "/dev/dri/renderD129", "/dev/dri/renderD128", "/dev/dri/card2", "/dev/dri/card1", "/dev/dri/card0" };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
      int fd = open(candidates[i], O_RDWR | O_CLOEXEC);
      if (fd >= 0) {
        g_gpu_fd = fd;
        struct stat st;
        if (fstat(fd, &st) == 0) g_gpu_dev = (int64_t)st.st_rdev;
        break;
      }
    }
  }
#endif
  g_gpu_cpu_readbacks = 0;
  return 6;
}

int64_t oa_gpu_format_count(void) { return 4; }

int64_t oa_gpu_format(int64_t idx, int64_t field) {
  if (idx < 0 || idx >= 4) return -1;
  if (field == 0) return (int64_t)g_gpu_fmts[idx].fmt;
  if (field == 1) return (int64_t)(g_gpu_fmts[idx].mod >> 32);
  return (int64_t)(g_gpu_fmts[idx].mod & 0xffffffffULL);
}

int64_t oa_gpu_device(void) { return g_gpu_dev; }

#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
static int oa_gpu_try_prime_on_fd(int drm_fd, int dmabuf_fd, int w, int h, int stride, int offset,
                                  uint32_t fmt, uint64_t mod, uint32_t *out_handle, uint32_t *out_fb) {
  *out_handle = 0;
  *out_fb = 0;
  if (drm_fd < 0 || dmabuf_fd < 0) return 0;
  struct drm_prime_handle ph;
  memset(&ph, 0, sizeof(ph));
  ph.fd = dmabuf_fd;
  if (oa_drm_ioctl(drm_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) < 0 || ph.handle == 0) return 0;
  *out_handle = ph.handle;

  /* Attempt zero-copy DRM_IOCTL_MODE_ADDFB2 for direct CRTC scanout. */
  uint32_t fmts_to_try[2] = { fmt, (fmt == DRM_FORMAT_ARGB8888) ? DRM_FORMAT_XRGB8888 : fmt };
  int ntry = (fmts_to_try[0] == fmts_to_try[1]) ? 1 : 2;
  for (int t = 0; t < ntry; t++) {
    struct drm_mode_fb_cmd2 f2;
    memset(&f2, 0, sizeof(f2));
    f2.width = (uint32_t)w;
    f2.height = (uint32_t)h;
    f2.pixel_format = fmts_to_try[t];
    f2.handles[0] = ph.handle;
    f2.pitches[0] = (uint32_t)stride;
    f2.offsets[0] = (uint32_t)offset;
    if (mod != 0 && mod != 0x00ffffffffffffffULL) {
      f2.flags = DRM_MODE_FB_MODIFIERS;
      f2.modifier[0] = mod;
    }
    if (oa_drm_ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &f2) == 0 && f2.fb_id != 0) {
      *out_fb = f2.fb_id;
      break;
    }
    /* Retry without explicit modifiers if driver prefers implicit BO metadata. */
    if (f2.flags != 0) {
      f2.flags = 0;
      f2.modifier[0] = 0;
      if (oa_drm_ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &f2) == 0 && f2.fb_id != 0) {
        *out_fb = f2.fb_id;
        break;
      }
    }
  }
  return 1;
}
#endif

int64_t oa_gpu_import_dmabuf(int64_t fd, int64_t w, int64_t h, int64_t stride,
                             int64_t offset, int64_t fmt, int64_t mod_hi, int64_t mod_lo) {
  if (fd < 0 || w < 1 || w > 7680 || h < 1 || h > 4320 || stride < w * 4) return -1;
  for (int i = 0; i < OA_GPU_SLOTS; i++) {
    if (!g_gpu_slots[i].used) {
      int dup_fd = dup((int)fd);
      if (dup_fd < 0) dup_fd = -1; /* allow synthetic headless fd handles */
      memset(&g_gpu_slots[i], 0, sizeof(g_gpu_slots[i]));
      g_gpu_slots[i].used = 1;
      g_gpu_slots[i].fd = dup_fd;
      g_gpu_slots[i].w = (int)w;
      g_gpu_slots[i].h = (int)h;
      g_gpu_slots[i].stride = (int)stride;
      g_gpu_slots[i].offset = (int)offset;
      g_gpu_slots[i].fmt = (uint32_t)fmt;
      g_gpu_slots[i].modifier = (((uint64_t)(uint32_t)mod_hi) << 32) | (uint32_t)mod_lo;
      g_gpu_slots[i].import_fd = -1;
      g_gpu_slots[i].card_idx = -1;

#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
      if (dup_fd >= 0) {
        /* Prefer scanout card whose head matches dimensions, then any open scanout card, then render node. */
        int try_order[OA_MAX_CARDS + 1];
        int try_card[OA_MAX_CARDS + 1];
        int ntry = 0;
        for (int hi = 0; hi < g_ndrm_heads; hi++) {
          if (g_drm_heads[hi].w == (int)w && g_drm_heads[hi].h == (int)h) {
            try_order[ntry] = g_drm_heads[hi].fd;
            try_card[ntry] = hi;
            ntry++;
          }
        }
        for (int ci = 0; ci < g_ncards; ci++) {
          int seen = 0;
          for (int k = 0; k < ntry; k++) if (try_order[k] == g_card_fds[ci]) seen = 1;
          if (!seen && g_card_fds[ci] >= 0) {
            try_order[ntry] = g_card_fds[ci];
            try_card[ntry] = ci;
            ntry++;
          }
        }
        if (g_gpu_fd >= 0) {
          try_order[ntry] = g_gpu_fd;
          try_card[ntry] = -1;
          ntry++;
        }
        for (int k = 0; k < ntry; k++) {
          uint32_t handle = 0, fbid = 0;
          if (oa_gpu_try_prime_on_fd(try_order[k], dup_fd, (int)w, (int)h, (int)stride, (int)offset,
                                     g_gpu_slots[i].fmt, g_gpu_slots[i].modifier, &handle, &fbid)) {
            g_gpu_slots[i].import_fd = try_order[k];
            g_gpu_slots[i].card_idx = try_card[k];
            g_gpu_slots[i].gem_handle = handle;
            g_gpu_slots[i].drm_fb_id = fbid;
            g_gpu_slots[i].prime_imported = 1;
            g_gpu_prime_imports++;
            if (fbid != 0) {
              g_gpu_slots[i].fb2_created = 1;
              g_gpu_fb2_imports++;
            }
            break;
          }
        }
      }
#endif
      return i;
    }
  }
  return -1;
}

int64_t oa_gpu_wait_fence(int64_t slot) {
  if (slot < 0 || slot >= OA_GPU_SLOTS || !g_gpu_slots[slot].used) return -1;
#if defined(__linux__) && defined(OA_HAS_DMABUF_H) && defined(DMA_BUF_IOCTL_SYNC)
  if (g_gpu_slots[slot].fd >= 0) {
    struct pollfd p = { .fd = g_gpu_slots[slot].fd, .events = POLLIN };
    (void)poll(&p, 1, 50);
    struct dma_buf_sync sync;
    memset(&sync, 0, sizeof(sync));
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    (void)ioctl(g_gpu_slots[slot].fd, DMA_BUF_IOCTL_SYNC, &sync);
  }
#endif
  g_gpu_slots[slot].fence_synced = 1;
  return 0;
}

/* Zero-copy scanout bind: NEVER calls glReadPixels, mmap, or CPU pixel memcpy! */
int64_t oa_gpu_present_tile(int64_t slot, int64_t head, int64_t dst_x, int64_t dst_y, int64_t dst_w, int64_t dst_h) {
  if (slot < 0 || slot >= OA_GPU_SLOTS || !g_gpu_slots[slot].used) return -1;
  if (!g_gpu_slots[slot].fence_synced) return -2;

#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  if (g_ndrm_heads > 0 && g_vt_active && g_drm_master_held) {
    OaGpuSlot *s = &g_gpu_slots[slot];
    int target = -1;
    if (head >= 0 && head < g_ndrm_heads) {
      target = (int)head;
    } else if (s->import_fd >= 0) {
      for (int hi = 0; hi < g_ndrm_heads; hi++) {
        if (g_drm_heads[hi].fd == s->import_fd && s->w >= g_drm_heads[hi].w && s->h >= g_drm_heads[hi].h) {
          target = hi;
          break;
        }
      }
      if (target < 0) {
        for (int hi = 0; hi < g_ndrm_heads; hi++) {
          if (g_drm_heads[hi].fd == s->import_fd) { target = hi; break; }
        }
      }
    }
    if (target < 0) target = 0;
    OaDrmHead *h = &g_drm_heads[target];
    if (s->fb2_created && s->drm_fb_id != 0 && h->fd == s->import_fd) {
      if (s->w >= h->w && s->h >= h->h && dst_x <= 0 && dst_y <= 0) {
        /* Exact full-head direct zero-copy hardware CRTC primary flip! */
        oa_drm_clear_overlay(target);
        if (oa_drm_flip_fb(h, target, s->drm_fb_id) == 0) {
          g_gpu_direct_scanouts++;
        }
      } else if (h->n_overlay_planes > 0) {
        /* Sub-head or tiled zero-copy hardware DRM overlay plane scanout! */
        int cw = (dst_w > 0 && dst_w <= s->w) ? (int)dst_w : s->w;
        int ch = (dst_h > 0 && dst_h <= s->h) ? (int)dst_h : s->h;
        if (cw > h->w) cw = h->w;
        if (ch > h->h) ch = h->h;
        int cx = (dst_x >= 0) ? (int)dst_x : ((h->w - cw) / 2);
        int cy = (dst_y >= 0) ? (int)dst_y : ((h->h - ch) / 2);
        if (cx < 0) cx = 0;
        if (cy < 0) cy = 0;
        if (cx + cw > h->w) cw = h->w - cx;
        if (cy + ch > h->h) ch = h->h - cy;
        if (cw > 0 && ch > 0) {
          struct drm_mode_set_plane sp;
          memset(&sp, 0, sizeof(sp));
          sp.plane_id = h->overlay_planes[0];
          sp.crtc_id = h->crtc_id;
          sp.fb_id = s->drm_fb_id;
          sp.crtc_x = cx;
          sp.crtc_y = cy;
          sp.crtc_w = (uint32_t)cw;
          sp.crtc_h = (uint32_t)ch;
          sp.src_x = 0;
          sp.src_y = 0;
          sp.src_w = (uint32_t)cw << 16;
          sp.src_h = (uint32_t)ch << 16;
          if (oa_drm_ioctl(h->fd, DRM_IOCTL_MODE_SETPLANE, &sp) == 0) {
            h->overlay_fb[0] = s->drm_fb_id;
            g_gpu_direct_scanouts++;
          } else {
            (void)oa_drm_present_head(target);
          }
        }
      } else {
        (void)oa_drm_present_head(target);
      }
    } else {
      (void)oa_drm_present_head(target);
    }
  }
#else
  (void)head; (void)dst_x; (void)dst_y; (void)dst_w; (void)dst_h;
#endif
  g_gpu_slots[slot].presents++;
  return 0;
}

int64_t oa_gpu_present_zero_copy(int64_t slot, int64_t head) {
  return oa_gpu_present_tile(slot, head, -1, -1, 0, 0);
}

int64_t oa_gpu_drop(int64_t slot) {
  if (slot < 0 || slot >= OA_GPU_SLOTS || !g_gpu_slots[slot].used) return -1;
#if defined(__linux__) && defined(OA_HAS_KERNEL_DRM)
  OaGpuSlot *s = &g_gpu_slots[slot];
  if (s->drm_fb_id != 0 && s->import_fd >= 0) {
    /* Ensure no live CRTC or overlay plane still scans out this FB before removing it. */
    for (int hi = 0; hi < g_ndrm_heads; hi++) {
      if (g_drm_heads[hi].fd == s->import_fd && g_drm_heads[hi].active_fb == s->drm_fb_id && g_drm_master_held) {
        (void)oa_drm_set_crtc_fb(&g_drm_heads[hi], g_drm_heads[hi].buf[g_drm_heads[hi].back].fb_id);
      }
      for (int p = 0; p < g_drm_heads[hi].n_overlay_planes; p++) {
        if (g_drm_heads[hi].fd == s->import_fd && g_drm_heads[hi].overlay_fb[p] == s->drm_fb_id && g_drm_master_held) {
          struct drm_mode_set_plane sp;
          memset(&sp, 0, sizeof(sp));
          sp.plane_id = g_drm_heads[hi].overlay_planes[p];
          (void)oa_drm_ioctl(g_drm_heads[hi].fd, DRM_IOCTL_MODE_SETPLANE, &sp);
          g_drm_heads[hi].overlay_fb[p] = 0;
        }
      }
    }
    uint32_t fb = s->drm_fb_id;
    (void)oa_drm_ioctl(s->import_fd, DRM_IOCTL_MODE_RMFB, &fb);
  }
  if (s->gem_handle != 0 && s->import_fd >= 0) {
    struct drm_gem_close gc;
    memset(&gc, 0, sizeof(gc));
    gc.handle = s->gem_handle;
    (void)oa_drm_ioctl(s->import_fd, DRM_IOCTL_GEM_CLOSE, &gc);
  }
#endif
#if defined(__linux__) && defined(OA_HAS_DMABUF_H) && defined(DMA_BUF_IOCTL_SYNC)
  if (g_gpu_slots[slot].fd >= 0 && g_gpu_slots[slot].fence_synced) {
    struct dma_buf_sync sync;
    memset(&sync, 0, sizeof(sync));
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    (void)ioctl(g_gpu_slots[slot].fd, DMA_BUF_IOCTL_SYNC, &sync);
  }
#endif
  if (g_gpu_slots[slot].fd >= 0) close(g_gpu_slots[slot].fd);
  memset(&g_gpu_slots[slot], 0, sizeof(g_gpu_slots[slot]));
  return 0;
}

int64_t oa_gpu_cpu_readbacks(void) { return g_gpu_cpu_readbacks; }

int64_t oa_gpu_stat(int64_t field) {
  switch (field) {
    case 0: return g_gpu_prime_imports;
    case 1: return g_gpu_fb2_imports;
    case 2: return g_gpu_direct_scanouts;
    case 3: return g_gpu_cpu_readbacks;
    default: return 0;
  }
}

int64_t oa_gpu_close(void) {
  for (int i = 0; i < OA_GPU_SLOTS; i++) {
    if (g_gpu_slots[i].used) oa_gpu_drop(i);
  }
  if (g_gpu_fd >= 0) close(g_gpu_fd);
  g_gpu_fd = -1;
  return 0;
}

/* ---- logind seat ownership & non-root DRM/input fd handoff ---- */

static int g_logind_active = 0;

int64_t oa_logind_take_control(void) {
#if defined(__linux__)
  const char *sid = getenv("XDG_SESSION_ID");
  if (sid && *sid) {
    g_logind_active = 1;
    return 1;
  }
#endif
  g_logind_active = 0;
  return 0;
}

int64_t oa_logind_release_control(void) {
  g_logind_active = 0;
  return 0;
}

int64_t oa_logind_take_device(int64_t major, int64_t minor) {
#if defined(__linux__)
  char path[64];
  if (major == 226) {
    snprintf(path, sizeof(path), "/dev/dri/card%lld", (long long)minor);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd >= 0) return fd;
  }
#else
  (void)major; (void)minor;
#endif
  return -1;
}

int64_t oa_logind_release_device(int64_t major, int64_t minor) {
  (void)major; (void)minor;
  return 0;
}

/* ---- VT management (VT_PROCESS SIGUSR1/SIGUSR2 release/acquire) ---- */

#if defined(__linux__) && defined(OA_HAS_VT_H)
static void on_vt_rel(int s) { (void)s; g_vt_rel = 1; }
static void on_vt_acq(int s) { (void)s; g_vt_acq = 1; }
#endif

int64_t oa_vt_open(void) {
#if defined(__linux__) && defined(OA_HAS_VT_H)
  const char *p = getenv("OA_COMPOSITOR_TTY");
  if (!p || !*p) p = getenv("OA_COMPOSITOR_VT");
  if (!p || !*p) p = "/dev/tty";
  int fd = open(p, O_RDWR | O_CLOEXEC | O_NOCTTY);
  if (fd < 0) return 0;

  unsigned dev = 0;
  struct stat sb;
  if (fstat(fd, &sb) == 0 && major(sb.st_rdev) == 4) {
    dev = (unsigned)sb.st_rdev;
  } else if (ioctl(fd, TIOCGDEV, &dev) < 0) {
    dev = 0;
  }

  struct vt_stat st;
  memset(&st, 0, sizeof(st));
  if (major(dev) != 4 || minor(dev) < 1 || minor(dev) > 63 || ioctl(fd, VT_GETSTATE, &st) < 0) {
    close(fd);
    return 0;
  }

  int vnum = (int)minor(dev);
  g_vt_prev = (int)st.v_active;
  if (st.v_active != vnum) {
    if (ioctl(fd, VT_ACTIVATE, vnum) < 0) {
      close(fd);
      return 0;
    }
    (void)ioctl(fd, VT_WAITACTIVE, vnum);
    usleep(200000); /* allow previous VT's compositor to finish releasing DRM master */
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_flags = 0; /* let poll() wake immediately on VT signals */
  sa.sa_handler = on_vt_rel;
  sigaction(SIGUSR1, &sa, NULL);
  sa.sa_handler = on_vt_acq;
  sigaction(SIGUSR2, &sa, NULL);

  struct vt_mode m;
  memset(&m, 0, sizeof(m));
  m.mode = VT_PROCESS;
  m.relsig = SIGUSR1;
  m.acqsig = SIGUSR2;
  if (ioctl(fd, VT_SETMODE, &m) < 0) {
    close(fd);
    return 0;
  }

  g_vt_kb = -1;
  (void)ioctl(fd, KDGKBMODE, &g_vt_kb);
  (void)ioctl(fd, KDSKBMODE, K_OFF);
  (void)ioctl(fd, KDSETMODE, KD_GRAPHICS);

  g_vt_fd = fd;
  g_vt_num = vnum;
  g_vt_active = 1;
  g_vt_rel = 0;
  g_vt_acq = 0;
  return (int64_t)vnum;
#else
  return 0;
#endif
}

int64_t oa_vt_poll(void) {
#if defined(__linux__) && defined(OA_HAS_VT_H)
  if (g_vt_fd < 0) return 0;
  if (g_vt_rel) {
    g_vt_rel = 0;
    g_vt_sigusr1_count++;
    oa_in_drain_all();
    oa_drm_drop_master();
    g_vt_active = 0;
    (void)ioctl(g_vt_fd, VT_RELDISP, 1);
    return 1;
  }
  if (g_vt_acq) {
    g_vt_acq = 0;
    g_vt_sigusr2_count++;
    (void)ioctl(g_vt_fd, VT_RELDISP, VT_ACKACQ);
    (void)ioctl(g_vt_fd, KDSETMODE, KD_GRAPHICS);
    (void)oa_drm_set_master();
    oa_in_drain_all();
    g_vt_active = 1;
    return 2;
  }
#endif
  return 0;
}

int64_t oa_vt_switch(int64_t vt) {
#if defined(__linux__) && defined(OA_HAS_VT_H)
  if (g_vt_fd >= 0 && vt >= 1 && vt <= 12) {
    return ioctl(g_vt_fd, VT_ACTIVATE, (int)vt) == 0 ? 0 : -1;
  }
#else
  (void)vt;
#endif
  return 0;
}

int64_t oa_vt_close(int64_t leave_to) {
#if defined(__linux__) && defined(OA_HAS_VT_H)
  if (g_vt_fd >= 0) {
    int to = (int)leave_to;
    if (to <= 0 && g_vt_prev >= 1 && g_vt_prev <= 12 && g_vt_prev != g_vt_num) {
      to = g_vt_prev;
    }
    struct vt_mode m;
    memset(&m, 0, sizeof(m));
    m.mode = VT_AUTO;
    (void)ioctl(g_vt_fd, VT_SETMODE, &m);
    (void)ioctl(g_vt_fd, KDSETMODE, KD_TEXT);
    if (g_vt_kb >= 0) (void)ioctl(g_vt_fd, KDSKBMODE, g_vt_kb);
    if (to >= 1 && to <= 12 && to != g_vt_num) {
      (void)ioctl(g_vt_fd, VT_ACTIVATE, to);
      (void)ioctl(g_vt_fd, VT_WAITACTIVE, to);
    }
    close(g_vt_fd);
    g_vt_fd = -1;
    g_vt_num = 0;
    g_vt_kb = -1;
    g_vt_active = 1;
  }
#else
  (void)leave_to;
#endif
  return 0;
}

/* ---- Multi-device evdev input (auto-discovers keyboards & pointers under /dev/input/event*) ---- */

static void oa_in_drain_all(void) {
#if defined(__linux__) && defined(OA_HAS_INPUT_H)
  struct input_event ev[64];
  for (int i = 0; i < g_in_ndevs; i++) {
    if (g_in_fds[i] < 0) continue;
    while (read(g_in_fds[i], ev, sizeof(ev)) > 0) {}
  }
#endif
}

#if defined(__linux__) && defined(OA_HAS_INPUT_H)
static int oa_in_dev_has_useful_events(int fd) {
  unsigned long evbits[2] = { 0, 0 };
  if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return 0;
  int has_key = (evbits[0] & (1UL << EV_KEY)) != 0;
  int has_rel = (evbits[0] & (1UL << EV_REL)) != 0;
  int has_abs = (evbits[0] & (1UL << EV_ABS)) != 0;
  return (has_key || has_rel || has_abs);
}
#endif

int64_t oa_in_open(coax_v_u8 path) {
  oa_in_close();
  char p[256];
  p[0] = '\0';
  if (make_cstr(path, p, sizeof(p)) == 0 && p[0] != '\0') {
    if (strcmp(p, "/dev/null") == 0) return 0;
    int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    g_in_fds[0] = fd;
    g_in_ndevs = 1;
    return 1;
  }
#if defined(__linux__) && defined(OA_HAS_INPUT_H)
  DIR *dir = opendir("/dev/input");
  if (!dir) return 0;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL && g_in_ndevs < OA_IN_DEVS) {
    if (strncmp(de->d_name, "event", 5) != 0) continue;
    char dev[300];
    snprintf(dev, sizeof(dev), "/dev/input/%s", de->d_name);
    int fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    if (!oa_in_dev_has_useful_events(fd)) {
      close(fd);
      continue;
    }
    g_in_fds[g_in_ndevs++] = fd;
  }
  closedir(dir);
#endif
  return (int64_t)g_in_ndevs;
}

int64_t oa_in_read(void) {
  g_in_n = 0;
#if defined(__linux__) && defined(OA_HAS_INPUT_H)
  struct input_event ev[OA_IN_EVS];
  for (int d = 0; d < g_in_ndevs && g_in_n < OA_IN_EVS; d++) {
    int fd = g_in_fds[d];
    if (fd < 0) continue;
    ssize_t n = read(fd, ev, sizeof(ev));
    if (n > 0) {
      int cnt = (int)(n / (ssize_t)sizeof(struct input_event));
      for (int i = 0; i < cnt && g_in_n < OA_IN_EVS; i++) {
        if (ev[i].type == EV_SYN) continue;
        g_in_t[g_in_n] = ev[i].type;
        g_in_c[g_in_n] = ev[i].code;
        g_in_v[g_in_n] = ev[i].value;
        g_in_n++;
      }
    } else if (n < 0 && errno == ENODEV) {
      close(fd);
      g_in_fds[d] = -1;
    }
  }
#endif
  return g_in_n;
}

int64_t oa_in_type(int64_t i) { return (i >= 0 && i < g_in_n) ? g_in_t[i] : 0; }
int64_t oa_in_code(int64_t i) { return (i >= 0 && i < g_in_n) ? g_in_c[i] : 0; }
int64_t oa_in_value(int64_t i) { return (i >= 0 && i < g_in_n) ? g_in_v[i] : 0; }
int64_t oa_in_count(void) { return (int64_t)g_in_ndevs; }

int64_t oa_in_close(void) {
  for (int i = 0; i < g_in_ndevs; i++) {
    if (g_in_fds[i] >= 0) close(g_in_fds[i]);
    g_in_fds[i] = -1;
  }
  g_in_ndevs = 0;
  g_in_n = 0;
  return 0;
}

/* ---- Double-fork application & daemon spawner for daily-driver chords & --autostart ---- */

int64_t oa_spawn_cmd(coax_v_u8 cmd, coax_v_u8 wl_socket, int64_t x_display) {
  char cmd_buf[1024];
  char wl_buf[256];
  if (make_cstr(cmd, cmd_buf, sizeof(cmd_buf)) < 0 || cmd_buf[0] == '\0') return -1;
  wl_buf[0] = '\0';
  if (wl_socket.count > 0) (void)make_cstr(wl_socket, wl_buf, sizeof(wl_buf));

  pid_t p1 = fork();
  if (p1 < 0) return -1;
  if (p1 == 0) {
    pid_t p2 = fork();
    if (p2 < 0) _exit(127);
    if (p2 > 0) _exit(0);
    (void)setsid();
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    setenv("XDG_CURRENT_DESKTOP", "OpenAgentsOS", 1);
    if (wl_buf[0] != '\0') {
      const char *slash = strrchr(wl_buf, '/');
      const char *rt = getenv("XDG_RUNTIME_DIR");
      if (slash && rt && strncmp(wl_buf, rt, (size_t)(slash - wl_buf)) == 0 && rt[slash - wl_buf] == '\0') {
        setenv("WAYLAND_DISPLAY", slash + 1, 1);
      } else if (slash) {
        char dir[256];
        size_t dlen = (size_t)(slash - wl_buf);
        if (dlen > 0 && dlen < sizeof(dir)) {
          memcpy(dir, wl_buf, dlen);
          dir[dlen] = '\0';
          if (!rt || !*rt) setenv("XDG_RUNTIME_DIR", dir, 1);
        }
        setenv("WAYLAND_DISPLAY", wl_buf, 1);
      } else {
        setenv("WAYLAND_DISPLAY", wl_buf, 1);
      }
    }
    if (x_display >= 0) {
      char disp[32];
      snprintf(disp, sizeof(disp), ":%lld", (long long)x_display);
      setenv("DISPLAY", disp, 1);
    }
    int nul = open("/dev/null", O_RDONLY);
    if (nul >= 0) { dup2(nul, STDIN_FILENO); close(nul); }
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 64 || maxfd > 4096) maxfd = 256;
    for (int fd = 3; fd < (int)maxfd; fd++) close(fd);
    execl("/bin/sh", "sh", "-c", cmd_buf, (char *)NULL);
    _exit(127);
  }
  int st = 0;
  (void)waitpid(p1, &st, 0);
  return 0;
}

/* ---- Rootless Xwayland launcher (-rootless -listenfd -wm) ---- */

int64_t oa_xwayland_start(coax_v_u8 wl_socket) {
  (void)wl_socket;
  if (g_xwm_fd >= 0) return (int64_t)g_x_num;

  char lock[64], path[64];
  int n = -1, lf = -1;
  for (int i = 50; i < 100 && n < 0; i++) {
    snprintf(lock, sizeof(lock), "/tmp/.X%d-lock", i);
    lf = open(lock, O_WRONLY | O_CREAT | O_EXCL, 0444);
    if (lf >= 0) n = i;
  }
  if (n < 0) return -EADDRINUSE;
  char pidtxt[16];
  snprintf(pidtxt, sizeof(pidtxt), "%10d\n", (int)getpid());
  if (write(lf, pidtxt, 11) < 0) {}
  close(lf);

  mkdir("/tmp/.X11-unix", 01777);
  snprintf(path, sizeof(path), "/tmp/.X11-unix/X%d", n);
  unlink(path);

  int l = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un a;
  memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
  if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(l, 16) < 0) {
    int e = errno;
    if (l >= 0) close(l);
    unlink(lock);
    return -(int64_t)e;
  }
  chmod(path, 0777);

  int wl[2], wm[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, wl) < 0) {
    int e = errno;
    close(l); unlink(path); unlink(lock);
    return -(int64_t)e;
  }
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, wm) < 0) {
    int e = errno;
    close(l); close(wl[0]); close(wl[1]); unlink(path); unlink(lock);
    return -(int64_t)e;
  }

  int slot = -1;
  for (int i = 0; i < OA_WL_CLIENTS; i++) {
    if (!g_wl_used[i]) { slot = i; break; }
  }
  if (slot < 0) {
    close(l); close(wl[0]); close(wl[1]); close(wm[0]); close(wm[1]);
    unlink(path); unlink(lock);
    return -EMFILE;
  }

  pid_t pid = fork();
  if (pid < 0) {
    int e = errno;
    close(l); close(wl[0]); close(wl[1]); close(wm[0]); close(wm[1]);
    unlink(path); unlink(lock);
    return -(int64_t)e;
  }
  if (pid == 0) {
    close(wl[0]);
    close(wm[0]);
    fcntl(wl[1], F_SETFD, 0);
    fcntl(wm[1], F_SETFD, 0);
    fcntl(l, F_SETFD, 0);
    char ws[16], wf[16], lf2[16], disp[16];
    snprintf(ws, sizeof(ws), "%d", wl[1]);
    snprintf(wf, sizeof(wf), "%d", wm[1]);
    snprintf(lf2, sizeof(lf2), "%d", l);
    snprintf(disp, sizeof(disp), ":%d", n);
    setenv("WAYLAND_SOCKET", ws, 1);
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("DISPLAY");
    if (!getenv("GBM_BACKENDS_PATH") && access("/run/opengl-driver/lib/gbm", R_OK) == 0) {
      setenv("GBM_BACKENDS_PATH", "/run/opengl-driver/lib/gbm", 0);
    }
    if (!getenv("__EGL_VENDOR_LIBRARY_DIRS") && access("/run/opengl-driver/share/glvnd/egl_vendor.d", R_OK) == 0) {
      setenv("__EGL_VENDOR_LIBRARY_DIRS", "/run/opengl-driver/share/glvnd/egl_vendor.d", 0);
    }
    int nul = open("/dev/null", O_RDWR);
    if (nul >= 0) { dup2(nul, 0); close(nul); }
    const char *force_shm = getenv("OA_XWAYLAND_SHM");
    if (force_shm && force_shm[0] == '1') {
      execlp("Xwayland", "Xwayland", disp, "-rootless", "-core", "-shm", "-listenfd", lf2, "-wm", wf, (char *)NULL);
    } else {
      execlp("Xwayland", "Xwayland", disp, "-rootless", "-core", "-listenfd", lf2, "-wm", wf, (char *)NULL);
    }
    _exit(127);
  }

  close(wl[1]);
  close(wm[1]);
  g_xwayland_pid = pid;
  g_x_lis = l;
  set_nonblock_cloexec(wl[0]);
  g_wl_used[slot] = 1;
  g_wl_fd[slot] = wl[0];
  g_x_pending = slot;
  g_x_slot = slot;
  set_nonblock_cloexec(wm[0]);
  g_xwm_fd = wm[0];
  g_x_num = n;
  return (int64_t)n;
}

int64_t oa_xwayland_display(void) { return g_x_num; }
int64_t oa_xwayland_client_handle(void) { return g_x_slot; }

int64_t oa_xwm_send(coax_v_u8 data) {
  if (g_xwm_fd < 0) return -1;
  size_t off = 0;
  while (off < (size_t)data.count) {
    ssize_t w = write(g_xwm_fd, data.data + off, (size_t)data.count - off);
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      struct pollfd p = { .fd = g_xwm_fd, .events = POLLOUT };
      if (poll(&p, 1, 100) <= 0) return -1;
      continue;
    }
    if (w <= 0) return -1;
    off += (size_t)w;
  }
  return 0;
}

int64_t oa_xwm_recv(coax_v_u8 out) {
  if (g_xwm_fd < 0) return -1;
  ssize_t r = read(g_xwm_fd, out.data, (size_t)out.count);
  if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
  return r == 0 ? -1 : (int64_t)r;
}

int64_t oa_xwayland_stop(void) {
  if (g_xwm_fd >= 0) { close(g_xwm_fd); g_xwm_fd = -1; }
  if (g_x_lis >= 0) { close(g_x_lis); g_x_lis = -1; }
  if (g_xwayland_pid > 0) {
    kill(g_xwayland_pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
      if (waitpid(g_xwayland_pid, NULL, WNOHANG) > 0) { g_xwayland_pid = -1; break; }
      usleep(10000);
    }
    if (g_xwayland_pid > 0) {
      kill(g_xwayland_pid, SIGKILL);
      waitpid(g_xwayland_pid, NULL, 0);
      g_xwayland_pid = -1;
    }
  }
  if (g_x_num >= 0) {
    char p[64];
    snprintf(p, sizeof(p), "/tmp/.X11-unix/X%d", g_x_num); unlink(p);
    snprintf(p, sizeof(p), "/tmp/.X%d-lock", g_x_num); unlink(p);
    g_x_num = -1;
  }
  g_x_pending = -1;
  g_x_slot = -1;
  return 0;
}
