/* Firm reason: 6 (narrow #boundary C shim for linux/vmm OS syscalls: AF_VSOCK/AF_UNIX/TCP sockets, post-DNS getaddrinfo & verified-IP connect, fork/exec/waitpid/kill, host resource stats, and durable file I/O) */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "vmm_boundary.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/vm_sockets.h>
#endif

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <mach/mach.h>
#endif

/* ---- Internal helpers ---- */

static int copy_cstr(coax_v_u8 s, char *dst, size_t cap) {
  if (!s.data || s.count <= 0 || (size_t)s.count >= cap) return -1;
  for (int64_t i = 0; i < s.count; i++) {
    if (s.data[i] == '\0') return -1;
  }
  memcpy(dst, s.data, (size_t)s.count);
  dst[s.count] = '\0';
  return 0;
}

static int set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl < 0) return -1;
  return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int set_block(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl < 0) return -1;
  return fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
}

static int64_t mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* ---- Clock, signal, process, env, stdio ---- */

static volatile sig_atomic_t g_vmm_stop = 0;

static void on_vmm_stop(int sig) {
  g_vmm_stop = sig;
}

int64_t vmm_now_ms(void) {
  return mono_ms();
}

int64_t vmm_now_sec(void) {
  return (int64_t)time(NULL);
}

int64_t vmm_sleep_ms(int64_t ms) {
  if (ms <= 0) return 0;
  struct timespec req;
  req.tv_sec = ms / 1000;
  req.tv_nsec = (ms % 1000) * 1000000L;
  while (nanosleep(&req, &req) != 0) {
    if (errno == EINTR) {
      if (g_vmm_stop) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

int64_t vmm_getpid(void) {
  return (int64_t)getpid();
}

int64_t vmm_signal_install(void) {
  g_vmm_stop = 0;
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sigemptyset(&sa.sa_mask);
  sa.sa_handler = on_vmm_stop;
  if (sigaction(SIGINT, &sa, NULL) != 0) return -1;
  if (sigaction(SIGTERM, &sa, NULL) != 0) return -1;
  return 0;
}

int64_t vmm_signal_stopped(void) {
  return (int64_t)g_vmm_stop;
}

int64_t vmm_getenv(coax_v_u8 name, coax_v_u8 out) {
  char key[256];
  if (copy_cstr(name, key, sizeof key) != 0) return -1;
  const char *v = getenv(key);
  if (!v) return -1;
  size_t n = strlen(v);
  if ((int64_t)n > out.count) return -1;
  if (n > 0 && out.data) memcpy(out.data, v, n);
  return (int64_t)n;
}

static int64_t write_fd_raw(int fd, coax_v_u8 s) {
  if (!s.data || s.count <= 0) return 0;
  size_t off = 0;
  while (off < (size_t)s.count) {
    ssize_t n = write(fd, s.data + off, (size_t)s.count - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    off += (size_t)n;
  }
  return (int64_t)off;
}

int64_t vmm_stdout_write(coax_v_u8 s) {
  return write_fd_raw(STDOUT_FILENO, s);
}

int64_t vmm_stderr_write(coax_v_u8 s) {
  return write_fd_raw(STDERR_FILENO, s);
}

/* ---- Host resource probes ---- */

int64_t vmm_host_free_ram_gb(void) {
#if defined(__linux__)
  FILE *f = fopen("/proc/meminfo", "r");
  if (!f) return 0;
  char line[256];
  int64_t avail_kb = 0;
  int64_t free_kb = 0;
  while (fgets(line, sizeof line, f)) {
    unsigned long long val = 0;
    if (sscanf(line, "MemAvailable: %llu kB", &val) == 1) {
      avail_kb = (int64_t)val;
      break;
    }
    if (sscanf(line, "MemFree: %llu kB", &val) == 1) {
      free_kb = (int64_t)val;
    }
  }
  fclose(f);
  int64_t kb = avail_kb > 0 ? avail_kb : free_kb;
  return kb / (1024LL * 1024LL);
#elif defined(__APPLE__)
  int64_t memsize = 0;
  size_t sz = sizeof memsize;
  if (sysctlbyname("hw.memsize", &memsize, &sz, NULL, 0) == 0 && memsize > 0) {
    vm_size_t page_size = 4096;
    host_page_size(mach_host_self(), &page_size);
    vm_statistics64_data_t vmstat;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vmstat, &count) == KERN_SUCCESS) {
      uint64_t avail = ((uint64_t)vmstat.free_count + (uint64_t)vmstat.inactive_count) * (uint64_t)page_size;
      return (int64_t)(avail / (1024ULL * 1024ULL * 1024ULL));
    }
    return memsize / (1024LL * 1024LL * 1024LL);
  }
  return 0;
#else
  return 0;
#endif
}

int64_t vmm_host_total_cores(void) {
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n > 0 ? (int64_t)n : 1;
}

int64_t vmm_host_free_disk_gb(coax_v_u8 path) {
  char p[1024];
  if (copy_cstr(path, p, sizeof p) != 0) {
    strcpy(p, "/");
  }
  struct statvfs st;
  if (statvfs(p, &st) != 0) {
    if (statvfs("/", &st) != 0) return 0;
  }
  unsigned long long bytes = (unsigned long long)st.f_bavail * (unsigned long long)st.f_frsize;
  return (int64_t)(bytes / (1024ULL * 1024ULL * 1024ULL));
}

/* ---- Durable file & workspace staging ---- */

static int mkdir_p_c(const char *path) {
  char tmp[1024];
  size_t len = strlen(path);
  if (len == 0 || len >= sizeof tmp) return -1;
  memcpy(tmp, path, len + 1);
  for (size_t i = 1; i < len; i++) {
    if (tmp[i] == '/') {
      tmp[i] = '\0';
      if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
      tmp[i] = '/';
    }
  }
  if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
  return 0;
}

int64_t vmm_mkdir_p(coax_v_u8 path) {
  char p[1024];
  if (copy_cstr(path, p, sizeof p) != 0) return -1;
  return mkdir_p_c(p) == 0 ? 0 : -1;
}

int64_t vmm_path_exists(coax_v_u8 path) {
  char p[1024];
  if (copy_cstr(path, p, sizeof p) != 0) return 0;
  struct stat st;
  return stat(p, &st) == 0 ? 1 : 0;
}

int64_t vmm_file_read(coax_v_u8 path, coax_v_u8 out) {
  char p[1024];
  if (copy_cstr(path, p, sizeof p) != 0) return -1;
  int fd = open(p, O_RDONLY);
  if (fd < 0) return -1;
  int64_t total = 0;
  while (total < out.count) {
    ssize_t n = read(fd, out.data + total, (size_t)(out.count - total));
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1;
    }
    if (n == 0) break;
    total += (int64_t)n;
  }
  close(fd);
  return total;
}

int64_t vmm_file_write(coax_v_u8 path, coax_v_u8 data) {
  char p[1024];
  char tmp[1088];
  if (copy_cstr(path, p, sizeof p) != 0) return -1;
  snprintf(tmp, sizeof tmp, "%s.tmp.%ld", p, (long)getpid());
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return -1;
  size_t off = 0;
  while (off < (size_t)data.count) {
    ssize_t n = write(fd, data.data + off, (size_t)data.count - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      unlink(tmp);
      return -1;
    }
    off += (size_t)n;
  }
  (void)fsync(fd);
  if (close(fd) != 0) {
    unlink(tmp);
    return -1;
  }
  if (rename(tmp, p) != 0) {
    unlink(tmp);
    return -1;
  }
  return (int64_t)off;
}

int64_t vmm_file_append_line(coax_v_u8 path, coax_v_u8 line) {
  char p[1024];
  if (copy_cstr(path, p, sizeof p) != 0) return -1;
  int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0600);
  if (fd < 0) return -1;
  size_t off = 0;
  while (off < (size_t)line.count) {
    ssize_t n = write(fd, line.data + off, (size_t)line.count - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1;
    }
    off += (size_t)n;
  }
  uint8_t nl = '\n';
  if (line.count == 0 || line.data[line.count - 1] != '\n') {
    while (write(fd, &nl, 1) < 0 && errno == EINTR) {}
  }
  (void)fsync(fd);
  close(fd);
  return 0;
}

int64_t vmm_remove_file(coax_v_u8 path) {
  char p[1024];
  if (copy_cstr(path, p, sizeof p) != 0) return -1;
  return (unlink(p) == 0 || errno == ENOENT) ? 0 : -1;
}

static int remove_tree_c(const char *path, int depth) {
  if (depth > 32) return -1;
  struct stat st;
  if (lstat(path, &st) != 0) return (errno == ENOENT) ? 0 : -1;
  if (!S_ISDIR(st.st_mode)) return unlink(path);
  DIR *d = opendir(path);
  if (!d) return -1;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    char child[1280];
    int n = snprintf(child, sizeof child, "%s/%s", path, ent->d_name);
    if (n < 0 || (size_t)n >= sizeof child) { closedir(d); return -1; }
    if (remove_tree_c(child, depth + 1) != 0) { closedir(d); return -1; }
  }
  closedir(d);
  return rmdir(path);
}

int64_t vmm_remove_tree(coax_v_u8 path) {
  char p[1024];
  if (copy_cstr(path, p, sizeof p) != 0) return -1;
  if (strcmp(p, "/") == 0 || strcmp(p, ".") == 0) return -1;
  return remove_tree_c(p, 0) == 0 ? 0 : -1;
}

int64_t vmm_dir_list_entries(coax_v_u8 dir_path, coax_v_u8 out) {
  char p[1024];
  if (copy_cstr(dir_path, p, sizeof p) != 0) return -1;
  DIR *d = opendir(p);
  if (!d) return -1;
  int64_t pos = 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    size_t n = strlen(ent->d_name);
    if (pos + (int64_t)n + 1 > out.count) break;
    memcpy(out.data + pos, ent->d_name, n);
    pos += (int64_t)n;
    out.data[pos++] = '\n';
  }
  closedir(d);
  return pos;
}

static int walk_rel_rec(const char *root, const char *rel, coax_v_u8 out, int64_t *pos, int depth) {
  if (depth > 24) return 0;
  char full[1280];
  if (rel[0] == '\0') {
    snprintf(full, sizeof full, "%s", root);
  } else {
    snprintf(full, sizeof full, "%s/%s", root, rel);
  }
  DIR *d = opendir(full);
  if (!d) return -1;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    char child_rel[1024];
    char child_full[1280];
    int rn = rel[0] == '\0'
      ? snprintf(child_rel, sizeof child_rel, "%s", ent->d_name)
      : snprintf(child_rel, sizeof child_rel, "%s/%s", rel, ent->d_name);
    if (rn < 0 || (size_t)rn >= sizeof child_rel) continue;
    int fn = snprintf(child_full, sizeof child_full, "%s/%s", root, child_rel);
    if (fn < 0 || (size_t)fn >= sizeof child_full) continue;
    struct stat st;
    if (lstat(child_full, &st) != 0) continue;
    /* Refuse symlinks inside workspace staging so symlink escapes never leak host files */
    if (S_ISLNK(st.st_mode)) continue;
    char kind = S_ISDIR(st.st_mode) ? 'D' : (S_ISREG(st.st_mode) ? 'F' : 0);
    if (!kind) continue;
    size_t rlen = strlen(child_rel);
    if (*pos + (int64_t)rlen + 3 > out.count) {
      closedir(d);
      return -2;
    }
    out.data[(*pos)++] = (uint8_t)kind;
    out.data[(*pos)++] = '\t';
    memcpy(out.data + *pos, child_rel, rlen);
    *pos += (int64_t)rlen;
    out.data[(*pos)++] = '\n';
    if (kind == 'D') {
      int rc = walk_rel_rec(root, child_rel, out, pos, depth + 1);
      if (rc != 0) { closedir(d); return rc; }
    }
  }
  closedir(d);
  return 0;
}

int64_t vmm_dir_walk_rel(coax_v_u8 root_dir, coax_v_u8 out) {
  char root[1024];
  if (copy_cstr(root_dir, root, sizeof root) != 0) return -1;
  int64_t pos = 0;
  int rc = walk_rel_rec(root, "", out, &pos, 0);
  if (rc < 0) return rc;
  return pos;
}

int64_t vmm_mkdir_rel(coax_v_u8 dst_root, coax_v_u8 rel_path) {
  char dst[1024], rel[1024], full[1280];
  if (copy_cstr(dst_root, dst, sizeof dst) != 0) return -1;
  if (copy_cstr(rel_path, rel, sizeof rel) != 0) return -1;
  int n = snprintf(full, sizeof full, "%s/%s", dst, rel);
  if (n < 0 || (size_t)n >= sizeof full) return -1;
  return mkdir_p_c(full) == 0 ? 0 : -1;
}

int64_t vmm_copy_file_rel(coax_v_u8 src_root, coax_v_u8 dst_root, coax_v_u8 rel_path) {
  char src[1024], dst[1024], rel[1024], sfull[1280], dfull[1280];
  if (copy_cstr(src_root, src, sizeof src) != 0) return -1;
  if (copy_cstr(dst_root, dst, sizeof dst) != 0) return -1;
  if (copy_cstr(rel_path, rel, sizeof rel) != 0) return -1;
  if (snprintf(sfull, sizeof sfull, "%s/%s", src, rel) >= (int)sizeof sfull) return -1;
  if (snprintf(dfull, sizeof dfull, "%s/%s", dst, rel) >= (int)sizeof dfull) return -1;

  char *slash = strrchr(dfull, '/');
  if (slash && slash != dfull) {
    *slash = '\0';
    (void)mkdir_p_c(dfull);
    *slash = '/';
  }

  struct stat st;
  if (lstat(sfull, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
  int in_fd = open(sfull, O_RDONLY);
  if (in_fd < 0) return -1;
  int out_fd = open(dfull, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
  if (out_fd < 0) { close(in_fd); return -1; }
  uint8_t buf[16384];
  int64_t copied = 0;
  for (;;) {
    ssize_t r = read(in_fd, buf, sizeof buf);
    if (r < 0) {
      if (errno == EINTR) continue;
      close(in_fd); close(out_fd); return -1;
    }
    if (r == 0) break;
    size_t off = 0;
    while (off < (size_t)r) {
      ssize_t w = write(out_fd, buf + off, (size_t)r - off);
      if (w < 0) {
        if (errno == EINTR) continue;
        close(in_fd); close(out_fd); return -1;
      }
      off += (size_t)w;
    }
    copied += (int64_t)r;
  }
  close(in_fd);
  close(out_fd);
  return copied;
}

/* ---- Sockets: AF_VSOCK, AF_UNIX, TCP loopback, post-DNS verified connect ---- */

int64_t vmm_listen_vsock(int64_t port) {
#if defined(__linux__)
  if (port < 1 || port > 65535) return -1;
  int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_vm addr;
  memset(&addr, 0, sizeof addr);
  addr.svm_family = AF_VSOCK;
  addr.svm_cid = VMADDR_CID_ANY;
  addr.svm_port = (unsigned int)port;
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
    close(fd);
    return -1;
  }
  if (listen(fd, 32) != 0) {
    close(fd);
    return -1;
  }
  return (int64_t)fd;
#else
  (void)port;
  return -1;
#endif
}

int64_t vmm_listen_unix(coax_v_u8 sock_path) {
  char p[256];
  if (copy_cstr(sock_path, p, sizeof p) != 0) return -1;
  struct sockaddr_un addr;
  if (strlen(p) >= sizeof addr.sun_path) return -1;
  unlink(p);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  memset(&addr, 0, sizeof addr);
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, p, sizeof addr.sun_path - 1);
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
    close(fd);
    return -1;
  }
  chmod(p, 0600);
  if (listen(fd, 32) != 0) {
    close(fd);
    unlink(p);
    return -1;
  }
  return (int64_t)fd;
}

int64_t vmm_listen_tcp_loopback(int64_t port) {
  if (port < 1 || port > 65535) return -1;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((uint16_t)port);
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
    close(fd);
    return -1;
  }
  if (listen(fd, 32) != 0) {
    close(fd);
    return -1;
  }
  return (int64_t)fd;
}

int64_t vmm_accept(int64_t listen_fd, int64_t timeout_ms) {
  if (listen_fd < 0) return -1;
  struct pollfd pfd;
  pfd.fd = (int)listen_fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  int rc = poll(&pfd, 1, (int)(timeout_ms < 0 ? 0 : timeout_ms));
  if (rc <= 0) return -1;
  int cfd = accept((int)listen_fd, NULL, NULL);
  return cfd >= 0 ? (int64_t)cfd : -1;
}

static int connect_with_timeout(int fd, const struct sockaddr *sa, socklen_t salen, int64_t timeout_ms) {
  if (set_nonblock(fd) != 0) return -1;
  int rc = connect(fd, sa, salen);
  if (rc == 0) {
    (void)set_block(fd);
    return 0;
  }
  if (errno != EINPROGRESS && errno != EAGAIN) {
    return -1;
  }
  struct pollfd pfd;
  pfd.fd = fd;
  pfd.events = POLLOUT;
  pfd.revents = 0;
  int pr = poll(&pfd, 1, (int)(timeout_ms > 0 ? timeout_ms : 1000));
  if (pr <= 0) return -1;
  int so_err = 0;
  socklen_t len = sizeof so_err;
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 || so_err != 0) {
    return -1;
  }
  (void)set_block(fd);
  return 0;
}

int64_t vmm_connect_vsock(int64_t cid, int64_t port, int64_t timeout_ms) {
#if defined(__linux__)
  if (cid < 2 || port < 1 || port > 65535) return -1;
  int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_vm addr;
  memset(&addr, 0, sizeof addr);
  addr.svm_family = AF_VSOCK;
  addr.svm_cid = (unsigned int)cid;
  addr.svm_port = (unsigned int)port;
  if (connect_with_timeout(fd, (struct sockaddr *)&addr, sizeof addr, timeout_ms) != 0) {
    close(fd);
    return -1;
  }
  return (int64_t)fd;
#else
  (void)cid; (void)port; (void)timeout_ms;
  return -1;
#endif
}

int64_t vmm_connect_unix(coax_v_u8 sock_path, int64_t timeout_ms) {
  char p[256];
  if (copy_cstr(sock_path, p, sizeof p) != 0) return -1;
  struct sockaddr_un addr;
  if (strlen(p) >= sizeof addr.sun_path) return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  memset(&addr, 0, sizeof addr);
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, p, sizeof addr.sun_path - 1);
  if (connect_with_timeout(fd, (struct sockaddr *)&addr, sizeof addr, timeout_ms) != 0) {
    close(fd);
    return -1;
  }
  return (int64_t)fd;
}

int64_t vmm_read_bytes(int64_t fd, coax_v_u8 out, int64_t timeout_ms) {
  if (fd < 0 || !out.data || out.count <= 0) return -1;
  struct pollfd pfd;
  pfd.fd = (int)fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  int pr = poll(&pfd, 1, (int)(timeout_ms > 0 ? timeout_ms : 1000));
  if (pr <= 0) return -1;
  ssize_t n = read((int)fd, out.data, (size_t)out.count);
  return n >= 0 ? (int64_t)n : -1;
}

int64_t vmm_read_line(int64_t fd, coax_v_u8 out, int64_t timeout_ms) {
  if (fd < 0 || !out.data || out.count <= 0) return -1;
  int64_t deadline = mono_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
  int64_t total = 0;
  while (total < out.count) {
    int64_t rem = deadline - mono_ms();
    if (rem <= 0) return -1;
    struct pollfd pfd;
    pfd.fd = (int)fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, (int)rem);
    if (pr <= 0) return -1;
    uint8_t ch = 0;
    ssize_t n = read((int)fd, &ch, 1);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) break;
    if (ch == '\n') break;
    if (ch != '\r') {
      out.data[total++] = ch;
    }
  }
  return total;
}

int64_t vmm_read_http_headers(int64_t fd, coax_v_u8 out, int64_t timeout_ms) {
  if (fd < 0 || !out.data || out.count <= 0) return -1;
  int64_t deadline = mono_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
  int64_t total = 0;
  while (total < out.count) {
    int64_t rem = deadline - mono_ms();
    if (rem <= 0) return -1;
    struct pollfd pfd;
    pfd.fd = (int)fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, (int)rem);
    if (pr <= 0) return -1;
    uint8_t ch = 0;
    ssize_t n = read((int)fd, &ch, 1);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) break;
    out.data[total++] = ch;
    if (total >= 4 &&
        out.data[total - 4] == '\r' && out.data[total - 3] == '\n' &&
        out.data[total - 2] == '\r' && out.data[total - 1] == '\n') {
      break;
    }
    if (total >= 2 && out.data[total - 2] == '\n' && out.data[total - 1] == '\n') {
      break;
    }
  }
  return total;
}

int64_t vmm_write_all(int64_t fd, coax_v_u8 data, int64_t timeout_ms) {
  if (fd < 0 || !data.data || data.count < 0) return -1;
  int64_t deadline = mono_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
  size_t off = 0;
  while (off < (size_t)data.count) {
    int64_t rem = deadline - mono_ms();
    if (rem <= 0) return -1;
    struct pollfd pfd;
    pfd.fd = (int)fd;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, (int)rem);
    if (pr <= 0) return -1;
    ssize_t n = write((int)fd, data.data + off, (size_t)data.count - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) return -1;
    off += (size_t)n;
  }
  return (int64_t)off;
}

int64_t vmm_close_fd(int64_t fd) {
  if (fd < 0) return 0;
  return close((int)fd) == 0 ? 0 : -1;
}

/* ---- Post-DNS IP resolution & verified-IP connect ---- */

int64_t vmm_parse_ip_literal(coax_v_u8 host, coax_v_u8 out_bytes) {
  char h[256];
  if (copy_cstr(host, h, sizeof h) != 0) return 0;
  if (out_bytes.count < 16) return -1;
  struct in_addr v4;
  if (inet_pton(AF_INET, h, &v4) == 1) {
    memcpy(out_bytes.data, &v4, 4);
    return 4;
  }
  struct in6_addr v6;
  if (inet_pton(AF_INET6, h, &v6) == 1) {
    memcpy(out_bytes.data, &v6, 16);
    return 6;
  }
  return 0;
}

int64_t vmm_resolve_host(coax_v_u8 host, coax_v_u8 out_records) {
  char h[256];
  if (copy_cstr(host, h, sizeof h) != 0) return -1;
  struct addrinfo hints;
  memset(&hints, 0, sizeof hints);
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  struct addrinfo *res = NULL;
  if (getaddrinfo(h, NULL, &hints, &res) != 0 || !res) {
    return -1;
  }
  int64_t count = 0;
  int64_t max_rec = out_records.count / 17;
  for (struct addrinfo *p = res; p && count < max_rec; p = p->ai_next) {
    uint8_t *slot = out_records.data + count * 17;
    if (p->ai_family == AF_INET) {
      struct sockaddr_in *s4 = (struct sockaddr_in *)p->ai_addr;
      memset(slot, 0, 17);
      slot[0] = 4;
      memcpy(slot + 1, &s4->sin_addr, 4);
      count++;
    } else if (p->ai_family == AF_INET6) {
      struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)p->ai_addr;
      memset(slot, 0, 17);
      slot[0] = 6;
      memcpy(slot + 1, &s6->sin6_addr, 16);
      count++;
    }
  }
  freeaddrinfo(res);
  return count;
}

int64_t vmm_connect_ip(int64_t family, coax_v_u8 ip_bytes, int64_t port, int64_t timeout_ms) {
  if (port < 1 || port > 65535) return -1;
  if (family == 4) {
    if (ip_bytes.count < 4) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    memcpy(&addr.sin_addr, ip_bytes.data, 4);
    if (connect_with_timeout(fd, (struct sockaddr *)&addr, sizeof addr, timeout_ms) != 0) {
      close(fd);
      return -1;
    }
    return (int64_t)fd;
  } else if (family == 6) {
    if (ip_bytes.count < 16) return -1;
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof addr);
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons((uint16_t)port);
    memcpy(&addr.sin6_addr, ip_bytes.data, 16);
    if (connect_with_timeout(fd, (struct sockaddr *)&addr, sizeof addr, timeout_ms) != 0) {
      close(fd);
      return -1;
    }
    return (int64_t)fd;
  }
  return -1;
}

int64_t vmm_tunnel_bidir(int64_t fd_a, int64_t fd_b, int64_t timeout_ms) {
  if (fd_a < 0 || fd_b < 0) return -1;
  int64_t deadline = mono_ms() + (timeout_ms > 0 ? timeout_ms : 15000);
  uint8_t buf[8192];
  int64_t relayed = 0;
  for (;;) {
    int64_t rem = deadline - mono_ms();
    if (rem <= 0) break;
    struct pollfd pfds[2];
    pfds[0].fd = (int)fd_a; pfds[0].events = POLLIN; pfds[0].revents = 0;
    pfds[1].fd = (int)fd_b; pfds[1].events = POLLIN; pfds[1].revents = 0;
    int pr = poll(pfds, 2, (int)(rem > 1000 ? 1000 : rem));
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) continue;
    for (int i = 0; i < 2; i++) {
      if (pfds[i].revents & (POLLIN | POLLHUP)) {
        int src = pfds[i].fd;
        int dst = (i == 0) ? (int)fd_b : (int)fd_a;
        ssize_t r = read(src, buf, sizeof buf);
        if (r <= 0) return relayed;
        size_t off = 0;
        while (off < (size_t)r) {
          ssize_t w = write(dst, buf + off, (size_t)r - off);
          if (w <= 0) return relayed;
          off += (size_t)w;
        }
        relayed += (int64_t)r;
      } else if (pfds[i].revents & (POLLERR | POLLNVAL)) {
        return relayed;
      }
    }
  }
  return relayed;
}

/* ---- Subprocess lifecycle ---- */

int64_t vmm_spawn_argv(coax_v_u8 argv_nul, coax_v_u8 log_path) {
  if (!argv_nul.data || argv_nul.count <= 0 || argv_nul.count >= 8192) return -1;
  char storage[8192];
  memcpy(storage, argv_nul.data, (size_t)argv_nul.count);
  storage[argv_nul.count] = '\0';

  char *argv[128];
  int argc = 0;
  int64_t i = 0;
  while (i < argv_nul.count && argc < 127) {
    if (storage[i] == '\0') { i++; continue; }
    argv[argc++] = &storage[i];
    while (i < argv_nul.count && storage[i] != '\0') i++;
  }
  argv[argc] = NULL;
  if (argc < 1) return -1;

  char logp[1024];
  int has_log = (log_path.data && log_path.count > 0 && copy_cstr(log_path, logp, sizeof logp) == 0);

  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    (void)setsid();
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) { dup2(devnull, STDIN_FILENO); if (devnull > 2) close(devnull); }
    int out_fd = has_log
      ? open(logp, O_WRONLY | O_CREAT | O_TRUNC, 0600)
      : open("/dev/null", O_WRONLY);
    if (out_fd >= 0) {
      dup2(out_fd, STDOUT_FILENO);
      dup2(out_fd, STDERR_FILENO);
      if (out_fd > 2) close(out_fd);
    }
    execvp(argv[0], argv);
    _exit(127);
  }
  return (int64_t)pid;
}

int64_t vmm_pid_alive(int64_t pid) {
  if (pid <= 1) return 0;
  int st = 0;
  pid_t r = waitpid((pid_t)pid, &st, WNOHANG);
  if (r == (pid_t)pid) return 0;
  if (kill((pid_t)pid, 0) == 0) return 1;
  return 0;
}

int64_t vmm_kill_pid(int64_t pid, int64_t sig) {
  if (pid <= 1) return -1;
  int s = (sig == 9) ? SIGKILL : SIGTERM;
  (void)kill((pid_t)(-pid), s);
  int rc = kill((pid_t)pid, s);
  return (rc == 0 || errno == ESRCH) ? 0 : -1;
}

int64_t vmm_wait_pid(int64_t pid, int64_t timeout_ms) {
  if (pid <= 1) return -1;
  int64_t deadline = mono_ms() + (timeout_ms > 0 ? timeout_ms : 1000);
  for (;;) {
    int st = 0;
    pid_t r = waitpid((pid_t)pid, &st, WNOHANG);
    if (r == (pid_t)pid) {
      if (WIFEXITED(st)) return (int64_t)WEXITSTATUS(st);
      if (WIFSIGNALED(st)) return (int64_t)(128 + WTERMSIG(st));
      return 0;
    }
    if (r < 0) {
      if (errno == ECHILD) return 0;
      return -1;
    }
    if (mono_ms() >= deadline) return -2;
    vmm_sleep_ms(20);
  }
}
