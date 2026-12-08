/* Firm reason: 6 (narrow #boundary C shim for OS syscalls: AF_UNIX SO_PEERCRED/getpeereid, /dev/tpmrm0 TPM2 I/O, 0700/0600 fstat/chmod, explicit_bzero) */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__APPLE__) && !defined(__STDC_WANT_LIB_EXT1__)
#define __STDC_WANT_LIB_EXT1__ 1
#endif

#include "tpm2_boundary.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- Internal helpers ---- */

static void wipe_bytes(void *p, size_t n) {
  if (!p || n == 0) return;
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))
  explicit_bzero(p, n);
#elif defined(__APPLE__)
  (void)memset_s(p, n, 0, n);
#else
  volatile unsigned char *vp = (volatile unsigned char *)p;
  while (n--) *vp++ = 0;
#if defined(__GNUC__) || defined(__clang__)
  __asm__ __volatile__("" : : "r"(p) : "memory");
#endif
#endif
}

static int copy_cpath(coax_v_u8 s, char *dst, size_t cap) {
  if (!s.data || s.count <= 0 || (size_t)s.count >= cap) return -1;
  for (int64_t i = 0; i < s.count; i++) {
    if (s.data[i] == '\0') return -1;
  }
  memcpy(dst, s.data, (size_t)s.count);
  dst[s.count] = '\0';
  return 0;
}

static int set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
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

/* ---- Process, signal, clock, env, stdio, wipe ---- */

static volatile sig_atomic_t g_stop_signal = 0;

static void on_stop_signal(int sig) {
  g_stop_signal = sig;
}

int64_t oa_geteuid(void) {
  return (int64_t)geteuid();
}

int64_t oa_now_sec(void) {
  return (int64_t)time(NULL);
}

int64_t oa_signal_install(void) {
  g_stop_signal = 0;
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sigemptyset(&sa.sa_mask);
  sa.sa_handler = on_stop_signal;
  if (sigaction(SIGINT, &sa, NULL) != 0) return -1;
  if (sigaction(SIGTERM, &sa, NULL) != 0) return -1;
  return 0;
}

int64_t oa_signal_stopped(void) {
  return (int64_t)g_stop_signal;
}

int64_t oa_getenv(coax_v_u8 name, coax_v_u8 out) {
  char key[256];
  if (copy_cpath(name, key, sizeof key) != 0) return -1;
  const char *val = getenv(key);
  if (!val) return -1;
  size_t n = strlen(val);
  if ((int64_t)n > out.count) return -1;
  if (n > 0 && out.data) memcpy(out.data, val, n);
  return (int64_t)n;
}

int64_t oa_explicit_zero(coax_v_u8 buf) {
  if (buf.data && buf.count > 0) {
    wipe_bytes(buf.data, (size_t)buf.count);
  }
  return 0;
}

int64_t oa_stdout_write(coax_v_u8 s) {
  if (!s.data || s.count < 0) return -1;
  if (s.count == 0) return 0;
  return write_all_fd(STDOUT_FILENO, (const uint8_t *)s.data, (size_t)s.count) == 0 ? 0 : -1;
}

int64_t oa_stderr_write(coax_v_u8 s) {
  if (!s.data || s.count < 0) return -1;
  if (s.count == 0) return 0;
  return write_all_fd(STDERR_FILENO, (const uint8_t *)s.data, (size_t)s.count) == 0 ? 0 : -1;
}

/* ---- Strict 0700 dir + 0600 regular file vault storage ---- */

static int64_t check_dir_strict(const char *path) {
  struct stat st;
  if (lstat(path, &st) != 0) return OA_VAULT_ERR_IO;
  if (!S_ISDIR(st.st_mode)) return OA_VAULT_ERR_TYPE;
  if (st.st_uid != geteuid()) return OA_VAULT_ERR_UID;
  if ((st.st_mode & 0777) != 0700) return OA_VAULT_ERR_DIR_PERM;
  return OA_VAULT_OK;
}

int64_t oa_vault_ensure_dir(coax_v_u8 dir_path) {
  char path[4096];
  if (copy_cpath(dir_path, path, sizeof path) != 0) return OA_VAULT_ERR_PATH;

  struct stat st;
  if (lstat(path, &st) != 0) {
    if (errno != ENOENT) return OA_VAULT_ERR_IO;
    if (mkdir(path, 0700) != 0) return OA_VAULT_ERR_IO;
    /* Defeat process umask on newly created directory only. */
    if (chmod(path, 0700) != 0) return OA_VAULT_ERR_IO;
  }
  return check_dir_strict(path);
}

int64_t oa_vault_stat_dir_mode(coax_v_u8 dir_path) {
  char path[4096];
  if (copy_cpath(dir_path, path, sizeof path) != 0) return OA_VAULT_ERR_PATH;
  struct stat st;
  if (lstat(path, &st) != 0) return OA_VAULT_ERR_IO;
  if (!S_ISDIR(st.st_mode)) return OA_VAULT_ERR_TYPE;
  return (int64_t)(st.st_mode & 0777);
}

static int open_vault_file_strict(const char *path, int64_t *err_out) {
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) {
    if (errno == ENOENT) {
      *err_out = OA_VAULT_MISSING;
    } else if (errno == ELOOP) {
      *err_out = OA_VAULT_ERR_TYPE;
    } else {
      *err_out = OA_VAULT_ERR_IO;
    }
    return -1;
  }
  struct stat st;
  if (fstat(fd, &st) != 0) {
    close(fd);
    *err_out = OA_VAULT_ERR_IO;
    return -1;
  }
  if (!S_ISREG(st.st_mode)) {
    close(fd);
    *err_out = OA_VAULT_ERR_TYPE;
    return -1;
  }
  if (st.st_uid != geteuid()) {
    close(fd);
    *err_out = OA_VAULT_ERR_UID;
    return -1;
  }
  if ((st.st_mode & 0777) != 0600) {
    close(fd);
    *err_out = OA_VAULT_ERR_FILE_PERM;
    return -1;
  }
  *err_out = OA_VAULT_OK;
  return fd;
}

int64_t oa_vault_check_file(coax_v_u8 file_path) {
  char path[4096];
  if (copy_cpath(file_path, path, sizeof path) != 0) return OA_VAULT_ERR_PATH;
  int64_t err = OA_VAULT_OK;
  int fd = open_vault_file_strict(path, &err);
  if (fd >= 0) close(fd);
  return err;
}

int64_t oa_vault_file_mode(coax_v_u8 file_path) {
  char path[4096];
  if (copy_cpath(file_path, path, sizeof path) != 0) return OA_VAULT_ERR_PATH;
  struct stat st;
  if (lstat(path, &st) != 0) return OA_VAULT_ERR_IO;
  if (!S_ISREG(st.st_mode)) return OA_VAULT_ERR_TYPE;
  return (int64_t)(st.st_mode & 0777);
}

int64_t oa_vault_file_uid(coax_v_u8 file_path) {
  char path[4096];
  if (copy_cpath(file_path, path, sizeof path) != 0) return OA_VAULT_ERR_PATH;
  struct stat st;
  if (lstat(path, &st) != 0) return OA_VAULT_ERR_IO;
  if (!S_ISREG(st.st_mode)) return OA_VAULT_ERR_TYPE;
  return (int64_t)st.st_uid;
}

int64_t oa_vault_read_file(coax_v_u8 file_path, coax_v_u8 out) {
  char path[4096];
  if (copy_cpath(file_path, path, sizeof path) != 0) return OA_VAULT_ERR_PATH;
  if (!out.data || out.count <= 0) return OA_VAULT_ERR_SIZE;
  int64_t err = OA_VAULT_OK;
  int fd = open_vault_file_strict(path, &err);
  if (fd < 0) return err;

  int64_t total = 0;
  for (;;) {
    if (total == out.count) {
      uint8_t extra = 0;
      ssize_t peek = read(fd, &extra, 1);
      close(fd);
      if (peek > 0) return OA_VAULT_ERR_SIZE;
      return total;
    }
    ssize_t n = read(fd, out.data + total, (size_t)(out.count - total));
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return OA_VAULT_ERR_IO;
    }
    if (n == 0) break;
    total += (int64_t)n;
  }
  close(fd);
  return total;
}

int64_t oa_vault_write_file(coax_v_u8 dir_path, coax_v_u8 file_path, coax_v_u8 data) {
  char dir[4096], path[4096], tmp[4096];
  if (copy_cpath(dir_path, dir, sizeof dir) != 0) return OA_VAULT_ERR_PATH;
  if (copy_cpath(file_path, path, sizeof path) != 0) return OA_VAULT_ERR_PATH;
  if (!data.data && data.count > 0) return OA_VAULT_ERR_IO;

  int64_t derr = check_dir_strict(dir);
  if (derr != OA_VAULT_OK) return derr;

  /* If target already exists, refuse to overwrite symlinks or tampered permissions. */
  struct stat existing;
  if (lstat(path, &existing) == 0) {
    if (!S_ISREG(existing.st_mode)) return OA_VAULT_ERR_TYPE;
    if (existing.st_uid != geteuid()) return OA_VAULT_ERR_UID;
    if ((existing.st_mode & 0777) != 0600) return OA_VAULT_ERR_FILE_PERM;
  } else if (errno != ENOENT) {
    return OA_VAULT_ERR_IO;
  }

  static uint64_t seq = 0;
  seq++;
  int n = snprintf(tmp, sizeof tmp, "%s.tmp.%ld.%llu", path, (long)getpid(), (unsigned long long)seq);
  if (n <= 0 || (size_t)n >= sizeof tmp) return OA_VAULT_ERR_PATH;

  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return OA_VAULT_ERR_IO;
  if (fchmod(fd, 0600) != 0) {
    close(fd);
    unlink(tmp);
    return OA_VAULT_ERR_IO;
  }
  if (data.count > 0) {
    if (write_all_fd(fd, (const uint8_t *)data.data, (size_t)data.count) != 0) {
      close(fd);
      unlink(tmp);
      return OA_VAULT_ERR_IO;
    }
  }
  if (fsync(fd) != 0) {
    close(fd);
    unlink(tmp);
    return OA_VAULT_ERR_IO;
  }
  if (close(fd) != 0) {
    unlink(tmp);
    return OA_VAULT_ERR_IO;
  }
  if (rename(tmp, path) != 0) {
    unlink(tmp);
    return OA_VAULT_ERR_IO;
  }
  int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd >= 0) {
    (void)fsync(dfd);
    close(dfd);
  }
  return OA_VAULT_OK;
}

/* ---- TPM2 hardware probe & sealing ---- */

static int path_has_exec(const char *tool) {
  const char *path_env = getenv("PATH");
  if (!path_env || !*path_env) return 0;
  char candidate[4096];
  const char *p = path_env;
  while (*p) {
    const char *colon = strchr(p, ':');
    size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
    if (dlen > 0 && dlen + 1 + strlen(tool) + 1 < sizeof candidate) {
      memcpy(candidate, p, dlen);
      candidate[dlen] = '/';
      strcpy(candidate + dlen + 1, tool);
      if (access(candidate, X_OK) == 0) return 1;
    }
    if (!colon) break;
    p = colon + 1;
  }
  return 0;
}

static int tpm2_tools_present(void) {
  return path_has_exec("tpm2_createprimary") &&
         path_has_exec("tpm2_create") &&
         path_has_exec("tpm2_load") &&
         path_has_exec("tpm2_unseal");
}

static void resolve_tpm_dev(coax_v_u8 dev_path, char *out, size_t cap) {
  if (dev_path.data && dev_path.count > 0 && copy_cpath(dev_path, out, cap) == 0) {
    return;
  }
  const char *env = getenv("OA_SIGNER_TPM_DEV");
  if (env && *env && strlen(env) < cap) {
    strcpy(out, env);
    return;
  }
  snprintf(out, cap, "/dev/tpmrm0");
}

static int tpm2_transact_dev(const char *dev, const uint8_t *cmd, size_t cmd_len,
                             uint8_t *resp, size_t resp_cap, size_t *resp_len_out) {
  *resp_len_out = 0;
  int fd = open(dev, O_RDWR | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return -2; /* absent or inaccessible */

  if (write_all_fd(fd, cmd, cmd_len) != 0) {
    close(fd);
    return -1;
  }
  struct pollfd pfd;
  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  int pr = poll(&pfd, 1, 1000);
  if (pr <= 0) {
    close(fd);
    return -1;
  }
  ssize_t got = read(fd, resp, resp_cap);
  close(fd);
  if (got < 10) return -1;
  *resp_len_out = (size_t)got;
  return 0;
}

int64_t oa_tpm2_probe(coax_v_u8 dev_path) {
  char dev[512];
  resolve_tpm_dev(dev_path, dev, sizeof dev);

  /* Check for explicit non-device TCTI (e.g. swtpm/mssim/tabrmd) via TPM2TOOLS_TCTI.
     For device:<path> TCTIs, always probe the actual device node so --require-tpm fails closed. */
  const char *tcti_env = getenv("TPM2TOOLS_TCTI");
  if (tcti_env && *tcti_env) {
    if (strncmp(tcti_env, "device:", 7) == 0 && tcti_env[7] != '\0') {
      if (strlen(tcti_env + 7) < sizeof dev) {
        strcpy(dev, tcti_env + 7);
      }
    } else if (tpm2_tools_present()) {
      return OA_TPM2_TOOLS_READY;
    }
  }

  /* TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES=6, TPM_PT_FAMILY_INDICATOR=0x100, count=1) */
  static const uint8_t cmd_getcap[22] = {
    0x80, 0x01,             /* TPM_ST_NO_SESSIONS */
    0x00, 0x00, 0x00, 0x16, /* commandSize = 22 */
    0x00, 0x00, 0x01, 0x7a, /* TPM_CC_GetCapability */
    0x00, 0x00, 0x00, 0x06, /* TPM_CAP_TPM_PROPERTIES */
    0x00, 0x00, 0x01, 0x00, /* TPM_PT_FAMILY_INDICATOR */
    0x00, 0x00, 0x00, 0x01  /* propertyCount = 1 */
  };
  uint8_t resp[256];
  size_t rlen = 0;
  int rc = tpm2_transact_dev(dev, cmd_getcap, sizeof cmd_getcap, resp, sizeof resp, &rlen);
  if (rc == -2) return OA_TPM2_ABSENT;
  if (rc != 0 || rlen < 10) return OA_TPM2_ERR;

  uint16_t tag = (uint16_t)((resp[0] << 8) | resp[1]);
  uint32_t code = ((uint32_t)resp[6] << 24) | ((uint32_t)resp[7] << 16) |
                  ((uint32_t)resp[8] << 8) | (uint32_t)resp[9];
  if (tag != 0x8001 || code != 0) return OA_TPM2_ERR;

  return tpm2_tools_present() ? OA_TPM2_TOOLS_READY : OA_TPM2_DEV_READY;
}

int64_t oa_tpm2_get_random(coax_v_u8 dev_path, coax_v_u8 out) {
  if (!out.data || out.count <= 0 || out.count > 32) return -1;
  char dev[512];
  resolve_tpm_dev(dev_path, dev, sizeof dev);

  uint8_t cmd[12] = {
    0x80, 0x01,             /* TPM_ST_NO_SESSIONS */
    0x00, 0x00, 0x00, 0x0c, /* commandSize = 12 */
    0x00, 0x00, 0x01, 0x7b, /* TPM_CC_GetRandom */
    0x00, (uint8_t)out.count
  };
  uint8_t resp[128];
  size_t rlen = 0;
  int rc = tpm2_transact_dev(dev, cmd, sizeof cmd, resp, sizeof resp, &rlen);
  if (rc != 0 || rlen < 12) {
    wipe_bytes(resp, sizeof resp);
    return -1;
  }
  uint16_t tag = (uint16_t)((resp[0] << 8) | resp[1]);
  uint32_t code = ((uint32_t)resp[6] << 24) | ((uint32_t)resp[7] << 16) |
                  ((uint32_t)resp[8] << 8) | (uint32_t)resp[9];
  uint16_t got_n = (uint16_t)((resp[10] << 8) | resp[11]);
  if (tag != 0x8001 || code != 0 || (size_t)got_n + 12 > rlen || (int64_t)got_n > out.count) {
    wipe_bytes(resp, sizeof resp);
    return -1;
  }
  memcpy(out.data, resp + 12, got_n);
  wipe_bytes(resp, sizeof resp);
  return (int64_t)got_n;
}

static int run_tpm2_cmd(char *const argv[], const char *tcti,
                        const uint8_t *stdin_data, size_t stdin_len,
                        uint8_t *stdout_buf, size_t stdout_cap, size_t *stdout_len) {
  if (stdout_len) *stdout_len = 0;
  int in_pipe[2] = { -1, -1 };
  int out_pipe[2] = { -1, -1 };
  if (stdin_data && pipe(in_pipe) != 0) return -1;
  if (stdout_buf && pipe(out_pipe) != 0) {
    if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
    return -1;
  }

  pid_t pid = fork();
  if (pid < 0) {
    if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
    if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
    return -1;
  }
  if (pid == 0) {
    if (tcti && *tcti) setenv("TPM2TOOLS_TCTI", tcti, 1);
    if (stdin_data) {
      dup2(in_pipe[0], STDIN_FILENO);
      close(in_pipe[0]); close(in_pipe[1]);
    } else {
      int dn = open("/dev/null", O_RDONLY);
      if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
    }
    if (stdout_buf) {
      dup2(out_pipe[1], STDOUT_FILENO);
      close(out_pipe[0]); close(out_pipe[1]);
    } else {
      int dn = open("/dev/null", O_WRONLY);
      if (dn >= 0) { dup2(dn, STDOUT_FILENO); close(dn); }
    }
    int dn_err = open("/dev/null", O_WRONLY);
    if (dn_err >= 0) { dup2(dn_err, STDERR_FILENO); close(dn_err); }
    execvp(argv[0], argv);
    _exit(127);
  }

  if (stdin_data) {
    close(in_pipe[0]);
    (void)write_all_fd(in_pipe[1], stdin_data, stdin_len);
    close(in_pipe[1]);
  }
  size_t got_total = 0;
  if (stdout_buf) {
    close(out_pipe[1]);
    (void)set_nonblock(out_pipe[0]);
    int64_t deadline = (int64_t)time(NULL) + 10;
    for (;;) {
      int64_t rem = deadline - (int64_t)time(NULL);
      if (rem <= 0) break;
      struct pollfd pfd = { out_pipe[0], POLLIN, 0 };
      int pr = poll(&pfd, 1, (int)(rem * 1000));
      if (pr <= 0) break;
      ssize_t n = read(out_pipe[0], stdout_buf + got_total, stdout_cap - got_total);
      if (n <= 0) break;
      got_total += (size_t)n;
      if (got_total == stdout_cap) break;
    }
    close(out_pipe[0]);
  }

  int status = 0;
  int waited = 0;
  for (int i = 0; i < 100; i++) {
    pid_t w = waitpid(pid, &status, WNOHANG);
    if (w == pid) { waited = 1; break; }
    struct timespec ts = { 0, 100000000 }; /* 100ms */
    nanosleep(&ts, NULL);
  }
  if (!waited) {
    kill(pid, SIGKILL);
    (void)waitpid(pid, &status, 0);
    return -1;
  }
  if (stdout_len) *stdout_len = got_total;
  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void tpm2_flush_transient(const char *tcti_str) {
  char *cmd_flush[] = { "tpm2_flushcontext", "-t", NULL };
  (void)run_tpm2_cmd(cmd_flush, tcti_str, NULL, 0, NULL, 0, NULL);
}

static int64_t tpm2_seal_named_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 secret,
                                     const char *pub_leaf, const char *priv_leaf) {
  char dir[4096], tcti_buf[512];
  if (copy_cpath(state_dir, dir, sizeof dir) != 0) return -1;
  if (check_dir_strict(dir) != OA_VAULT_OK) return -2;
  if (!secret.data || secret.count <= 0 || secret.count > 128) return -1;

  const char *tcti_str = NULL;
  if (tcti.data && tcti.count > 0 && copy_cpath(tcti, tcti_buf, sizeof tcti_buf) == 0) {
    tcti_str = tcti_buf;
  } else {
    const char *env_tcti = getenv("TPM2TOOLS_TCTI");
    if (env_tcti && *env_tcti) {
      tcti_str = env_tcti;
    } else {
      const char *env_dev = getenv("OA_SIGNER_TPM_DEV");
      snprintf(tcti_buf, sizeof tcti_buf, "device:%s", (env_dev && *env_dev) ? env_dev : "/dev/tpmrm0");
      tcti_str = tcti_buf;
    }
  }

  char primary[4096], pub[4096], priv[4096];
  if (snprintf(primary, sizeof primary, "%s/.primary.ctx", dir) >= (int)sizeof primary) return -1;
  if (snprintf(pub, sizeof pub, "%s/%s", dir, pub_leaf) >= (int)sizeof pub) return -1;
  if (snprintf(priv, sizeof priv, "%s/%s", dir, priv_leaf) >= (int)sizeof priv) return -1;

  tpm2_flush_transient(tcti_str);
  char *cmd1[] = { "tpm2_createprimary", "-Q", "-C", "o", "-g", "sha256", "-G", "ecc", "-c", primary, NULL };
  if (run_tpm2_cmd(cmd1, tcti_str, NULL, 0, NULL, 0, NULL) != 0) {
    unlink(primary);
    tpm2_flush_transient(tcti_str);
    return -1;
  }

  char *cmd2[] = { "tpm2_create", "-Q", "-C", primary, "-i", "-", "-u", pub, "-r", priv, NULL };
  int rc = run_tpm2_cmd(cmd2, tcti_str, secret.data, (size_t)secret.count, NULL, 0, NULL);
  unlink(primary);
  tpm2_flush_transient(tcti_str);
  if (rc != 0) {
    unlink(pub);
    unlink(priv);
    return -1;
  }
  (void)chmod(pub, 0600);
  (void)chmod(priv, 0600);
  return 0;
}

static int64_t tpm2_unseal_named_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 out_secret,
                                       const char *pub_leaf, const char *priv_leaf) {
  char dir[4096], tcti_buf[512];
  if (copy_cpath(state_dir, dir, sizeof dir) != 0) return -1;
  if (check_dir_strict(dir) != OA_VAULT_OK) return -2;
  if (!out_secret.data || out_secret.count <= 0) return -1;

  const char *tcti_str = NULL;
  if (tcti.data && tcti.count > 0 && copy_cpath(tcti, tcti_buf, sizeof tcti_buf) == 0) {
    tcti_str = tcti_buf;
  } else {
    const char *env_tcti = getenv("TPM2TOOLS_TCTI");
    if (env_tcti && *env_tcti) {
      tcti_str = env_tcti;
    } else {
      const char *env_dev = getenv("OA_SIGNER_TPM_DEV");
      snprintf(tcti_buf, sizeof tcti_buf, "device:%s", (env_dev && *env_dev) ? env_dev : "/dev/tpmrm0");
      tcti_str = tcti_buf;
    }
  }

  char primary[4096], load_ctx[4096], pub[4096], priv[4096];
  if (snprintf(primary, sizeof primary, "%s/.primary.ctx", dir) >= (int)sizeof primary) return -1;
  if (snprintf(load_ctx, sizeof load_ctx, "%s/.seal.ctx", dir) >= (int)sizeof load_ctx) return -1;
  if (snprintf(pub, sizeof pub, "%s/%s", dir, pub_leaf) >= (int)sizeof pub) return -1;
  if (snprintf(priv, sizeof priv, "%s/%s", dir, priv_leaf) >= (int)sizeof priv) return -1;

  int64_t perr = OA_VAULT_OK;
  int pfd = open_vault_file_strict(pub, &perr);
  if (pfd < 0) return perr;
  close(pfd);
  pfd = open_vault_file_strict(priv, &perr);
  if (pfd < 0) return perr;
  close(pfd);

  tpm2_flush_transient(tcti_str);
  char *cmd1[] = { "tpm2_createprimary", "-Q", "-C", "o", "-g", "sha256", "-G", "ecc", "-c", primary, NULL };
  if (run_tpm2_cmd(cmd1, tcti_str, NULL, 0, NULL, 0, NULL) != 0) {
    unlink(primary);
    tpm2_flush_transient(tcti_str);
    return -1;
  }
  char *cmd2[] = { "tpm2_load", "-Q", "-C", primary, "-u", pub, "-r", priv, "-c", load_ctx, NULL };
  if (run_tpm2_cmd(cmd2, tcti_str, NULL, 0, NULL, 0, NULL) != 0) {
    unlink(primary);
    unlink(load_ctx);
    tpm2_flush_transient(tcti_str);
    return -1;
  }
  tpm2_flush_transient(tcti_str);
  size_t got = 0;
  char *cmd3[] = { "tpm2_unseal", "-Q", "-c", load_ctx, NULL };
  int rc = run_tpm2_cmd(cmd3, tcti_str, NULL, 0, out_secret.data, (size_t)out_secret.count, &got);
  unlink(primary);
  unlink(load_ctx);
  tpm2_flush_transient(tcti_str);
  if (rc != 0) {
    wipe_bytes(out_secret.data, (size_t)out_secret.count);
    return -1;
  }
  return (int64_t)got;
}

int64_t oa_tpm2_seal_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 secret) {
  return tpm2_seal_named_tools(state_dir, tcti, secret, "seal.pub", "seal.priv");
}

int64_t oa_tpm2_unseal_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 out_secret) {
  return tpm2_unseal_named_tools(state_dir, tcti, out_secret, "seal.pub", "seal.priv");
}

int64_t oa_tpm2_seal_oaci_psk_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 secret) {
  return tpm2_seal_named_tools(state_dir, tcti, secret, "oaci_psk.pub", "oaci_psk.priv");
}

int64_t oa_tpm2_unseal_oaci_psk_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 out_secret) {
  return tpm2_unseal_named_tools(state_dir, tcti, out_secret, "oaci_psk.pub", "oaci_psk.priv");
}

/* ---- AF_UNIX server socket with SO_PEERCRED / getpeereid ---- */

#define OA_MAX_CONNS   32
#define OA_CONN_BUF    65536

typedef struct {
  int fd;
  int64_t uid;
  int64_t pid;
  uint8_t in[OA_CONN_BUF];
  size_t in_n;
  uint8_t out[OA_CONN_BUF];
  size_t out_n;
  size_t out_sent;
} oa_conn_t;

static int g_listen_fd = -1;
static char g_listen_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static oa_conn_t g_conns[OA_MAX_CONNS];
static int g_conns_init = 0;
static int64_t g_last_conn = -1;

static void init_conns(void) {
  if (g_conns_init) return;
  g_conns_init = 1;
  for (int i = 0; i < OA_MAX_CONNS; i++) {
    g_conns[i].fd = -1;
    g_conns[i].uid = -1;
    g_conns[i].pid = -1;
  }
}

static void close_conn(int i) {
  if (i < 0 || i >= OA_MAX_CONNS) return;
  if (g_conns[i].fd >= 0) close(g_conns[i].fd);
  wipe_bytes(g_conns[i].in, sizeof g_conns[i].in);
  wipe_bytes(g_conns[i].out, sizeof g_conns[i].out);
  g_conns[i].fd = -1;
  g_conns[i].uid = -1;
  g_conns[i].pid = -1;
  g_conns[i].in_n = 0;
  g_conns[i].out_n = 0;
  g_conns[i].out_sent = 0;
}

static void read_peer_creds(int fd, int64_t *uid_out, int64_t *pid_out) {
  *uid_out = -1;
  *pid_out = -1;
#if defined(__linux__)
  struct ucred cred;
  socklen_t len = sizeof cred;
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) {
    *uid_out = (int64_t)cred.uid;
    *pid_out = (int64_t)cred.pid;
  }
#elif defined(__APPLE__)
  uid_t euid = 0;
  gid_t egid = 0;
  if (getpeereid(fd, &euid, &egid) == 0) {
    *uid_out = (int64_t)euid;
  }
  pid_t pid = -1;
  socklen_t plen = sizeof pid;
  if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) == 0) {
    *pid_out = (int64_t)pid;
  }
#endif
}

int64_t oa_unix_listen(coax_v_u8 sock_path, int64_t mode) {
  init_conns();
  if (g_listen_fd >= 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof addr);
  if (copy_cpath(sock_path, addr.sun_path, sizeof addr.sun_path) != 0) return -1;
  addr.sun_family = AF_UNIX;

  /* Only unlink a pre-existing stale Unix socket; never unlink regular files or symlinks. */
  struct stat st;
  if (lstat(addr.sun_path, &st) == 0) {
    if (!S_ISSOCK(st.st_mode)) return -2;
    if (unlink(addr.sun_path) != 0) return -1;
  }

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
    close(fd);
    return -1;
  }
  mode_t m = (mode > 0) ? (mode_t)(mode & 0777) : (mode_t)0660;
  if (chmod(addr.sun_path, m) != 0) {
    close(fd);
    unlink(addr.sun_path);
    return -1;
  }
  if (listen(fd, 32) != 0 || set_nonblock(fd) != 0) {
    close(fd);
    unlink(addr.sun_path);
    return -1;
  }

  g_listen_fd = fd;
  strncpy(g_listen_path, addr.sun_path, sizeof g_listen_path - 1);
  g_listen_path[sizeof g_listen_path - 1] = '\0';
  return 0;
}

static void flush_conn(int i) {
  while (g_conns[i].fd >= 0 && g_conns[i].out_sent < g_conns[i].out_n) {
    ssize_t n = write(g_conns[i].fd, g_conns[i].out + g_conns[i].out_sent,
                      g_conns[i].out_n - g_conns[i].out_sent);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      close_conn(i);
      return;
    }
    if (n == 0) {
      close_conn(i);
      return;
    }
    g_conns[i].out_sent += (size_t)n;
  }
  if (g_conns[i].fd >= 0 && g_conns[i].out_sent == g_conns[i].out_n) {
    g_conns[i].out_n = 0;
    g_conns[i].out_sent = 0;
  }
}

static int count_ready_lines(void) {
  int ready = 0;
  for (int i = 0; i < OA_MAX_CONNS; i++) {
    if (g_conns[i].fd < 0 || g_conns[i].in_n == 0) continue;
    if (memchr(g_conns[i].in, '\n', g_conns[i].in_n) != NULL) ready++;
  }
  return ready;
}

int64_t oa_unix_poll(int64_t timeout_ms) {
  init_conns();
  if (g_listen_fd < 0) return -1;
  int already = count_ready_lines();
  if (already > 0) timeout_ms = 0;

  struct pollfd pfds[OA_MAX_CONNS + 1];
  int map[OA_MAX_CONNS + 1];
  nfds_t nfds = 0;

  pfds[nfds].fd = g_listen_fd;
  pfds[nfds].events = POLLIN;
  pfds[nfds].revents = 0;
  map[nfds] = -1;
  nfds++;

  for (int i = 0; i < OA_MAX_CONNS; i++) {
    if (g_conns[i].fd < 0) continue;
    pfds[nfds].fd = g_conns[i].fd;
    pfds[nfds].events = POLLIN | ((g_conns[i].out_sent < g_conns[i].out_n) ? POLLOUT : 0);
    pfds[nfds].revents = 0;
    map[nfds] = i;
    nfds++;
  }

  int r = poll(pfds, nfds, timeout_ms < 0 ? -1 : (int)timeout_ms);
  if (r < 0) {
    if (errno == EINTR) return count_ready_lines();
    return -1;
  }

  /* Accept incoming connections */
  if (pfds[0].revents & POLLIN) {
    for (;;) {
      int cfd = accept(g_listen_fd, NULL, NULL);
      if (cfd < 0) break;
      (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
      if (set_nonblock(cfd) != 0) { close(cfd); continue; }
      int slot = -1;
      for (int i = 0; i < OA_MAX_CONNS; i++) {
        if (g_conns[i].fd < 0) { slot = i; break; }
      }
      if (slot < 0) { close(cfd); continue; }
      g_conns[slot].fd = cfd;
      g_conns[slot].in_n = 0;
      g_conns[slot].out_n = 0;
      g_conns[slot].out_sent = 0;
      read_peer_creds(cfd, &g_conns[slot].uid, &g_conns[slot].pid);
    }
  }

  /* Service active connections */
  for (nfds_t k = 1; k < nfds; k++) {
    int i = map[k];
    if (g_conns[i].fd < 0) continue;
    if (pfds[k].revents & POLLOUT) {
      flush_conn(i);
    }
    if (g_conns[i].fd < 0) continue;
    if (pfds[k].revents & (POLLIN | POLLHUP | POLLERR)) {
      for (;;) {
        if (g_conns[i].in_n >= sizeof g_conns[i].in) {
          close_conn(i); /* oversized line -> refuse & drop */
          break;
        }
        ssize_t n = read(g_conns[i].fd, g_conns[i].in + g_conns[i].in_n,
                         sizeof g_conns[i].in - g_conns[i].in_n);
        if (n < 0) {
          if (errno == EINTR) continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK) break;
          close_conn(i);
          break;
        }
        if (n == 0) {
          /* EOF: if no complete line waiting and no pending write, close now. */
          if (memchr(g_conns[i].in, '\n', g_conns[i].in_n) == NULL &&
              g_conns[i].out_sent == g_conns[i].out_n) {
            close_conn(i);
          }
          break;
        }
        g_conns[i].in_n += (size_t)n;
      }
    }
  }

  return count_ready_lines();
}

int64_t oa_unix_take_line(coax_v_u8 out_buf) {
  init_conns();
  g_last_conn = -1;
  if (!out_buf.data || out_buf.count <= 0) return -1;
  for (int i = 0; i < OA_MAX_CONNS; i++) {
    if (g_conns[i].fd < 0 || g_conns[i].in_n == 0) continue;
    uint8_t *nl = (uint8_t *)memchr(g_conns[i].in, '\n', g_conns[i].in_n);
    if (!nl) continue;
    size_t line_len = (size_t)(nl - g_conns[i].in);
    size_t copy_len = line_len;
    if (copy_len > 0 && g_conns[i].in[copy_len - 1] == '\r') copy_len--;
    if ((int64_t)copy_len > out_buf.count) {
      close_conn(i);
      return -1;
    }
    if (copy_len > 0) memcpy(out_buf.data, g_conns[i].in, copy_len);
    size_t consumed = line_len + 1;
    size_t rem = g_conns[i].in_n - consumed;
    if (rem > 0) memmove(g_conns[i].in, g_conns[i].in + consumed, rem);
    g_conns[i].in_n = rem;
    g_last_conn = i;
    return (int64_t)copy_len;
  }
  return -1;
}

int64_t oa_last_conn_id(void) {
  return g_last_conn;
}

int64_t oa_peer_uid(int64_t conn_id) {
  if (conn_id < 0 || conn_id >= OA_MAX_CONNS) return -1;
  return g_conns[conn_id].uid;
}

int64_t oa_peer_pid(int64_t conn_id) {
  if (conn_id < 0 || conn_id >= OA_MAX_CONNS) return -1;
  return g_conns[conn_id].pid;
}

int64_t oa_unix_send_line(int64_t conn_id, coax_v_u8 line) {
  if (conn_id < 0 || conn_id >= OA_MAX_CONNS) return -1;
  if (g_conns[conn_id].fd < 0) return -1;
  if (!line.data || line.count < 0) return -1;
  size_t need = (size_t)line.count + 1;
  if (g_conns[conn_id].out_n + need > sizeof g_conns[conn_id].out) {
    close_conn((int)conn_id);
    return -1;
  }
  if (line.count > 0) {
    memcpy(g_conns[conn_id].out + g_conns[conn_id].out_n, line.data, (size_t)line.count);
    g_conns[conn_id].out_n += (size_t)line.count;
  }
  g_conns[conn_id].out[g_conns[conn_id].out_n++] = '\n';
  flush_conn((int)conn_id);
  return 0;
}

int64_t oa_unix_close_server(void) {
  init_conns();
  for (int i = 0; i < OA_MAX_CONNS; i++) close_conn(i);
  if (g_listen_fd >= 0) {
    close(g_listen_fd);
    g_listen_fd = -1;
  }
  if (g_listen_path[0] != '\0') {
    struct stat st;
    if (lstat(g_listen_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
      (void)unlink(g_listen_path);
    }
    g_listen_path[0] = '\0';
  }
  return 0;
}

/* ---- AF_UNIX client exchange ---- */

int64_t oa_unix_exchange(coax_v_u8 sock_path, coax_v_u8 req_line,
                         coax_v_u8 out_reply, int64_t timeout_ms) {
  if (!req_line.data || req_line.count <= 0 || !out_reply.data || out_reply.count <= 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof addr);
  if (copy_cpath(sock_path, addr.sun_path, sizeof addr.sun_path) != 0) return -1;
  addr.sun_family = AF_UNIX;

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

  if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
    close(fd);
    return -2;
  }
  (void)set_nonblock(fd);

  /* Write request + '\n' with poll deadline */
  size_t total = (size_t)req_line.count + 1;
  size_t sent = 0;
  int64_t ms = timeout_ms > 0 ? timeout_ms : 5000;
  while (sent < total) {
    struct pollfd pfd = { fd, POLLOUT, 0 };
    int pr = poll(&pfd, 1, (int)ms);
    if (pr <= 0) { close(fd); return -3; }
    ssize_t n;
    if (sent < (size_t)req_line.count) {
      n = write(fd, req_line.data + sent, (size_t)req_line.count - sent);
    } else {
      char nl = '\n';
      n = write(fd, &nl, 1);
    }
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      close(fd);
      return -3;
    }
    if (n == 0) { close(fd); return -3; }
    sent += (size_t)n;
  }

  /* Read reply until '\n' */
  int64_t got = 0;
  for (;;) {
    struct pollfd pfd = { fd, POLLIN, 0 };
    int pr = poll(&pfd, 1, (int)ms);
    if (pr <= 0) { close(fd); return -4; }
    if (got >= out_reply.count) { close(fd); return -5; }
    ssize_t n = read(fd, out_reply.data + got, (size_t)(out_reply.count - got));
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      close(fd);
      return -4;
    }
    if (n == 0) break;
    got += (int64_t)n;
    uint8_t *nl = (uint8_t *)memchr(out_reply.data, '\n', (size_t)got);
    if (nl != NULL) {
      got = (int64_t)(nl - out_reply.data);
      if (got > 0 && out_reply.data[got - 1] == '\r') got--;
      break;
    }
  }
  close(fd);
  return got;
}
