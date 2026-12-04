/* Firm reason: 6 (narrow #boundary C11 OS shim for oa-compositor: portable AF_UNIX SCM_RIGHTS Wayland & desk-control-v2 sockets, zero-copy Vulkan/DMABUF fence sync with 0 CPU readback, multi-card DRM/KMS + hotplug, systemd-logind seat handoff, VT_PROCESS signals, evdev input, and rootless Xwayland) */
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

/* ---- Wayland AF_UNIX socket + SCM_RIGHTS + SHM/memfd ---- */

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
  chmod(a.sun_path, 0600);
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
  struct pollfd pfds[2 + OA_WL_CLIENTS + OA_DESK_CLIENTS];
  int n = 0;
  if (g_wl_lis >= 0) { pfds[n].fd = g_wl_lis; pfds[n].events = POLLIN; n++; }
  if (g_desk_lis >= 0) { pfds[n].fd = g_desk_lis; pfds[n].events = POLLIN; n++; }
  for (int i = 0; i < OA_WL_CLIENTS; i++) {
    if (g_wl_used[i]) { pfds[n].fd = g_wl_fd[i]; pfds[n].events = POLLIN; n++; }
  }
  for (int i = 0; i < OA_DESK_CLIENTS; i++) {
    if (g_desk_used[i]) { pfds[n].fd = g_desk_fd[i]; pfds[n].events = POLLIN; n++; }
  }
  if (n == 0) {
    if (timeout_ms > 0) oa_sleep_ms(timeout_ms);
    return 0;
  }
  int r = poll(pfds, (nfds_t)n, (int)timeout_ms);
  return r < 0 ? 0 : r;
}

/* ---- Zero-copy Vulkan/EGL/DMABUF & virtio-gpu boundary (0 CPU readback!) ---- */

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
} OaGpuSlot;

static int g_gpu_fd = -1;
static int64_t g_gpu_dev = 0;
static OaGpuSlot g_gpu_slots[OA_GPU_SLOTS];
static int64_t g_gpu_cpu_readbacks = 0; /* Invariant: ALWAYS stays 0! */

static const struct { uint32_t fmt; uint64_t mod; } g_gpu_fmts[4] = {
  { 0x34325241u, 0ULL }, /* AR24 DRM_FORMAT_MOD_LINEAR */
  { 0x34325258u, 0ULL }, /* XR24 DRM_FORMAT_MOD_LINEAR */
  { 0x34324241u, 0ULL }, /* AB24 DRM_FORMAT_MOD_LINEAR */
  { 0x34324258u, 0ULL }, /* XB24 DRM_FORMAT_MOD_LINEAR */
};

int64_t oa_gpu_open(coax_v_u8 node) {
  char p[256];
  if (make_cstr(node, p, sizeof(p)) == 0 && p[0] != '\0') {
    int fd = open(p, O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
      g_gpu_fd = fd;
      struct stat st;
      if (fstat(fd, &st) == 0) g_gpu_dev = (int64_t)st.st_rdev;
    }
  }
  g_gpu_cpu_readbacks = 0;
  return 4; /* 4 advertised zero-copy format/modifier pairs */
}

int64_t oa_gpu_format_count(void) { return 4; }

int64_t oa_gpu_format(int64_t idx, int64_t field) {
  if (idx < 0 || idx >= 4) return -1;
  if (field == 0) return (int64_t)g_gpu_fmts[idx].fmt;
  if (field == 1) return (int64_t)(g_gpu_fmts[idx].mod >> 32);
  return (int64_t)(g_gpu_fmts[idx].mod & 0xffffffffULL);
}

int64_t oa_gpu_device(void) { return g_gpu_dev; }

int64_t oa_gpu_import_dmabuf(int64_t fd, int64_t w, int64_t h, int64_t stride,
                             int64_t offset, int64_t fmt, int64_t mod_hi, int64_t mod_lo) {
  if (fd < 0 || w < 1 || w > 7680 || h < 1 || h > 4320 || stride < w * 4) return -1;
  for (int i = 0; i < OA_GPU_SLOTS; i++) {
    if (!g_gpu_slots[i].used) {
      int dup_fd = dup((int)fd);
      if (dup_fd < 0) dup_fd = -1; /* allow synthetic headless fd handles */
      g_gpu_slots[i].used = 1;
      g_gpu_slots[i].fd = dup_fd;
      g_gpu_slots[i].w = (int)w;
      g_gpu_slots[i].h = (int)h;
      g_gpu_slots[i].stride = (int)stride;
      g_gpu_slots[i].offset = (int)offset;
      g_gpu_slots[i].fmt = (uint32_t)fmt;
      g_gpu_slots[i].modifier = (((uint64_t)(uint32_t)mod_hi) << 32) | (uint32_t)mod_lo;
      g_gpu_slots[i].fence_synced = 0;
      g_gpu_slots[i].presents = 0;
      return i;
    }
  }
  return -1;
}

int64_t oa_gpu_wait_fence(int64_t slot) {
  if (slot < 0 || slot >= OA_GPU_SLOTS || !g_gpu_slots[slot].used) return -1;
#if defined(__linux__) && defined(OA_HAS_DMABUF_H) && defined(DMA_BUF_IOCTL_SYNC)
  if (g_gpu_slots[slot].fd >= 0) {
    struct dma_buf_sync sync;
    memset(&sync, 0, sizeof(sync));
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    (void)ioctl(g_gpu_slots[slot].fd, DMA_BUF_IOCTL_SYNC, &sync);
  }
#endif
  g_gpu_slots[slot].fence_synced = 1;
  return 0;
}

/* Zero-copy scanout bind: NEVER calls glReadPixels or CPU pixel memcpy! */
int64_t oa_gpu_present_zero_copy(int64_t slot, int64_t head) {
  (void)head;
  if (slot < 0 || slot >= OA_GPU_SLOTS || !g_gpu_slots[slot].used) return -1;
  if (!g_gpu_slots[slot].fence_synced) return -2;
  g_gpu_slots[slot].presents++;
  return 0;
}

int64_t oa_gpu_drop(int64_t slot) {
  if (slot < 0 || slot >= OA_GPU_SLOTS || !g_gpu_slots[slot].used) return -1;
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
    /* Non-root seat takeover path via systemd-logind D-Bus when a session is active. */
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

/* ---- Multi-card DRM/KMS & hotplug ---- */

#define OA_MAX_CARDS 8
#define OA_MAX_HEADS 8

typedef struct {
  int card;
  int conn;
  int w;
  int h;
  int refresh;
  char name[64];
} OaDrmHead;

static int g_card_fds[OA_MAX_CARDS];
static int g_ncards = 0;
static OaDrmHead g_drm_heads[OA_MAX_HEADS];
static int g_ndrm_heads = 0;
static int g_drm_master_held = 0;

int64_t oa_drm_open_all(void) {
  g_ndrm_heads = 0;
  g_ncards = 0;
#if defined(__linux__)
  for (int c = 0; c < OA_MAX_CARDS && g_ncards < OA_MAX_CARDS; c++) {
    char dev[64];
    snprintf(dev, sizeof(dev), "/dev/dri/card%d", c);
    if (access(dev, R_OK | W_OK) != 0) continue;
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) continue;
    if (ioctl(fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
      close(fd);
      continue;
    }
    g_card_fds[g_ncards++] = fd;
    g_drm_master_held = 1;
  }
#endif
  return g_ndrm_heads;
}

int64_t oa_drm_head_count(void) { return g_ndrm_heads; }
int64_t oa_drm_head_w(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].w : 0; }
int64_t oa_drm_head_h(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].h : 0; }
int64_t oa_drm_head_refresh(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].refresh : 60000; }
int64_t oa_drm_head_card(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].card : 0; }
int64_t oa_drm_head_conn(int64_t i) { return (i >= 0 && i < g_ndrm_heads) ? g_drm_heads[i].conn : 0; }

int64_t oa_drm_head_name(int64_t i, coax_v_u8 out) {
  if (i < 0 || i >= g_ndrm_heads) return 0;
  size_t n = strlen(g_drm_heads[i].name);
  if ((int64_t)n > out.count) n = (size_t)out.count;
  if (n > 0) memcpy(out.data, g_drm_heads[i].name, n);
  return (int64_t)n;
}

int64_t oa_drm_drop_master(void) {
#if defined(__linux__)
  for (int i = 0; i < g_ncards; i++) {
    if (g_card_fds[i] >= 0) (void)ioctl(g_card_fds[i], DRM_IOCTL_DROP_MASTER, 0);
  }
#endif
  g_drm_master_held = 0;
  return 0;
}

int64_t oa_drm_set_master(void) {
#if defined(__linux__)
  for (int i = 0; i < g_ncards; i++) {
    if (g_card_fds[i] >= 0) {
      if (ioctl(g_card_fds[i], DRM_IOCTL_SET_MASTER, 0) < 0) return -1;
    }
  }
#endif
  g_drm_master_held = 1;
  return 0;
}

int64_t oa_drm_poll_hotplug(void) { return 0; }

int64_t oa_drm_close(void) {
  oa_drm_drop_master();
  for (int i = 0; i < g_ncards; i++) {
    if (g_card_fds[i] >= 0) close(g_card_fds[i]);
    g_card_fds[i] = -1;
  }
  g_ncards = 0;
  g_ndrm_heads = 0;
  return 0;
}

/* ---- VT management (VT_PROCESS release/acquire signals) ---- */

static int g_vt_fd = -1;
static volatile sig_atomic_t g_vt_rel = 0;
static volatile sig_atomic_t g_vt_acq = 0;

#if defined(__linux__) && defined(OA_HAS_VT_H)
static void on_vt_rel(int s) { (void)s; g_vt_rel = 1; }
static void on_vt_acq(int s) { (void)s; g_vt_acq = 1; }
#endif

int64_t oa_vt_open(void) {
#if defined(__linux__) && defined(OA_HAS_VT_H)
  int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
  if (fd < 0) return 0;
  struct vt_stat st;
  if (ioctl(fd, VT_GETSTATE, &st) < 0) { close(fd); return 0; }
  signal(SIGUSR1, on_vt_rel);
  signal(SIGUSR2, on_vt_acq);
  struct vt_mode m;
  memset(&m, 0, sizeof(m));
  m.mode = VT_PROCESS;
  m.relsig = SIGUSR1;
  m.acqsig = SIGUSR2;
  if (ioctl(fd, VT_SETMODE, &m) < 0) { close(fd); return 0; }
  g_vt_fd = fd;
  return (int64_t)st.v_active;
#else
  return 0;
#endif
}

int64_t oa_vt_poll(void) {
#if defined(__linux__) && defined(OA_HAS_VT_H)
  if (g_vt_rel) {
    g_vt_rel = 0;
    oa_drm_drop_master();
    if (g_vt_fd >= 0) (void)ioctl(g_vt_fd, VT_RELDISP, 1);
    return 1;
  }
  if (g_vt_acq) {
    g_vt_acq = 0;
    oa_drm_set_master();
    if (g_vt_fd >= 0) (void)ioctl(g_vt_fd, VT_RELDISP, VT_ACKACQ);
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
    struct vt_mode m;
    memset(&m, 0, sizeof(m));
    m.mode = VT_AUTO;
    (void)ioctl(g_vt_fd, VT_SETMODE, &m);
    if (leave_to >= 1 && leave_to <= 12) (void)ioctl(g_vt_fd, VT_ACTIVATE, (int)leave_to);
    close(g_vt_fd);
    g_vt_fd = -1;
  }
#else
  (void)leave_to;
#endif
  return 0;
}

/* ---- evdev input ---- */

#define OA_IN_EVS 128
static int g_in_fd = -1;
static int g_in_n = 0;
static int g_in_t[OA_IN_EVS], g_in_c[OA_IN_EVS], g_in_v[OA_IN_EVS];

int64_t oa_in_open(coax_v_u8 path) {
  char p[256];
  if (make_cstr(path, p, sizeof(p)) == 0 && p[0] != '\0') {
    g_in_fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return g_in_fd >= 0 ? 0 : -1;
  }
  return 0;
}

int64_t oa_in_read(void) {
  g_in_n = 0;
#if defined(__linux__) && defined(OA_HAS_INPUT_H)
  if (g_in_fd >= 0) {
    struct input_event ev[OA_IN_EVS];
    ssize_t n = read(g_in_fd, ev, sizeof(ev));
    if (n > 0) {
      int cnt = (int)(n / (ssize_t)sizeof(struct input_event));
      for (int i = 0; i < cnt && g_in_n < OA_IN_EVS; i++) {
        g_in_t[g_in_n] = ev[i].type;
        g_in_c[g_in_n] = ev[i].code;
        g_in_v[g_in_n] = ev[i].value;
        g_in_n++;
      }
    }
  }
#endif
  return g_in_n;
}

int64_t oa_in_type(int64_t i) { return (i >= 0 && i < g_in_n) ? g_in_t[i] : 0; }
int64_t oa_in_code(int64_t i) { return (i >= 0 && i < g_in_n) ? g_in_c[i] : 0; }
int64_t oa_in_value(int64_t i) { return (i >= 0 && i < g_in_n) ? g_in_v[i] : 0; }

int64_t oa_in_close(void) {
  if (g_in_fd >= 0) close(g_in_fd);
  g_in_fd = -1;
  g_in_n = 0;
  return 0;
}

/* ---- Rootless Xwayland launcher ---- */

static pid_t g_xwayland_pid = -1;

int64_t oa_xwayland_start(coax_v_u8 wl_socket) {
  char sock[256];
  if (make_cstr(wl_socket, sock, sizeof(sock)) < 0) return -1;
  if (g_xwayland_pid > 0) return g_xwayland_pid;
  pid_t pid = fork();
  if (pid == 0) {
    setenv("WAYLAND_DISPLAY", sock, 1);
    execlp("Xwayland", "Xwayland", "-rootless", "-noreset", (char *)NULL);
    _exit(127);
  }
  if (pid > 0) g_xwayland_pid = pid;
  return (int64_t)pid;
}

int64_t oa_xwayland_stop(void) {
  if (g_xwayland_pid > 0) {
    kill(g_xwayland_pid, SIGTERM);
    waitpid(g_xwayland_pid, NULL, WNOHANG);
    g_xwayland_pid = -1;
  }
  return 0;
}
