/* Firm reason: 6 (minimal Linux 6.18+ BTF vmlinux.h struct_ops / LSM glue directly including Coax --bpf emitted policy C) */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_endian.h>
#include "oa_bpf_shared.h"

#if defined(OA_BPF_TARGET_SCHED_EXT)

/* Include the unmodified Coax `coax c core/policy/sched-ext-policy.coax --bpf` output directly
 * (supplies all #authority decision functions + `char _license[] SEC("license") = "GPL";`). */
#include "sched_ext_policy_bpf.c"

/* Linux 6.18+ sched_ext kfuncs verified against /sys/kernel/btf/vmlinux. */
extern s32 scx_bpf_create_dsq(u64 dsq_id, s32 node) __ksym;
extern void scx_bpf_dsq_insert(struct task_struct *p, u64 dsq_id, u64 slice, u64 enq_flags) __ksym;
extern void scx_bpf_dsq_insert_vtime(struct task_struct *p, u64 dsq_id, u64 slice, u64 vtime, u64 enq_flags) __ksym;
extern bool scx_bpf_dsq_move_to_local(u64 dsq_id) __ksym;
extern s32 scx_bpf_dsq_nr_queued(u64 dsq_id) __ksym;
extern void scx_bpf_kick_cpu(s32 cpu, u64 flags) __ksym;
extern u64 scx_bpf_now(void) __ksym;
extern u32 scx_bpf_nr_cpu_ids(void) __ksym;
extern s32 scx_bpf_select_cpu_dfl(struct task_struct *p, s32 prev_cpu, u64 wake_flags, bool *is_idle) __ksym;
extern s32 scx_bpf_task_cpu(const struct task_struct *p) __ksym;

/* Thread/TGID -> priority class map populated by userspace (0=compositor..3=background). */
struct {
  __uint(type, BPF_MAP_TYPE_HASH);
  __uint(max_entries, 8192);
  __type(key, u32);
  __type(value, u32);
} task_class_map SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(max_entries, 1);
  __type(key, u32);
  __type(value, struct oa_scx_stats);
} scx_stats_map SEC(".maps");

static u32 bg_starve_cnt;

static __always_inline struct oa_scx_stats *get_scx_stats(void) {
  u32 key = 0;
  return bpf_map_lookup_elem(&scx_stats_map, &key);
}

static __always_inline u32 lookup_task_class(struct task_struct *p) {
  u32 pid = (u32)p->pid;
  u32 *cls = bpf_map_lookup_elem(&task_class_map, &pid);
  if (cls) {
    return oa_scx_normalize_class(*cls);
  }
  u32 tgid = (u32)p->tgid;
  cls = bpf_map_lookup_elem(&task_class_map, &tgid);
  if (cls) {
    return oa_scx_normalize_class(*cls);
  }
  /* Kernel threads default to interactive; untagged normal threads default to inference. */
  if (p->flags & 0x00200000U) { /* PF_KTHREAD */
    return OA_SCX_CLASS_INTERACTIVE;
  }
  return OA_SCX_CLASS_INFERENCE;
}

static __always_inline u32 dsq_queued_u32(u64 dsq_id) {
  s32 n = scx_bpf_dsq_nr_queued(dsq_id);
  return n > 0 ? (u32)n : 0U;
}

SEC("struct_ops/oa_select_cpu")
s32 BPF_PROG(oa_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags) {
  bool is_idle = false;
  s32 cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
  u32 cls = lookup_task_class(p);
  u32 comp_q = dsq_queued_u32(OA_SCX_DSQ_COMPOSITOR);
  u32 inter_q = dsq_queued_u32(OA_SCX_DSQ_INTERACTIVE);
  u32 action = oa_scx_decide_select_action(cls, is_idle ? 1U : 0U, comp_q, inter_q);

  struct oa_scx_stats *st = get_scx_stats();
  if (st) {
    __sync_fetch_and_add(&st->select_calls, 1);
  }

  if (action == OA_SCX_SELECT_DIRECT_LOCAL) {
    u64 slice = oa_scx_clamp_slice_ns(oa_scx_compute_slice_ns(cls, comp_q, inter_q));
    scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice, 0);
    if (st) {
      __sync_fetch_and_add(&st->direct_local, 1);
    }
  }
  return cpu;
}

SEC("struct_ops/oa_enqueue")
void BPF_PROG(oa_enqueue, struct task_struct *p, u64 enq_flags) {
  u32 cls = lookup_task_class(p);
  u32 comp_q = dsq_queued_u32(OA_SCX_DSQ_COMPOSITOR);
  u32 inter_q = dsq_queued_u32(OA_SCX_DSQ_INTERACTIVE);
  u64 slice = oa_scx_clamp_slice_ns(oa_scx_compute_slice_ns(cls, comp_q, inter_q));

  struct oa_scx_stats *st = get_scx_stats();
  if (st) {
    __sync_fetch_and_add(&st->enqueue_calls, 1);
    if (cls == OA_SCX_CLASS_BACKGROUND && (comp_q > 0 || inter_q > 0)) {
      __sync_fetch_and_add(&st->throttled_bg, 1);
    }
  }

  /* Per-CPU pinned tasks (e.g. ksoftirqd/N, migration/N) always stay on their local DSQ. */
  if (p->nr_cpus_allowed == 1) {
    scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice, enq_flags);
    return;
  }

  u64 now = scx_bpf_now();
  u64 dsq_id = oa_scx_class_to_dsq(cls);
  u64 vtime = oa_scx_compute_vtime_ns(cls, now, p->scx.dsq_vtime, slice);
  scx_bpf_dsq_insert_vtime(p, dsq_id, slice, vtime, enq_flags);

  if (oa_scx_should_preempt_enqueue(cls, enq_flags) != 0) {
    u32 nr_cpus = scx_bpf_nr_cpu_ids();
    s32 target = oa_scx_sanitize_cpu(scx_bpf_task_cpu(p), nr_cpus);
    scx_bpf_kick_cpu(target, SCX_KICK_PREEMPT);
    if (st) {
      __sync_fetch_and_add(&st->preempt_kicks, 1);
    }
  }
}

SEC("struct_ops/oa_dispatch")
void BPF_PROG(oa_dispatch, s32 cpu, struct task_struct *prev) {
  (void)cpu;
  (void)prev;
  u32 comp_q = dsq_queued_u32(OA_SCX_DSQ_COMPOSITOR);
  u32 inter_q = dsq_queued_u32(OA_SCX_DSQ_INTERACTIVE);
  u32 infer_q = dsq_queued_u32(OA_SCX_DSQ_INFERENCE);
  u32 bg_q = dsq_queued_u32(OA_SCX_DSQ_BACKGROUND);

  struct oa_scx_stats *st = get_scx_stats();
  if (st) {
    __sync_fetch_and_add(&st->dispatch_calls, 1);
  }

  u64 dsq = oa_scx_pick_dispatch_dsq(comp_q, inter_q, infer_q, bg_q, bg_starve_cnt);
  if (dsq != OA_SCX_DSQ_NONE && scx_bpf_dsq_move_to_local(dsq)) {
    u32 tier = (u32)(dsq - OA_SCX_DSQ_COMPOSITOR);
    if (tier < OA_SCX_NUM_CLASSES) {
      if (st) {
        __sync_fetch_and_add(&st->class_dispatches[tier], 1);
      }
      if (tier == OA_SCX_CLASS_BACKGROUND) {
        bg_starve_cnt = 0;
      } else if (tier == OA_SCX_CLASS_INFERENCE && bg_q > 0) {
        bg_starve_cnt++;
      }
    }
    return;
  }

  /* Fallback sweep across tiers if another CPU raced and drained the primary DSQ. */
  for (u32 tier = 0; tier < OA_SCX_NUM_CLASSES; tier++) {
    u64 fallback_dsq = oa_scx_class_to_dsq(tier);
    if (scx_bpf_dsq_move_to_local(fallback_dsq)) {
      if (st) {
        __sync_fetch_and_add(&st->class_dispatches[tier], 1);
      }
      if (tier == OA_SCX_CLASS_BACKGROUND) {
        bg_starve_cnt = 0;
      }
      return;
    }
  }
}

SEC("struct_ops.s/oa_init")
s32 BPF_PROG(oa_init) {
  for (u32 tier = 0; tier < OA_SCX_NUM_CLASSES; tier++) {
    s32 err = scx_bpf_create_dsq(oa_scx_class_to_dsq(tier), -1);
    if (err) {
      return err;
    }
  }
  return 0;
}

SEC("struct_ops/oa_exit")
void BPF_PROG(oa_exit, struct scx_exit_info *ei) {
  u32 kind = ei ? (u32)ei->kind : 0U;
  u32 fallback = oa_scx_classify_exit_kind(kind);
  struct oa_scx_stats *st = get_scx_stats();
  if (st) {
    st->exit_kind = kind;
    st->fallback_to_eevdf = fallback;
  }
}

SEC(".struct_ops.link")
struct sched_ext_ops oa_sched_ext_ops = {
  .select_cpu = (void *)oa_select_cpu,
  .enqueue    = (void *)oa_enqueue,
  .dispatch   = (void *)oa_dispatch,
  .init       = (void *)oa_init,
  .exit       = (void *)oa_exit,
  .timeout_ms = 5000,
  .name       = "oa_sched_ext",
};

#elif defined(OA_BPF_TARGET_LSM)

/* Include the unmodified Coax `coax c core/policy/lsm-policy.coax --bpf` output directly
 * (supplies #authority path classifier + domain admission + `char _license[] SEC("license") = "GPL";`). */
#include "lsm_policy_bpf.c"

struct oa_path_scratch {
  unsigned char buf[OA_LSM_PATH_MAX];
};

struct {
  __uint(type, BPF_MAP_TYPE_HASH);
  __uint(max_entries, 4096);
  __type(key, u32);
  __type(value, u32);
} tgid_domain_map SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_HASH);
  __uint(max_entries, 1024);
  __type(key, u32);
  __type(value, u32);
} uid_domain_map SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(max_entries, 8);
  __type(key, u32);
  __type(value, u32);
} domain_grants_map SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
  __uint(max_entries, 1);
  __type(key, u32);
  __type(value, struct oa_path_scratch);
} lsm_path_scratch SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_RINGBUF);
  __uint(max_entries, 256 * 1024);
} lsm_denials SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(max_entries, 1);
  __type(key, u32);
  __type(value, struct oa_lsm_stats);
} lsm_stats_map SEC(".maps");

static __always_inline struct oa_lsm_stats *get_lsm_stats(void) {
  u32 key = 0;
  return bpf_map_lookup_elem(&lsm_stats_map, &key);
}

static __always_inline u32 resolve_current_domain(u32 tgid, u32 uid) {
  u32 *dom = bpf_map_lookup_elem(&tgid_domain_map, &tgid);
  if (dom) {
    return *dom;
  }
  dom = bpf_map_lookup_elem(&uid_domain_map, &uid);
  if (dom) {
    return *dom;
  }
  return OA_LSM_DOMAIN_HOST_SESSION;
}

static __always_inline u32 resolve_domain_grants(u32 domain) {
  u32 key = domain;
  u32 *g = bpf_map_lookup_elem(&domain_grants_map, &key);
  if (g && *g != 0) {
    return *g;
  }
  return oa_lsm_default_grants(domain);
}

static __always_inline u64 load_le64(const unsigned char *p) {
  u64 v = 0;
  v |= (u64)p[0];
  v |= (u64)p[1] << 8;
  v |= (u64)p[2] << 16;
  v |= (u64)p[3] << 24;
  v |= (u64)p[4] << 32;
  v |= (u64)p[5] << 40;
  v |= (u64)p[6] << 48;
  v |= (u64)p[7] << 56;
  return v;
}

static __always_inline u32 classify_scratch_path(const struct oa_path_scratch *sc, u32 path_len) {
  u64 w0 = load_le64(&sc->buf[0]);
  u64 w1 = load_le64(&sc->buf[8]);
  u64 w2 = load_le64(&sc->buf[16]);
  u64 w3 = load_le64(&sc->buf[24]);
  u32 cls = oa_lsm_classify_path_32(w0, w1, w2, w3, path_len);
  if (path_len > 32 && cls != OA_LSM_PATH_SIGNER_VAULT && cls != OA_LSM_PATH_ETC_SHADOW &&
      cls != OA_LSM_PATH_SSH_KEY && cls != OA_LSM_PATH_DOTENV) {
    u64 s0 = load_le64(&sc->buf[24]);
    u64 s1 = load_le64(&sc->buf[32]);
    u64 s2 = load_le64(&sc->buf[40]);
    u64 s3 = load_le64(&sc->buf[48]);
    u32 tail_len = path_len - 24;
    if (tail_len > 32) {
      tail_len = 32;
    }
    u32 sec = oa_lsm_scan_secret_32(s0, s1, s2, s3, tail_len);
    if (sec != OA_LSM_PATH_OTHER) {
      return sec;
    }
  }
  return cls;
}

static __always_inline void emit_denial_event(
    u32 pid, u32 tgid, u32 uid, u32 domain, u32 op, u32 path_class,
    u32 reason, s32 rc, u32 port, const struct oa_path_scratch *sc) {
  struct oa_lsm_denial_event *ev = bpf_ringbuf_reserve(&lsm_denials, sizeof(*ev), 0);
  if (!ev) {
    return;
  }
  ev->ts_ns = bpf_ktime_get_ns();
  ev->pid = pid;
  ev->tgid = tgid;
  ev->uid = uid;
  ev->domain = domain;
  ev->op = op;
  ev->path_class = path_class;
  ev->reason = reason;
  ev->rc = rc;
  ev->port = port;
  ev->reserved = 0;
  for (u32 i = 0; i < OA_LSM_PATH_MAX; i++) {
    ev->path[i] = sc ? (char)sc->buf[i] : '\0';
  }
  ev->path[OA_LSM_PATH_MAX - 1] = '\0';
  bpf_ringbuf_submit(ev, 0);
}

SEC("lsm/file_open")
int BPF_PROG(oa_lsm_file_open, struct file *file) {
  u64 pid_tgid = bpf_get_current_pid_tgid();
  u32 pid = (u32)pid_tgid;
  u32 tgid = (u32)(pid_tgid >> 32);
  u32 uid = (u32)bpf_get_current_uid_gid();
  u32 domain = resolve_current_domain(tgid, uid);

  struct oa_lsm_stats *st = get_lsm_stats();
  if (st) {
    __sync_fetch_and_add(&st->file_open_checks, 1);
  }

  u32 zero = 0;
  struct oa_path_scratch *sc = bpf_map_lookup_elem(&lsm_path_scratch, &zero);
  if (!sc) {
    return -1; /* fail closed */
  }
  for (u32 i = 0; i < OA_LSM_PATH_MAX; i++) {
    sc->buf[i] = 0;
  }

  long dlen = bpf_d_path(&file->f_path, (char *)sc->buf, OA_LSM_PATH_MAX);
  u32 path_len = dlen > 1 ? (u32)(dlen - 1) : 0U;
  u32 path_class = classify_scratch_path(sc, path_len);

  /* Enforce target-aware /proc/<pid>/mem custody even for root host_session callers
   * so psionic-conf process memory can never be read via procfs. */
  if (path_class == OA_LSM_PATH_PROC_MEM) {
    u64 w0 = load_le64(&sc->buf[0]);
    u64 w1 = load_le64(&sc->buf[8]);
    u64 w2 = load_le64(&sc->buf[16]);
    u32 target_pid = oa_lsm_parse_proc_mem_pid_32(w0, w1, w2, path_len);
    u32 target_domain = target_pid != 0U ? resolve_current_domain(target_pid, 0U) : domain;
    u32 reason = oa_lsm_decide_proc_mem_open(domain, target_domain, target_pid != 0U ? target_pid : tgid, uid);
    s32 rc = oa_lsm_reason_to_rc(reason);
    if (rc < 0) {
      if (st) {
        __sync_fetch_and_add(&st->file_open_denies, 1);
      }
      emit_denial_event(pid, tgid, uid, domain, OA_LSM_OP_PROC_MEM_OPEN, path_class, reason, rc, target_pid, sc);
    }
    return rc;
  }

  /* Fast-path un-enrolled root host_session tasks for non-proc-mem paths. */
  if (domain == OA_LSM_DOMAIN_HOST_SESSION && uid == 0) {
    return 0;
  }

  u32 f_flags = BPF_CORE_READ(file, f_flags);
  /* O_WRONLY(1) | O_RDWR(2) | O_CREAT(0100) | O_TRUNC(01000) | O_APPEND(02000) */
  u32 is_write = (f_flags & (1U | 2U | 0100U | 01000U | 02000U)) != 0U ? 1U : 0U;
  u32 grants = resolve_domain_grants(domain);
  u32 reason = oa_lsm_decide_open(domain, path_class, uid, is_write, grants);
  s32 rc = oa_lsm_reason_to_rc(reason);
  if (rc < 0) {
    if (st) {
      __sync_fetch_and_add(&st->file_open_denies, 1);
    }
    emit_denial_event(pid, tgid, uid, domain, OA_LSM_OP_FILE_OPEN, path_class, reason, rc, 0, sc);
  }
  return rc;
}

SEC("lsm/bprm_check_security")
int BPF_PROG(oa_lsm_bprm_check, struct linux_binprm *bprm) {
  u64 pid_tgid = bpf_get_current_pid_tgid();
  u32 pid = (u32)pid_tgid;
  u32 tgid = (u32)(pid_tgid >> 32);
  u32 uid = (u32)bpf_get_current_uid_gid();
  u32 domain = resolve_current_domain(tgid, uid);

  if (domain == OA_LSM_DOMAIN_HOST_SESSION && uid == 0) {
    return 0;
  }

  struct oa_lsm_stats *st = get_lsm_stats();
  if (st) {
    __sync_fetch_and_add(&st->bprm_checks, 1);
  }

  u32 zero = 0;
  struct oa_path_scratch *sc = bpf_map_lookup_elem(&lsm_path_scratch, &zero);
  if (!sc) {
    return -1;
  }
  for (u32 i = 0; i < OA_LSM_PATH_MAX; i++) {
    sc->buf[i] = 0;
  }

  const char *fname = BPF_CORE_READ(bprm, filename);
  long rlen = bpf_probe_read_kernel_str(sc->buf, OA_LSM_PATH_MAX, fname);
  u32 path_len = rlen > 1 ? (u32)(rlen - 1) : 0U;
  u32 path_class = classify_scratch_path(sc, path_len);
  u32 grants = resolve_domain_grants(domain);
  u32 reason = oa_lsm_decide_exec(domain, path_class, uid, grants);
  s32 rc = oa_lsm_reason_to_rc(reason);
  if (rc < 0) {
    if (st) {
      __sync_fetch_and_add(&st->bprm_denies, 1);
    }
    emit_denial_event(pid, tgid, uid, domain, OA_LSM_OP_BPRM_EXEC, path_class, reason, rc, 0, sc);
  }
  return rc;
}

SEC("lsm/socket_connect")
int BPF_PROG(oa_lsm_socket_connect, struct socket *sock, struct sockaddr *address, int addrlen) {
  (void)sock;
  if (!address || addrlen < 2) {
    return 0;
  }
  u64 pid_tgid = bpf_get_current_pid_tgid();
  u32 pid = (u32)pid_tgid;
  u32 tgid = (u32)(pid_tgid >> 32);
  u32 uid = (u32)bpf_get_current_uid_gid();
  u32 domain = resolve_current_domain(tgid, uid);

  if (domain == OA_LSM_DOMAIN_HOST_SESSION) {
    return 0;
  }

  u16 family = BPF_CORE_READ(address, sa_family);
  u32 is_loopback = 0;
  u32 port = 0;
  if (family == 2U /* AF_INET */ && addrlen >= (int)sizeof(struct sockaddr_in)) {
    struct sockaddr_in sin = {};
    if (bpf_probe_read_kernel(&sin, sizeof(sin), address) != 0) {
      return -1;
    }
    port = (u32)bpf_ntohs(sin.sin_port);
    is_loopback = ((sin.sin_addr.s_addr & 0xffU) == 127U) ? 1U : 0U;
  } else if (family == 10U /* AF_INET6 */ && addrlen >= (int)sizeof(struct sockaddr_in6)) {
    struct sockaddr_in6 sin6 = {};
    if (bpf_probe_read_kernel(&sin6, sizeof(sin6), address) != 0) {
      return -1;
    }
    port = (u32)bpf_ntohs(sin6.sin6_port);
    u32 a0 = sin6.sin6_addr.in6_u.u6_addr32[0];
    u32 a1 = sin6.sin6_addr.in6_u.u6_addr32[1];
    u32 a2 = sin6.sin6_addr.in6_u.u6_addr32[2];
    u32 a3 = sin6.sin6_addr.in6_u.u6_addr32[3];
    is_loopback = (a0 == 0 && a1 == 0 && a2 == 0 && a3 == bpf_htonl(1)) ? 1U : 0U;
  } else {
    return 0; /* Allow AF_UNIX / AF_VSOCK / AF_NETLINK local IPC */
  }

  struct oa_lsm_stats *st = get_lsm_stats();
  if (st) {
    __sync_fetch_and_add(&st->connect_checks, 1);
  }

  u32 grants = resolve_domain_grants(domain);
  u32 reason = oa_lsm_decide_connect(domain, is_loopback, port, grants);
  s32 rc = oa_lsm_reason_to_rc(reason);
  if (rc < 0) {
    if (st) {
      __sync_fetch_and_add(&st->connect_denies, 1);
    }
    emit_denial_event(pid, tgid, uid, domain, OA_LSM_OP_SOCKET_CONNECT, OA_LSM_PATH_OTHER, reason, rc, port, NULL);
  }
  return rc;
}

SEC("lsm/ptrace_access_check")
int BPF_PROG(oa_lsm_ptrace_access_check, struct task_struct *child, unsigned int mode) {
  u64 pid_tgid = bpf_get_current_pid_tgid();
  u32 pid = (u32)pid_tgid;
  u32 tgid = (u32)(pid_tgid >> 32);
  u32 uid = (u32)bpf_get_current_uid_gid();
  u32 caller_domain = resolve_current_domain(tgid, uid);

  u32 target_tgid = (u32)BPF_CORE_READ(child, tgid);
  u32 target_uid = (u32)BPF_CORE_READ(child, cred, uid.val);
  u32 target_domain = resolve_current_domain(target_tgid, target_uid);

  struct oa_lsm_stats *st = get_lsm_stats();
  if (st) {
    __sync_fetch_and_add(&st->ptrace_checks, 1);
  }

  u32 reason = oa_lsm_decide_ptrace(caller_domain, target_domain, (u32)mode, uid);
  s32 rc = oa_lsm_reason_to_rc(reason);
  if (rc < 0) {
    if (st) {
      __sync_fetch_and_add(&st->ptrace_denies, 1);
    }
    emit_denial_event(pid, tgid, uid, caller_domain, OA_LSM_OP_PTRACE_ACCESS, target_domain, reason, rc, target_tgid, NULL);
  }
  return rc;
}

#else
#error "Define either OA_BPF_TARGET_SCHED_EXT or OA_BPF_TARGET_LSM"
#endif
