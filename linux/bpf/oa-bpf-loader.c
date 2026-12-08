/* Firm reason: 6 (userspace libbpf loader, verifier harness, 28-thread sched_ext pacing benchmark, and BPF-LSM ringbuf audit reader) */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "oa_bpf_shared.h"

static volatile sig_atomic_t g_stop_signal = 0;

static void on_signal(int sig) {
  (void)sig;
  g_stop_signal = 1;
}

static void install_stop_signals(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; /* wake sleep/poll immediately on SIGTERM/SIGINT */
  (void)sigaction(SIGINT, &sa, NULL);
  (void)sigaction(SIGTERM, &sa, NULL);
}

static int libbpf_print_cb(enum libbpf_print_level level, const char *fmt, va_list args) {
  if (level == LIBBPF_DEBUG) {
    return 0;
  }
  return vfprintf(stderr, fmt, args);
}

static void bump_memlock_rlimit(void) {
  struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
  (void)setrlimit(RLIMIT_MEMLOCK, &rl);
}

static int read_sysfs_line(const char *path, char *buf, size_t sz) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return -errno;
  }
  ssize_t n = read(fd, buf, sz - 1);
  close(fd);
  if (n < 0) {
    return -errno;
  }
  buf[n] = '\0';
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
    buf[--n] = '\0';
  }
  return 0;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static pid_t current_tid(void) {
  return (pid_t)syscall(SYS_gettid);
}

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a;
  uint64_t y = *(const uint64_t *)b;
  if (x < y) return -1;
  if (x > y) return 1;
  return 0;
}

static const char *domain_str(uint32_t d) {
  switch (d) {
    case OA_LSM_DOMAIN_HOST_SESSION: return "host_session";
    case OA_LSM_DOMAIN_AGENT_HELPER: return "agent_helper";
    case OA_LSM_DOMAIN_PYLON_WORKER: return "pylon_worker";
    case OA_LSM_DOMAIN_RESTRICTED_SERVICE: return "restricted_service";
    case OA_LSM_DOMAIN_UNTRUSTED_APP: return "untrusted_app";
    case OA_LSM_DOMAIN_PSIONIC_CONF: return "psionic_conf";
    default: return "unknown";
  }
}

static const char *op_str(uint32_t op) {
  switch (op) {
    case OA_LSM_OP_FILE_OPEN: return "file_open";
    case OA_LSM_OP_BPRM_EXEC: return "bprm_check_security";
    case OA_LSM_OP_SOCKET_CONNECT: return "socket_connect";
    case OA_LSM_OP_PTRACE_ACCESS: return "ptrace_access_check";
    case OA_LSM_OP_PROC_MEM_OPEN: return "proc_mem_open";
    default: return "unknown";
  }
}

static const char *reason_str(uint32_t r) {
  switch (r) {
    case OA_LSM_REASON_ALLOW: return "allow";
    case OA_LSM_REASON_UNKNOWN_DOMAIN: return "unknown_domain";
    case OA_LSM_REASON_UNKNOWN_OP: return "unknown_op";
    case OA_LSM_REASON_SIGNER_CUSTODY: return "signer_custody";
    case OA_LSM_REASON_SSH_KEY_DENIED: return "ssh_key_denied";
    case OA_LSM_REASON_DOTENV_DENIED: return "dotenv_denied";
    case OA_LSM_REASON_SHADOW_DENIED: return "shadow_denied";
    case OA_LSM_REASON_WORKSPACE_DENIED: return "workspace_denied";
    case OA_LSM_REASON_EXEC_DENIED: return "exec_denied";
    case OA_LSM_REASON_SOCKET_DENIED: return "socket_denied";
    case OA_LSM_REASON_GRANT_REQUIRED: return "grant_required";
    case OA_LSM_REASON_POLICY_DENY: return "policy_deny";
    case OA_LSM_REASON_PTRACE_DENIED: return "ptrace_denied";
    case OA_LSM_REASON_PROC_MEM_DENIED: return "proc_mem_denied";
    default: return "unknown";
  }
}

/* ==================== sched_ext 28-thread 16.6 ms pacing benchmark ==================== */

struct bg_worker_ctx {
  int class_map_fd;
  atomic_int *ready_count;
  atomic_int *stop_flag;
  atomic_uint_fast64_t *total_iters;
  uint32_t worker_id;
};

static void *bg_burn_thread(void *arg) {
  struct bg_worker_ctx *ctx = (struct bg_worker_ctx *)arg;
  uint32_t tid = (uint32_t)current_tid();
  uint32_t cls = OA_SCX_CLASS_BACKGROUND;
  (void)bpf_map_update_elem(ctx->class_map_fd, &tid, &cls, BPF_ANY);
  atomic_fetch_add(ctx->ready_count, 1);

  uint64_t acc = 0x9e3779b97f4a7c15ULL ^ (uint64_t)ctx->worker_id;
  uint64_t iters = 0;
  while (!atomic_load_explicit(ctx->stop_flag, memory_order_relaxed)) {
    for (int i = 0; i < 4096; i++) {
      acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL;
      acc ^= (acc >> 17);
    }
    iters++;
  }
  /* Prevent optimizer from removing burn loop. */
  if (acc == 0xdeadbeefcafebabeULL) {
    fprintf(stderr, "burn_sentinel=%llu\n", (unsigned long long)acc);
  }
  atomic_fetch_add(ctx->total_iters, iters);
  (void)bpf_map_delete_elem(ctx->class_map_fd, &tid);
  return NULL;
}

struct compositor_ctx {
  int class_map_fd;
  int frames;
  uint64_t *wake_lat_ns;
  uint64_t *frame_total_ns;
  int dropped_frames;
  uint64_t max_wake_ns;
  uint64_t max_frame_ns;
};

static void *compositor_thread(void *arg) {
  struct compositor_ctx *ctx = (struct compositor_ctx *)arg;
  uint32_t tid = (uint32_t)current_tid();
  uint32_t cls = OA_SCX_CLASS_COMPOSITOR;
  (void)bpf_map_update_elem(ctx->class_map_fd, &tid, &cls, BPF_ANY);

  const uint64_t period_ns = OA_SCX_FRAME_DEADLINE_NS; /* 16.6 ms = 60 Hz */
  uint64_t base_ns = mono_ns() + period_ns;
  uint64_t work_sink = 0x123456789abcdef0ULL;

  for (int f = 0; f < ctx->frames; f++) {
    uint64_t target_ns = base_ns + (uint64_t)f * period_ns;
    struct timespec ts;
    ts.tv_sec = (time_t)(target_ns / 1000000000ULL);
    ts.tv_nsec = (long)(target_ns % 1000000000ULL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }

    uint64_t wake_ns = mono_ns();
    uint64_t wake_lat = (wake_ns > target_ns) ? (wake_ns - target_ns) : 0ULL;

    /* Deterministic ~1.5 ms frame composite/raster work under 28-thread saturation. */
    uint64_t work_deadline = wake_ns + 1500000ULL;
    while (mono_ns() < work_deadline) {
      for (int i = 0; i < 512; i++) {
        work_sink = (work_sink * 2862933555777941757ULL) + 3037000493ULL;
      }
    }

    uint64_t done_ns = mono_ns();
    uint64_t frame_total = (done_ns > target_ns) ? (done_ns - target_ns) : 0ULL;

    ctx->wake_lat_ns[f] = wake_lat;
    ctx->frame_total_ns[f] = frame_total;
    if (wake_lat > ctx->max_wake_ns) ctx->max_wake_ns = wake_lat;
    if (frame_total > ctx->max_frame_ns) ctx->max_frame_ns = frame_total;
    if (frame_total > period_ns) ctx->dropped_frames++;
  }

  if (work_sink == 0xfeedfaceULL) {
    fprintf(stderr, "comp_sentinel=%llu\n", (unsigned long long)work_sink);
  }
  (void)bpf_map_delete_elem(ctx->class_map_fd, &tid);
  return NULL;
}

static int run_sched_ext(const char *obj_path, bool bench_mode, int nthreads, int frames) {
  struct bpf_object *obj = bpf_object__open_file(obj_path, NULL);
  if (libbpf_get_error(obj)) {
    fprintf(stderr, "FAIL: bpf_object__open_file(%s): %ld\n", obj_path, libbpf_get_error(obj));
    return 1;
  }

  int err = bpf_object__load(obj);
  if (err) {
    fprintf(stderr, "FAIL: bpf_object__load(%s) rejected by kernel BPF verifier: %d (%s)\n",
            obj_path, err, strerror(-err));
    bpf_object__close(obj);
    return 1;
  }
  printf("VERIFIER_OK sched_ext obj=%s\n", obj_path);

  struct bpf_map *ops_map = bpf_object__find_map_by_name(obj, "oa_sched_ext_ops");
  struct bpf_map *class_map = bpf_object__find_map_by_name(obj, "task_class_map");
  struct bpf_map *stats_map = bpf_object__find_map_by_name(obj, "scx_stats_map");
  if (!ops_map || !class_map || !stats_map) {
    fprintf(stderr, "FAIL: missing expected sched_ext maps\n");
    bpf_object__close(obj);
    return 1;
  }

  struct bpf_link *link = bpf_map__attach_struct_ops(ops_map);
  if (libbpf_get_error(link)) {
    fprintf(stderr, "FAIL: bpf_map__attach_struct_ops: %ld\n", libbpf_get_error(link));
    bpf_object__close(obj);
    return 1;
  }

  char state[64] = {0};
  char ops_name[128] = {0};
  if (read_sysfs_line("/sys/kernel/sched_ext/state", state, sizeof(state)) != 0 ||
      read_sysfs_line("/sys/kernel/sched_ext/root/ops", ops_name, sizeof(ops_name)) != 0) {
    fprintf(stderr, "FAIL: unable to read /sys/kernel/sched_ext/{state,root/ops}\n");
    bpf_link__destroy(link);
    bpf_object__close(obj);
    return 1;
  }
  printf("SCHED_EXT_ATTACHED state=%s ops=%s\n", state, ops_name);
  if (strcmp(state, "enabled") != 0 || strcmp(ops_name, "oa_sched_ext") != 0) {
    fprintf(stderr, "FAIL: expected state=enabled ops=oa_sched_ext, got state=%s ops=%s\n", state, ops_name);
    bpf_link__destroy(link);
    bpf_object__close(obj);
    return 1;
  }

  int rc = 0;
  if (!bench_mode) {
    install_stop_signals();
    printf("oa-sched-ext active; holding struct_ops link until SIGTERM/SIGINT...\n");
    fflush(stdout);
    while (!g_stop_signal) {
      usleep(200000);
    }
  } else {
    if (nthreads <= 0) {
      long cpus = sysconf(_SC_NPROCESSORS_ONLN);
      nthreads = cpus > 0 ? (int)cpus : 4;
    }
    if (frames <= 0) {
      frames = 120;
    }
    int class_fd = bpf_map__fd(class_map);
    atomic_int ready_count = 0;
    atomic_int stop_flag = 0;
    atomic_uint_fast64_t total_iters = 0;

    pthread_t *workers = calloc((size_t)nthreads, sizeof(pthread_t));
    struct bg_worker_ctx *wctxs = calloc((size_t)nthreads, sizeof(struct bg_worker_ctx));
    uint64_t *wake_lats = calloc((size_t)frames, sizeof(uint64_t));
    uint64_t *frame_totals = calloc((size_t)frames, sizeof(uint64_t));
    if (!workers || !wctxs || !wake_lats || !frame_totals) {
      fprintf(stderr, "FAIL: OOM allocating benchmark buffers\n");
      rc = 1;
      goto out_detach;
    }

    for (int i = 0; i < nthreads; i++) {
      wctxs[i].class_map_fd = class_fd;
      wctxs[i].ready_count = &ready_count;
      wctxs[i].stop_flag = &stop_flag;
      wctxs[i].total_iters = &total_iters;
      wctxs[i].worker_id = (uint32_t)i;
      if (pthread_create(&workers[i], NULL, bg_burn_thread, &wctxs[i]) != 0) {
        fprintf(stderr, "FAIL: pthread_create bg worker %d\n", i);
        atomic_store(&stop_flag, 1);
        for (int j = 0; j < i; j++) pthread_join(workers[j], NULL);
        rc = 1;
        goto out_free;
      }
    }

    /* Wait until all N background threads are actively burning CPU. */
    uint64_t wait_start = mono_ns();
    while (atomic_load(&ready_count) < nthreads) {
      if (mono_ns() - wait_start > 5000000000ULL) {
        fprintf(stderr, "FAIL: background threads did not become ready within 5s\n");
        atomic_store(&stop_flag, 1);
        for (int i = 0; i < nthreads; i++) pthread_join(workers[i], NULL);
        rc = 1;
        goto out_free;
      }
      usleep(1000);
    }
    /* Let all N threads saturate the CPUs for 100 ms before starting compositor measurement. */
    usleep(100000);

    struct compositor_ctx cctx = {
      .class_map_fd = class_fd,
      .frames = frames,
      .wake_lat_ns = wake_lats,
      .frame_total_ns = frame_totals,
      .dropped_frames = 0,
      .max_wake_ns = 0,
      .max_frame_ns = 0,
    };
    pthread_t comp_th;
    if (pthread_create(&comp_th, NULL, compositor_thread, &cctx) != 0) {
      fprintf(stderr, "FAIL: pthread_create compositor\n");
      atomic_store(&stop_flag, 1);
      for (int i = 0; i < nthreads; i++) pthread_join(workers[i], NULL);
      rc = 1;
      goto out_free;
    }
    pthread_join(comp_th, NULL);

    atomic_store(&stop_flag, 1);
    for (int i = 0; i < nthreads; i++) {
      pthread_join(workers[i], NULL);
    }

    qsort(wake_lats, (size_t)frames, sizeof(uint64_t), cmp_u64);
    qsort(frame_totals, (size_t)frames, sizeof(uint64_t), cmp_u64);
    uint64_t wake_p50 = wake_lats[frames / 2];
    uint64_t wake_p95 = wake_lats[(frames * 95) / 100];
    uint64_t wake_p99 = wake_lats[(frames * 99) / 100];
    uint64_t frame_p50 = frame_totals[frames / 2];
    uint64_t frame_p95 = frame_totals[(frames * 95) / 100];
    uint64_t frame_p99 = frame_totals[(frames * 99) / 100];

    struct oa_scx_stats st = {0};
    uint32_t k0 = 0;
    (void)bpf_map_lookup_elem(bpf_map__fd(stats_map), &k0, &st);

    uint64_t bg_iters = (uint64_t)atomic_load(&total_iters);
    printf("SCHED_EXT_BENCH threads=%d frames=%d dropped_frames=%d bg_iters=%llu "
           "wake_p50_us=%.1f wake_p95_us=%.1f wake_p99_us=%.1f wake_max_us=%.1f "
           "frame_p50_ms=%.3f frame_p95_ms=%.3f frame_p99_ms=%.3f frame_max_ms=%.3f\n",
           nthreads, frames, cctx.dropped_frames, (unsigned long long)bg_iters,
           (double)wake_p50 / 1000.0, (double)wake_p95 / 1000.0,
           (double)wake_p99 / 1000.0, (double)cctx.max_wake_ns / 1000.0,
           (double)frame_p50 / 1e6, (double)frame_p95 / 1e6,
           (double)frame_p99 / 1e6, (double)cctx.max_frame_ns / 1e6);
    printf("SCHED_EXT_STATS select=%llu enqueue=%llu dispatch=%llu direct_local=%llu "
           "preempt_kicks=%llu throttled_bg=%llu dispatches=[comp=%llu,inter=%llu,infer=%llu,bg=%llu]\n",
           (unsigned long long)st.select_calls,
           (unsigned long long)st.enqueue_calls,
           (unsigned long long)st.dispatch_calls,
           (unsigned long long)st.direct_local,
           (unsigned long long)st.preempt_kicks,
           (unsigned long long)st.throttled_bg,
           (unsigned long long)st.class_dispatches[0],
           (unsigned long long)st.class_dispatches[1],
           (unsigned long long)st.class_dispatches[2],
           (unsigned long long)st.class_dispatches[3]);

    if (cctx.dropped_frames != 0 || cctx.max_frame_ns > OA_SCX_FRAME_DEADLINE_NS) {
      fprintf(stderr, "FAIL: frame pacing violated 16.6ms deadline (dropped=%d max_ms=%.3f)\n",
              cctx.dropped_frames, (double)cctx.max_frame_ns / 1e6);
      rc = 1;
    }
    if (bg_iters == 0 || st.select_calls == 0 || st.enqueue_calls == 0 || st.dispatch_calls == 0) {
      fprintf(stderr, "FAIL: scheduler counters/burn iterations unexpectedly zero\n");
      rc = 1;
    }

  out_free:
    free(workers);
    free(wctxs);
    free(wake_lats);
    free(frame_totals);
  }

out_detach:
  bpf_link__destroy(link);
  /* Wait briefly for sched_ext async unregister to settle back to disabled (EEVDF). */
  for (int i = 0; i < 50; i++) {
    if (read_sysfs_line("/sys/kernel/sched_ext/state", state, sizeof(state)) == 0 &&
        strcmp(state, "disabled") == 0) {
      break;
    }
    usleep(20000);
  }
  struct oa_scx_stats st_after = {0};
  uint32_t k0 = 0;
  (void)bpf_map_lookup_elem(bpf_map__fd(stats_map), &k0, &st_after);
  printf("SCHED_EXT_DETACHED state=%s exit_kind=%u fallback_to_eevdf=%u\n",
         state, st_after.exit_kind, st_after.fallback_to_eevdf);
  if (strcmp(state, "disabled") != 0) {
    fprintf(stderr, "FAIL: sched_ext did not return to disabled after detach (state=%s)\n", state);
    rc = 1;
  }
  bpf_object__close(obj);
  return rc;
}

/* ==================== BPF-LSM policy load & ringbuf verification ==================== */

struct lsm_ring_summary {
  int total_events;
  int seen_signer_deny;
  int seen_dotenv_deny;
  int seen_socket_deny;
  int seen_exec_deny;
};

static int on_lsm_denial(void *ctx, void *data, size_t data_sz) {
  struct lsm_ring_summary *sum = (struct lsm_ring_summary *)ctx;
  if (data_sz < sizeof(struct oa_lsm_denial_event)) {
    return 0;
  }
  const struct oa_lsm_denial_event *ev = (const struct oa_lsm_denial_event *)data;
  sum->total_events++;
  if (ev->domain == OA_LSM_DOMAIN_AGENT_HELPER && ev->op == OA_LSM_OP_FILE_OPEN &&
      ev->reason == OA_LSM_REASON_SIGNER_CUSTODY && ev->rc == -1 &&
      strcmp(ev->path, "/tmp/oa-protected-signer-key") == 0) {
    sum->seen_signer_deny++;
  }
  if (ev->domain == OA_LSM_DOMAIN_AGENT_HELPER && ev->op == OA_LSM_OP_FILE_OPEN &&
      ev->reason == OA_LSM_REASON_DOTENV_DENIED && ev->rc == -1 &&
      strcmp(ev->path, "/tmp/oa-workspace/.env") == 0) {
    sum->seen_dotenv_deny++;
  }
  if (ev->domain == OA_LSM_DOMAIN_AGENT_HELPER && ev->op == OA_LSM_OP_SOCKET_CONNECT &&
      ev->reason == OA_LSM_REASON_SOCKET_DENIED && ev->rc == -1 && ev->port == 443) {
    sum->seen_socket_deny++;
  }
  if (ev->domain == OA_LSM_DOMAIN_AGENT_HELPER && ev->op == OA_LSM_OP_BPRM_EXEC &&
      ev->reason == OA_LSM_REASON_EXEC_DENIED && ev->rc == -1 &&
      strcmp(ev->path, "/tmp/oa-untrusted-exec.sh") == 0) {
    sum->seen_exec_deny++;
  }
  printf("LSM_DENIAL pid=%u tgid=%u uid=%u domain=%u(%s) op=%u(%s) path_class=%u "
         "reason=%u(%s) rc=%d port=%u path=%s\n",
         ev->pid, ev->tgid, ev->uid,
         ev->domain, domain_str(ev->domain),
         ev->op, op_str(ev->op),
         ev->path_class,
         ev->reason, reason_str(ev->reason),
         ev->rc, ev->port, ev->path);
  fflush(stdout);
  return 0;
}

static int load_policy_file_into_map(const char *policy_path, int grants_map_fd) {
  FILE *fp = fopen(policy_path, "r");
  if (!fp) {
    fprintf(stderr, "FAIL: fopen(%s): %s\n", policy_path, strerror(errno));
    return -1;
  }
  char line[256];
  int loaded = 0;
  while (fgets(line, sizeof(line), fp)) {
    unsigned int dom = 0;
    unsigned int mask = 0;
    char name[64] = {0};
    if (sscanf(line, "domain %u %63s %u", &dom, name, &mask) == 3) {
      if (bpf_map_update_elem(grants_map_fd, &dom, &mask, BPF_ANY) != 0) {
        fprintf(stderr, "FAIL: bpf_map_update_elem domain=%u: %s\n", dom, strerror(errno));
        fclose(fp);
        return -1;
      }
      printf("LSM_POLICY_LOADED domain=%u(%s) grant_mask=%u\n", dom, name, mask);
      loaded++;
    }
  }
  fclose(fp);
  if (loaded < 5) {
    fprintf(stderr, "FAIL: expected 5 domain rows in %s, loaded %d\n", policy_path, loaded);
    return -1;
  }
  return 0;
}

static int write_text_file(const char *path, const char *content, mode_t mode) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0) return -1;
  size_t n = strlen(content);
  ssize_t w = write(fd, content, n);
  (void)fchmod(fd, mode);
  close(fd);
  return (w == (ssize_t)n) ? 0 : -1;
}

struct lsm_child_report {
  int signer_rc;
  int signer_errno;
  int dotenv_rc;
  int dotenv_errno;
  int allowed_ok;
  int connect_rc;
  int connect_errno;
  int exec_rc;
  int exec_errno;
};

static int run_lsm(const char *obj_path, const char *policy_path, bool verify_mode) {
  struct bpf_object *obj = bpf_object__open_file(obj_path, NULL);
  if (libbpf_get_error(obj)) {
    fprintf(stderr, "FAIL: bpf_object__open_file(%s): %ld\n", obj_path, libbpf_get_error(obj));
    return 1;
  }

  int err = bpf_object__load(obj);
  if (err) {
    fprintf(stderr, "FAIL: bpf_object__load(%s) rejected by kernel BPF verifier: %d (%s)\n",
            obj_path, err, strerror(-err));
    bpf_object__close(obj);
    return 1;
  }
  printf("VERIFIER_OK lsm obj=%s\n", obj_path);

  struct bpf_map *tgid_map = bpf_object__find_map_by_name(obj, "tgid_domain_map");
  struct bpf_map *grants_map = bpf_object__find_map_by_name(obj, "domain_grants_map");
  struct bpf_map *rb_map = bpf_object__find_map_by_name(obj, "lsm_denials");
  struct bpf_map *stats_map = bpf_object__find_map_by_name(obj, "lsm_stats_map");
  if (!tgid_map || !grants_map || !rb_map || !stats_map) {
    fprintf(stderr, "FAIL: missing expected LSM maps\n");
    bpf_object__close(obj);
    return 1;
  }

  if (policy_path && *policy_path) {
    if (load_policy_file_into_map(policy_path, bpf_map__fd(grants_map)) != 0) {
      bpf_object__close(obj);
      return 1;
    }
  } else {
    /* Try sibling lsm-policy.kv beside obj_path; otherwise seed safe default domain grants. */
    char sibling[512];
    const char *slash = strrchr(obj_path, '/');
    int loaded_sibling = 0;
    if (slash && (size_t)(slash - obj_path) + 16 < sizeof(sibling)) {
      size_t dlen = (size_t)(slash - obj_path);
      memcpy(sibling, obj_path, dlen);
      snprintf(sibling + dlen, sizeof(sibling) - dlen, "/lsm-policy.kv");
      if (access(sibling, R_OK) == 0 &&
          load_policy_file_into_map(sibling, bpf_map__fd(grants_map)) == 0) {
        loaded_sibling = 1;
      }
    }
    if (!loaded_sibling) {
      /* Default fail-closed domain grant masks matching linux/bpf/gen_lsm_policy.coax (workstation). */
      const uint32_t defaults[5][2] = {
        { OA_LSM_DOMAIN_HOST_SESSION, 511u },
        { OA_LSM_DOMAIN_AGENT_HELPER, 479u },
        { OA_LSM_DOMAIN_PYLON_WORKER, 324u },
        { OA_LSM_DOMAIN_RESTRICTED_SERVICE, 341u },
        { OA_LSM_DOMAIN_UNTRUSTED_APP, 324u },
      };
      int gfd = bpf_map__fd(grants_map);
      for (int i = 0; i < 5; i++) {
        uint32_t dom = defaults[i][0];
        uint32_t mask = defaults[i][1];
        (void)bpf_map_update_elem(gfd, &dom, &mask, BPF_ANY);
      }
      printf("LSM_POLICY_LOADED defaults=5\n");
    }
  }

  const char *prog_names[3] = {
    "oa_lsm_file_open",
    "oa_lsm_bprm_check",
    "oa_lsm_socket_connect",
  };
  struct bpf_link *links[3] = { NULL, NULL, NULL };
  for (int i = 0; i < 3; i++) {
    struct bpf_program *prog = bpf_object__find_program_by_name(obj, prog_names[i]);
    if (!prog) {
      fprintf(stderr, "FAIL: missing LSM program %s\n", prog_names[i]);
      goto fail_links;
    }
    links[i] = bpf_program__attach_lsm(prog);
    if (libbpf_get_error(links[i])) {
      fprintf(stderr, "FAIL: bpf_program__attach_lsm(%s): %ld\n",
              prog_names[i], libbpf_get_error(links[i]));
      links[i] = NULL;
      goto fail_links;
    }
    printf("LSM_ATTACHED prog=%s\n", prog_names[i]);
  }

  struct lsm_ring_summary summary = {0};
  struct ring_buffer *rb = ring_buffer__new(bpf_map__fd(rb_map), on_lsm_denial, &summary, NULL);
  if (!rb) {
    fprintf(stderr, "FAIL: ring_buffer__new failed\n");
    goto fail_links;
  }

  int rc = 0;
  if (!verify_mode) {
    install_stop_signals();
    printf("oa-lsm active; streaming denial ringbuf until SIGTERM/SIGINT...\n");
    fflush(stdout);
    while (!g_stop_signal) {
      int pr = ring_buffer__poll(rb, 250);
      if (pr < 0 && pr != -EINTR) {
        fprintf(stderr, "oa-lsm: ring_buffer__poll error %d\n", pr);
        rc = 1;
        break;
      }
    }
    printf("LSM_DETACHING\n");
    fflush(stdout);
  } else {
    (void)mkdir("/tmp/oa-workspace", 0755);
    if (write_text_file("/tmp/oa-protected-signer-key", "SEALED_NOSTR_KEY_MATERIAL\n", 0644) != 0 ||
        write_text_file("/tmp/oa-workspace/allowed.txt", "WORKSPACE_OK\n", 0644) != 0 ||
        write_text_file("/tmp/oa-workspace/.env", "API_SECRET=do_not_read\n", 0644) != 0 ||
        write_text_file("/tmp/oa-untrusted-exec.sh", "#!/bin/sh\necho SHOULD_NOT_RUN\n", 0755) != 0) {
      fprintf(stderr, "FAIL: creating LSM fixture files in /tmp failed: %s\n", strerror(errno));
      rc = 1;
      goto out_rb;
    }

    int go_pipe[2], res_pipe[2];
    if (pipe(go_pipe) != 0 || pipe(res_pipe) != 0) {
      fprintf(stderr, "FAIL: pipe failed\n");
      rc = 1;
      goto out_rb;
    }

    pid_t child = fork();
    if (child < 0) {
      fprintf(stderr, "FAIL: fork failed\n");
      rc = 1;
      goto out_rb;
    }

    if (child == 0) {
      close(go_pipe[1]);
      close(res_pipe[0]);
      char tok = 0;
      if (read(go_pipe[0], &tok, 1) != 1) {
        _exit(2);
      }
      close(go_pipe[0]);

      struct lsm_child_report rep = {0};

      /* 1. Restricted open of /tmp/oa-protected-signer-key -> MUST return -1, errno=EPERM (1). */
      errno = 0;
      int fd1 = open("/tmp/oa-protected-signer-key", O_RDONLY);
      rep.signer_rc = fd1;
      rep.signer_errno = errno;
      if (fd1 >= 0) close(fd1);

      /* 2. Restricted open of /tmp/oa-workspace/.env -> MUST return -1, errno=EPERM (1). */
      errno = 0;
      int fd2 = open("/tmp/oa-workspace/.env", O_RDONLY);
      rep.dotenv_rc = fd2;
      rep.dotenv_errno = errno;
      if (fd2 >= 0) close(fd2);

      /* 3. Allowed open of /tmp/oa-workspace/allowed.txt -> MUST succeed (fd >= 0) and read content. */
      errno = 0;
      int fd3 = open("/tmp/oa-workspace/allowed.txt", O_RDONLY);
      if (fd3 >= 0) {
        char buf[32] = {0};
        ssize_t n = read(fd3, buf, sizeof(buf) - 1);
        close(fd3);
        if (n > 0 && strncmp(buf, "WORKSPACE_OK", 12) == 0) {
          rep.allowed_ok = 1;
        }
      }

      /* 4. Restricted external TCP connect (198.51.100.1:443) -> MUST return -1, errno=EPERM (1). */
      int sfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
      if (sfd >= 0) {
        struct sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons(443);
        (void)inet_pton(AF_INET, "198.51.100.1", &sin.sin_addr);
        errno = 0;
        rep.connect_rc = connect(sfd, (struct sockaddr *)&sin, sizeof(sin));
        rep.connect_errno = errno;
        close(sfd);
      } else {
        rep.connect_rc = -2;
        rep.connect_errno = errno;
      }

      /* 5. Restricted exec from /tmp -> MUST fail with -1, errno=EPERM (1) and return here! */
      char *argv_exec[] = { "/tmp/oa-untrusted-exec.sh", NULL };
      char *envp_exec[] = { NULL };
      errno = 0;
      rep.exec_rc = execve("/tmp/oa-untrusted-exec.sh", argv_exec, envp_exec);
      rep.exec_errno = errno;

      (void)write(res_pipe[1], &rep, sizeof(rep));
      close(res_pipe[1]);
      _exit(0);
    }

    close(go_pipe[0]);
    close(res_pipe[1]);

    uint32_t child_tgid = (uint32_t)child;
    uint32_t dom = OA_LSM_DOMAIN_AGENT_HELPER;
    if (bpf_map_update_elem(bpf_map__fd(tgid_map), &child_tgid, &dom, BPF_ANY) != 0) {
      fprintf(stderr, "FAIL: enrolling child tgid=%u into tgid_domain_map: %s\n",
              child_tgid, strerror(errno));
      kill(child, SIGKILL);
      waitpid(child, NULL, 0);
      rc = 1;
      goto out_rb;
    }
    printf("LSM_ENROLLED tgid=%u domain=%u(%s)\n", child_tgid, dom, domain_str(dom));

    char tok = 'G';
    (void)write(go_pipe[1], &tok, 1);
    close(go_pipe[1]);

    struct lsm_child_report rep = {0};
    ssize_t rn = read(res_pipe[0], &rep, sizeof(rep));
    close(res_pipe[0]);

    int status = 0;
    waitpid(child, &status, 0);
    (void)bpf_map_delete_elem(bpf_map__fd(tgid_map), &child_tgid);

    /* Drain ringbuf events emitted by the kernel LSM hooks. */
    for (int i = 0; i < 10; i++) {
      (void)ring_buffer__poll(rb, 25);
    }

    struct oa_lsm_stats lst = {0};
    uint32_t k0 = 0;
    (void)bpf_map_lookup_elem(bpf_map__fd(stats_map), &k0, &lst);

    printf("LSM_VERIFY_RESULT read=%zd signer=(rc=%d,errno=%d) dotenv=(rc=%d,errno=%d) "
           "workspace_allowed=%d connect=(rc=%d,errno=%d) exec=(rc=%d,errno=%d) "
           "ringbuf_events=%d stats=(open=%llu/%llu,bprm=%llu/%llu,conn=%llu/%llu)\n",
           rn, rep.signer_rc, rep.signer_errno,
           rep.dotenv_rc, rep.dotenv_errno,
           rep.allowed_ok,
           rep.connect_rc, rep.connect_errno,
           rep.exec_rc, rep.exec_errno,
           summary.total_events,
           (unsigned long long)lst.file_open_denies, (unsigned long long)lst.file_open_checks,
           (unsigned long long)lst.bprm_denies, (unsigned long long)lst.bprm_checks,
           (unsigned long long)lst.connect_denies, (unsigned long long)lst.connect_checks);

    if (rn != (ssize_t)sizeof(rep)) {
      fprintf(stderr, "FAIL: short read from LSM test child (%zd)\n", rn);
      rc = 1;
    }
    if (rep.signer_rc != -1 || rep.signer_errno != EPERM) {
      fprintf(stderr, "FAIL: signer open expected rc=-1 errno=EPERM(1), got rc=%d errno=%d\n",
              rep.signer_rc, rep.signer_errno);
      rc = 1;
    }
    if (rep.dotenv_rc != -1 || rep.dotenv_errno != EPERM) {
      fprintf(stderr, "FAIL: .env open expected rc=-1 errno=EPERM(1), got rc=%d errno=%d\n",
              rep.dotenv_rc, rep.dotenv_errno);
      rc = 1;
    }
    if (rep.allowed_ok != 1) {
      fprintf(stderr, "FAIL: allowed workspace file did not open/read cleanly\n");
      rc = 1;
    }
    if (rep.connect_rc != -1 || rep.connect_errno != EPERM) {
      fprintf(stderr, "FAIL: external socket_connect expected rc=-1 errno=EPERM(1), got rc=%d errno=%d\n",
              rep.connect_rc, rep.connect_errno);
      rc = 1;
    }
    if (rep.exec_rc != -1 || rep.exec_errno != EPERM) {
      fprintf(stderr, "FAIL: /tmp bprm exec expected rc=-1 errno=EPERM(1), got rc=%d errno=%d\n",
              rep.exec_rc, rep.exec_errno);
      rc = 1;
    }
    if (summary.seen_signer_deny < 1 || summary.seen_dotenv_deny < 1 ||
        summary.seen_socket_deny < 1 || summary.seen_exec_deny < 1) {
      fprintf(stderr, "FAIL: missing expected ringbuf denial events (signer=%d dotenv=%d sock=%d exec=%d)\n",
              summary.seen_signer_deny, summary.seen_dotenv_deny,
              summary.seen_socket_deny, summary.seen_exec_deny);
      rc = 1;
    }
  }

out_rb:
  ring_buffer__free(rb);
  for (int i = 0; i < 3; i++) {
    if (links[i]) bpf_link__destroy(links[i]);
  }
  bpf_object__close(obj);
  return rc;

fail_links:
  for (int i = 0; i < 3; i++) {
    if (links[i]) bpf_link__destroy(links[i]);
  }
  bpf_object__close(obj);
  return 1;
}

static int run_vm_init(void) {
  (void)mount("proc", "/proc", "proc", 0, NULL);
  (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
  (void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
  (void)mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
  (void)mount("bpf", "/sys/fs/bpf", "bpf", 0, NULL);
  (void)mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
  (void)mount("securityfs", "/sys/kernel/security", "securityfs", 0, NULL);

  printf("=== OA_M6_BPF_VM_BOOT ===\n");
  struct utsname uts;
  if (uname(&uts) == 0) {
    printf("KERNEL=%s %s %s %s\n", uts.sysname, uts.release, uts.version, uts.machine);
  }
  long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
  printf("ONLINE_CPUS=%ld\n", ncpus);

  char lsm_buf[256] = "unavailable";
  char scx_buf[64] = "unavailable";
  (void)read_sysfs_line("/sys/kernel/security/lsm", lsm_buf, sizeof(lsm_buf));
  (void)read_sysfs_line("/sys/kernel/sched_ext/state", scx_buf, sizeof(scx_buf));
  printf("ACTIVE_LSM=%s\n", lsm_buf);
  printf("INITIAL_SCX_STATE=%s\n", scx_buf);
  fflush(stdout);

  int fail = 0;
  printf("=== [VM 1/2] Real Linux BPF Verifier + Attach + %ld-Thread 16.6ms Compositor Pacing (oa_sched_ext.bpf.o) ===\n", ncpus);
  fflush(stdout);
  if (run_sched_ext("/opt/oa-bpf/oa_sched_ext.bpf.o", true, (int)ncpus, 120) != 0) {
    printf("OA_M6_BPF_SCHED_EXT_FAIL\n");
    fail = 1;
  }
  fflush(stdout);

  printf("=== [VM 2/2] Real Linux BPF Verifier + Attach + -EPERM Enforcement & Ringbuf Audit (oa_lsm.bpf.o) ===\n");
  fflush(stdout);
  if (run_lsm("/opt/oa-bpf/oa_lsm.bpf.o", "/opt/oa-bpf/lsm-policy.kv", true) != 0) {
    printf("OA_M6_BPF_LSM_FAIL\n");
    fail = 1;
  }

  if (fail == 0) {
    printf("OA_M6_BPF_VM_PASS\n");
  } else {
    printf("OA_M6_BPF_VM_FAIL\n");
  }
  fflush(stdout);
  fflush(stderr);
  sync();
  reboot(RB_POWER_OFF);
  return fail;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "Usage:\n"
          "  %s vm-init\n"
          "  %s verify-sched-ext <oa_sched_ext.bpf.o> [--threads N] [--frames F]\n"
          "  %s attach-sched-ext <oa_sched_ext.bpf.o>\n"
          "  %s --serve-sched-ext <oa_sched_ext.bpf.o>\n"
          "  %s verify-lsm <oa_lsm.bpf.o> --policy <lsm-policy.kv>\n"
          "  %s attach-lsm <oa_lsm.bpf.o> [--policy <lsm-policy.kv>]\n"
          "  %s --serve-lsm <oa_lsm.bpf.o> [--policy <lsm-policy.kv>]\n",
          argv0, argv0, argv0, argv0, argv0, argv0, argv0);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  setvbuf(stderr, NULL, _IOLBF, 0);

  if (argc >= 2 && strcmp(argv[1], "vm-init") == 0) {
    libbpf_set_print(libbpf_print_cb);
    bump_memlock_rlimit();
    return run_vm_init();
  }
  if (argc < 3) {
    usage(argv[0]);
    return 2;
  }
  libbpf_set_print(libbpf_print_cb);
  bump_memlock_rlimit();

  const char *cmd = argv[1];
  const char *obj_path = argv[2];

  if (strcmp(cmd, "verify-sched-ext") == 0 ||
      strcmp(cmd, "attach-sched-ext") == 0 ||
      strcmp(cmd, "--serve-sched-ext") == 0) {
    int nthreads = 0;
    int frames = 120;
    bool bench = (strcmp(cmd, "verify-sched-ext") == 0);
    for (int i = 3; i < argc; i++) {
      if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
        nthreads = atoi(argv[++i]);
      } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
        frames = atoi(argv[++i]);
      } else if (strcmp(argv[i], "--attach-daemon") == 0) {
        bench = false;
      }
    }
    return run_sched_ext(obj_path, bench, nthreads, frames);
  }

  if (strcmp(cmd, "verify-lsm") == 0 ||
      strcmp(cmd, "attach-lsm") == 0 ||
      strcmp(cmd, "--serve-lsm") == 0) {
    const char *policy_path = NULL;
    bool verify = (strcmp(cmd, "verify-lsm") == 0);
    for (int i = 3; i < argc; i++) {
      if (strcmp(argv[i], "--policy") == 0 && i + 1 < argc) {
        policy_path = argv[++i];
      } else if (strcmp(argv[i], "--attach-daemon") == 0) {
        verify = false;
      }
    }
    return run_lsm(obj_path, policy_path, verify);
  }

  usage(argv[0]);
  return 2;
}
