/* Firm reason: 6 (minimal static Linux guest AF_VSOCK :10420 RPC daemon for KVM microVM workrooms; narrow guest-kernel syscall boundary for ping/exec/read_file/write_file/git_commit/egress_check/shutdown) */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/vm_sockets.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#endif

#define DEFAULT_RPC_PORT    10420
#define DEFAULT_EGRESS_PORT 10421
#define MAX_LINE_LEN        65536
#define MAX_IO_CAP          32768

static volatile sig_atomic_t g_stop = 0;
static int64_t g_boot_ms = 0;

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
}

static int write_all(int fd, const char *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

/* Minimal JSON string-field extractor (handles \" \\ \n \r \t escapes). */
static int json_get_str(const char *json, const char *key, char *out, size_t cap) {
  char pat[128];
  int pn = snprintf(pat, sizeof pat, "\"%s\"", key);
  if (pn < 0 || (size_t)pn >= sizeof pat) return -1;
  const char *p = strstr(json, pat);
  if (!p) return -1;
  p += pn;
  while (*p == ' ' || *p == '\t') p++;
  if (*p != ':') return -1;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  if (*p != '"') return -1;
  p++;
  size_t pos = 0;
  while (*p && *p != '"') {
    char c = *p++;
    if (c == '\\' && *p) {
      char e = *p++;
      if (e == 'n') c = '\n';
      else if (e == 'r') c = '\r';
      else if (e == 't') c = '\t';
      else if (e == '"') c = '"';
      else if (e == '\\') c = '\\';
      else if (e == '/') c = '/';
      else c = e;
    }
    if (pos + 1 < cap) out[pos++] = c;
  }
  if (*p != '"') return -1;
  out[pos] = '\0';
  return (int)pos;
}

static int json_get_int(const char *json, const char *key, int64_t def_val) {
  char pat[128];
  int pn = snprintf(pat, sizeof pat, "\"%s\"", key);
  if (pn < 0 || (size_t)pn >= sizeof pat) return (int)def_val;
  const char *p = strstr(json, pat);
  if (!p) return (int)def_val;
  p += pn;
  while (*p == ' ' || *p == '\t') p++;
  if (*p != ':') return (int)def_val;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  char *end = NULL;
  long long v = strtoll(p, &end, 10);
  if (end == p) return (int)def_val;
  return (int)v;
}

static size_t json_escape(const char *src, size_t srclen, char *dst, size_t cap) {
  size_t pos = 0;
  for (size_t i = 0; i < srclen && pos + 6 < cap; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '"') { dst[pos++] = '\\'; dst[pos++] = '"'; }
    else if (c == '\\') { dst[pos++] = '\\'; dst[pos++] = '\\'; }
    else if (c == '\n') { dst[pos++] = '\\'; dst[pos++] = 'n'; }
    else if (c == '\r') { dst[pos++] = '\\'; dst[pos++] = 'r'; }
    else if (c == '\t') { dst[pos++] = '\\'; dst[pos++] = 't'; }
    else if (c < 0x20) {
      pos += (size_t)snprintf(dst + pos, cap - pos, "\\u%04x", (unsigned)c);
    } else {
      dst[pos++] = (char)c;
    }
  }
  if (pos < cap) dst[pos] = '\0';
  return pos;
}

static int run_shell_cmd(const char *cmd, const char *cwd, int timeout_ms,
                         char *out_buf, size_t out_cap, size_t *out_len,
                         char *err_buf, size_t err_cap, size_t *err_len) {
  int p_out[2], p_err[2];
  if (pipe(p_out) != 0) return -1;
  if (pipe(p_err) != 0) { close(p_out[0]); close(p_out[1]); return -1; }

  pid_t pid = fork();
  if (pid < 0) {
    close(p_out[0]); close(p_out[1]);
    close(p_err[0]); close(p_err[1]);
    return -1;
  }
  if (pid == 0) {
    (void)setsid();
    dup2(p_out[1], STDOUT_FILENO);
    dup2(p_err[1], STDERR_FILENO);
    close(p_out[0]); close(p_out[1]);
    close(p_err[0]); close(p_err[1]);
    if (cwd && cwd[0] != '\0') {
      (void)chdir(cwd);
    }
    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    _exit(127);
  }

  close(p_out[1]);
  close(p_err[1]);
  fcntl(p_out[0], F_SETFL, O_NONBLOCK);
  fcntl(p_err[0], F_SETFL, O_NONBLOCK);

  int64_t deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
  int out_open = 1, err_open = 1;
  *out_len = 0;
  *err_len = 0;
  int timed_out = 0;

  while (out_open || err_open) {
    int64_t rem = deadline - now_ms();
    if (rem <= 0) {
      timed_out = 1;
      kill(-pid, SIGKILL);
      kill(pid, SIGKILL);
      break;
    }
    struct pollfd pfds[2];
    int nfds = 0;
    if (out_open) { pfds[nfds].fd = p_out[0]; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
    if (err_open) { pfds[nfds].fd = p_err[0]; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
    int pr = poll(pfds, (nfds_t)nfds, (int)(rem > 200 ? 200 : rem));
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) continue;
    int idx = 0;
    if (out_open) {
      if (pfds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
        char tmp[1024];
        ssize_t n = read(p_out[0], tmp, sizeof tmp);
        if (n <= 0) { out_open = 0; }
        else {
          size_t take = (size_t)n;
          if (*out_len + take > out_cap) take = out_cap - *out_len;
          if (take > 0) { memcpy(out_buf + *out_len, tmp, take); *out_len += take; }
        }
      }
      idx++;
    }
    if (err_open) {
      if (pfds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
        char tmp[1024];
        ssize_t n = read(p_err[0], tmp, sizeof tmp);
        if (n <= 0) { err_open = 0; }
        else {
          size_t take = (size_t)n;
          if (*err_len + take > err_cap) take = err_cap - *err_len;
          if (take > 0) { memcpy(err_buf + *err_len, tmp, take); *err_len += take; }
        }
      }
    }
  }

  close(p_out[0]);
  close(p_err[0]);
  int st = 0;
  waitpid(pid, &st, 0);
  if (timed_out) return 124;
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
  return -1;
}

static void handle_egress_check(int cfd, const char *req) {
  char host[256];
  if (json_get_str(req, "host", host, sizeof host) <= 0) {
    const char *e = "{\"ok\":false,\"op\":\"egress_check\",\"error\":\"missing_host\"}\n";
    write_all(cfd, e, strlen(e));
    return;
  }
  int target_port = json_get_int(req, "port", 80);
  int egress_port = json_get_int(req, "egress_port", DEFAULT_EGRESS_PORT);
  char reply[8192];

#if defined(__linux__)
  int sfd = socket(AF_VSOCK, SOCK_STREAM, 0);
  if (sfd < 0) {
    int n = snprintf(reply, sizeof reply,
      "{\"ok\":false,\"op\":\"egress_check\",\"error\":\"vsock_socket_failed\",\"errno\":%d}\n", errno);
    write_all(cfd, reply, (size_t)n);
    return;
  }
  struct sockaddr_vm sa;
  memset(&sa, 0, sizeof sa);
  sa.svm_family = AF_VSOCK;
  sa.svm_cid = VMADDR_CID_HOST; /* CID 2 = host egress proxy */
  sa.svm_port = (unsigned int)egress_port;
  if (connect(sfd, (struct sockaddr *)&sa, sizeof sa) != 0) {
    int e = errno;
    close(sfd);
    int n = snprintf(reply, sizeof reply,
      "{\"ok\":false,\"op\":\"egress_check\",\"error\":\"vsock_connect_host_failed\",\"errno\":%d}\n", e);
    write_all(cfd, reply, (size_t)n);
    return;
  }

  char http_req[512];
  int hlen = snprintf(http_req, sizeof http_req,
    "CONNECT %s:%d HTTP/1.1\r\nHost: %s:%d\r\n\r\n", host, target_port, host, target_port);
  write_all(sfd, http_req, (size_t)hlen);

  char resp[4096];
  size_t rtot = 0;
  int64_t deadline = now_ms() + 5000;
  while (rtot + 1 < sizeof resp) {
    int64_t rem = deadline - now_ms();
    if (rem <= 0) break;
    struct pollfd pfd = { .fd = sfd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, (int)rem);
    if (pr <= 0) break;
    ssize_t r = read(sfd, resp + rtot, sizeof resp - 1 - rtot);
    if (r <= 0) break;
    rtot += (size_t)r;
    if (strstr(resp, "\r\n\r\n") != NULL && rtot > 32) {
      /* Give tiny grace for JSON body after headers on 403 */
      struct pollfd p2 = { .fd = sfd, .events = POLLIN, .revents = 0 };
      if (poll(&p2, 1, 50) <= 0) break;
    }
  }
  close(sfd);
  resp[rtot] = '\0';

  int status_code = 0;
  const char *sp = strchr(resp, ' ');
  if (sp) status_code = atoi(sp + 1);

  char esc[6144];
  json_escape(resp, rtot, esc, sizeof esc);
  int n = snprintf(reply, sizeof reply,
    "{\"ok\":true,\"op\":\"egress_check\",\"status_code\":%d,\"response\":\"%s\"}\n",
    status_code, esc);
  write_all(cfd, reply, (size_t)n);
#else
  (void)target_port; (void)egress_port;
  int n = snprintf(reply, sizeof reply,
    "{\"ok\":false,\"op\":\"egress_check\",\"error\":\"af_vsock_linux_only\"}\n");
  write_all(cfd, reply, (size_t)n);
#endif
}

static int handle_request(int cfd, const char *req) {
  char op[64];
  if (json_get_str(req, "op", op, sizeof op) <= 0) {
    const char *e = "{\"ok\":false,\"error\":\"missing_op\"}\n";
    write_all(cfd, e, strlen(e));
    return 0;
  }

  if (strcmp(op, "ping") == 0) {
    char reply[256];
    int n = snprintf(reply, sizeof reply,
      "{\"ok\":true,\"op\":\"ping\",\"pid\":%ld,\"uptime_ms\":%lld}\n",
      (long)getpid(), (long long)(now_ms() - g_boot_ms));
    write_all(cfd, reply, (size_t)n);
    return 0;
  }

  if (strcmp(op, "shutdown") == 0) {
    const char *r = "{\"ok\":true,\"op\":\"shutdown\"}\n";
    write_all(cfd, r, strlen(r));
    sync();
    return 1;
  }

  if (strcmp(op, "egress_check") == 0) {
    handle_egress_check(cfd, req);
    return 0;
  }

  if (strcmp(op, "read_file") == 0) {
    char path[1024];
    if (json_get_str(req, "path", path, sizeof path) <= 0) {
      const char *e = "{\"ok\":false,\"op\":\"read_file\",\"error\":\"missing_path\"}\n";
      write_all(cfd, e, strlen(e));
      return 0;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
      char reply[512];
      int n = snprintf(reply, sizeof reply,
        "{\"ok\":false,\"op\":\"read_file\",\"error\":\"%s\",\"errno\":%d}\n",
        strerror(errno), errno);
      write_all(cfd, reply, (size_t)n);
      return 0;
    }
    static char fbuf[MAX_IO_CAP];
    static char esc[MAX_IO_CAP * 2];
    static char reply[MAX_IO_CAP * 2 + 256];
    ssize_t r = read(fd, fbuf, sizeof fbuf);
    int e = errno;
    close(fd);
    if (r < 0) {
      int n = snprintf(reply, sizeof reply,
        "{\"ok\":false,\"op\":\"read_file\",\"error\":\"%s\",\"errno\":%d}\n",
        strerror(e), e);
      write_all(cfd, reply, (size_t)n);
      return 0;
    }
    json_escape(fbuf, (size_t)r, esc, sizeof esc);
    int n = snprintf(reply, sizeof reply,
      "{\"ok\":true,\"op\":\"read_file\",\"bytes\":%ld,\"content\":\"%s\"}\n",
      (long)r, esc);
    write_all(cfd, reply, (size_t)n);
    return 0;
  }

  if (strcmp(op, "write_file") == 0) {
    char path[1024];
    static char content[MAX_IO_CAP];
    if (json_get_str(req, "path", path, sizeof path) <= 0) {
      const char *e = "{\"ok\":false,\"op\":\"write_file\",\"error\":\"missing_path\"}\n";
      write_all(cfd, e, strlen(e));
      return 0;
    }
    int clen = json_get_str(req, "content", content, sizeof content);
    if (clen < 0) {
      const char *e = "{\"ok\":false,\"op\":\"write_file\",\"error\":\"missing_content\"}\n";
      write_all(cfd, e, strlen(e));
      return 0;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
      char reply[512];
      int n = snprintf(reply, sizeof reply,
        "{\"ok\":false,\"op\":\"write_file\",\"error\":\"%s\",\"errno\":%d}\n",
        strerror(errno), errno);
      write_all(cfd, reply, (size_t)n);
      return 0;
    }
    int wrc = write_all(fd, content, (size_t)clen);
    int e = errno;
    fsync(fd);
    close(fd);
    char reply[256];
    if (wrc != 0) {
      int n = snprintf(reply, sizeof reply,
        "{\"ok\":false,\"op\":\"write_file\",\"error\":\"%s\",\"errno\":%d}\n",
        strerror(e), e);
      write_all(cfd, reply, (size_t)n);
      return 0;
    }
    int n = snprintf(reply, sizeof reply,
      "{\"ok\":true,\"op\":\"write_file\",\"bytes\":%d}\n", clen);
    write_all(cfd, reply, (size_t)n);
    return 0;
  }

  if (strcmp(op, "exec") == 0) {
    static char cmd[4096];
    char cwd[512];
    if (json_get_str(req, "cmd", cmd, sizeof cmd) <= 0) {
      const char *e = "{\"ok\":false,\"op\":\"exec\",\"error\":\"missing_cmd\"}\n";
      write_all(cfd, e, strlen(e));
      return 0;
    }
    if (json_get_str(req, "cwd", cwd, sizeof cwd) <= 0) {
      strcpy(cwd, "/workspace");
    }
    int timeout_ms = json_get_int(req, "timeout_ms", 10000);
    static char obuf[MAX_IO_CAP], ebuf[MAX_IO_CAP];
    static char oesc[MAX_IO_CAP * 2], eesc[MAX_IO_CAP * 2];
    static char reply[MAX_IO_CAP * 4 + 512];
    size_t olen = 0, elen = 0;
    int rc = run_shell_cmd(cmd, cwd, timeout_ms, obuf, sizeof obuf, &olen, ebuf, sizeof ebuf, &elen);
    json_escape(obuf, olen, oesc, sizeof oesc);
    json_escape(ebuf, elen, eesc, sizeof eesc);
    int n = snprintf(reply, sizeof reply,
      "{\"ok\":true,\"op\":\"exec\",\"exit_code\":%d,\"stdout\":\"%s\",\"stderr\":\"%s\"}\n",
      rc, oesc, eesc);
    write_all(cfd, reply, (size_t)n);
    return 0;
  }

  if (strcmp(op, "git_commit") == 0) {
    char repo[512];
    char msg[512];
    if (json_get_str(req, "repo", repo, sizeof repo) <= 0) strcpy(repo, "/workspace");
    if (json_get_str(req, "message", msg, sizeof msg) <= 0) strcpy(msg, "workroom commit");
    /* Sanitize single quotes out of msg for safe shell invocation */
    for (size_t i = 0; msg[i]; i++) {
      if (msg[i] == '\'' || msg[i] == '\n' || msg[i] == '\r') msg[i] = ' ';
    }
    char cmd[2048];
    snprintf(cmd, sizeof cmd,
      "if command -v git >/dev/null 2>&1; then "
      "HOME=/tmp git -c safe.directory='%s' -C '%s' -c user.name=workroom -c user.email=workroom@local add -A && "
      "HOME=/tmp git -c safe.directory='%s' -C '%s' -c user.name=workroom -c user.email=workroom@local commit -m '%s'; "
      "else echo 'git_not_installed_in_guest' >&2; exit 127; fi",
      repo, repo, repo, repo, msg);
    static char obuf[4096], ebuf[4096];
    static char oesc[8192], eesc[8192];
    static char reply[18000];
    size_t olen = 0, elen = 0;
    int rc = run_shell_cmd(cmd, repo, 10000, obuf, sizeof obuf, &olen, ebuf, sizeof ebuf, &elen);
    json_escape(obuf, olen, oesc, sizeof oesc);
    json_escape(ebuf, elen, eesc, sizeof eesc);
    int n = snprintf(reply, sizeof reply,
      "{\"ok\":%s,\"op\":\"git_commit\",\"exit_code\":%d,\"stdout\":\"%s\",\"stderr\":\"%s\"}\n",
      rc == 0 ? "true" : "false", rc, oesc, eesc);
    write_all(cfd, reply, (size_t)n);
    return 0;
  }

  const char *e = "{\"ok\":false,\"error\":\"unknown_op\"}\n";
  write_all(cfd, e, strlen(e));
  return 0;
}

static int read_req_line(int fd, char *buf, size_t cap) {
  size_t pos = 0;
  int64_t deadline = now_ms() + 10000;
  while (pos + 1 < cap) {
    int64_t rem = deadline - now_ms();
    if (rem <= 0) return -1;
    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, (int)rem);
    if (pr <= 0) return -1;
    char c = 0;
    ssize_t n = read(fd, &c, 1);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) break;
    if (c == '\n') break;
    if (c != '\r') buf[pos++] = c;
  }
  buf[pos] = '\0';
  return (int)pos;
}

#if defined(__linux__)
static void guest_load_module(const char *path) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  (void)syscall(SYS_finit_module, fd, "", 0);
  close(fd);
}

static void guest_early_init(void) {
  (void)mkdir("/proc", 0755);
  (void)mkdir("/sys", 0755);
  (void)mkdir("/dev", 0755);
  (void)mkdir("/tmp", 01777);
  (void)mkdir("/workspace", 0755);
  (void)mount("proc", "/proc", "proc", 0, "");
  (void)mount("sysfs", "/sys", "sysfs", 0, "");
  (void)mount("devtmpfs", "/dev", "devtmpfs", 0, "");
  (void)mount("tmpfs", "/tmp", "tmpfs", 0, "");

  static const char *mods[] = {
    "/lib/modules/virtio_ring.ko",
    "/lib/modules/virtio.ko",
    "/lib/modules/virtio_pci_legacy_dev.ko",
    "/lib/modules/virtio_pci_modern_dev.ko",
    "/lib/modules/virtio_pci.ko",
    "/lib/modules/vsock.ko",
    "/lib/modules/vmw_vsock_virtio_transport_common.ko",
    "/lib/modules/vmw_vsock_virtio_transport.ko",
    "/lib/modules/netfs.ko",
    "/lib/modules/9pnet.ko",
    "/lib/modules/9pnet_virtio.ko",
    "/lib/modules/9p.ko",
    "/lib/modules/fuse.ko",
    "/lib/modules/virtiofs.ko",
    NULL
  };
  for (int i = 0; mods[i]; i++) {
    guest_load_module(mods[i]);
  }

  if (mount("workspace", "/workspace", "9p", 0, "trans=virtio,version=9p2000.L,msize=262144") != 0) {
    (void)mount("workspace", "/workspace", "virtiofs", 0, "");
  }
  setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
  fprintf(stderr, "OA_GUEST_INIT_READY\n");
  fflush(stderr);
}
#endif

int main(int argc, char **argv) {
  int port = DEFAULT_RPC_PORT;
  const char *unix_path = NULL;
  int do_init = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
      port = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--unix") == 0 && i + 1 < argc) {
      unix_path = argv[++i];
    } else if (strcmp(argv[i], "--init") == 0) {
      do_init = 1;
    }
  }

#if defined(__linux__)
  if (do_init || getpid() == 1) {
    guest_early_init();
  }
#else
  (void)do_init;
#endif

  g_boot_ms = now_ms();
  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, on_sig);
  signal(SIGTERM, on_sig);

  int lfd = -1;
  if (unix_path) {
    unlink(unix_path);
    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket AF_UNIX"); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, unix_path, sizeof addr.sun_path - 1);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0) { perror("bind AF_UNIX"); return 1; }
    if (listen(lfd, 16) != 0) { perror("listen AF_UNIX"); return 1; }
  } else {
#if defined(__linux__)
    lfd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket AF_VSOCK"); return 1; }
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof addr);
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = VMADDR_CID_ANY;
    addr.svm_port = (unsigned int)port;
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0) { perror("bind AF_VSOCK"); return 1; }
    if (listen(lfd, 16) != 0) { perror("listen AF_VSOCK"); return 1; }
    fprintf(stderr, "OA_VSOCKD_READY port=%d pid=%ld\n", port, (long)getpid());
    fflush(stderr);
#else
    fprintf(stderr, "oa-vsockd requires --unix PATH on non-Linux hosts\n");
    return 2;
#endif
  }

  static char line[MAX_LINE_LEN];
  int do_shutdown = 0;
  while (!g_stop && !do_shutdown) {
    struct pollfd pfd = { .fd = lfd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, 500);
    if (pr <= 0) continue;
    int cfd = accept(lfd, NULL, NULL);
    if (cfd < 0) continue;
    for (;;) {
      int n = read_req_line(cfd, line, sizeof line);
      if (n <= 0) break;
      if (handle_request(cfd, line)) {
        do_shutdown = 1;
        break;
      }
    }
    close(cfd);
  }

  close(lfd);
  if (unix_path) unlink(unix_path);
#if defined(__linux__)
  if (do_shutdown && getpid() == 1) {
    sync();
    reboot(RB_POWER_OFF);
  }
#endif
  return 0;
}
