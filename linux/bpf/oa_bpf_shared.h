/* Firm reason: 6 (shared BPF map/ringbuf ABI definitions between Linux BPF glue and userspace libbpf loader) */
#ifndef OA_BPF_SHARED_H
#define OA_BPF_SHARED_H

/* Priority classes mirrored from core/policy/sched-ext-policy.coax */
#define OA_SCX_CLASS_COMPOSITOR   0U
#define OA_SCX_CLASS_INTERACTIVE  1U
#define OA_SCX_CLASS_INFERENCE    2U
#define OA_SCX_CLASS_BACKGROUND   3U
#define OA_SCX_NUM_CLASSES        4U

#define OA_SCX_DSQ_NONE           0ULL
#define OA_SCX_DSQ_COMPOSITOR     0x100ULL
#define OA_SCX_DSQ_INTERACTIVE    0x101ULL
#define OA_SCX_DSQ_INFERENCE      0x102ULL
#define OA_SCX_DSQ_BACKGROUND     0x103ULL

#define OA_SCX_SELECT_DIRECT_LOCAL  1U
#define OA_SCX_SELECT_QUEUE_PREEMPT 2U
#define OA_SCX_SELECT_QUEUE_NORMAL  3U

#define OA_SCX_FRAME_DEADLINE_NS  16600000ULL

struct oa_scx_stats {
  unsigned long long select_calls;
  unsigned long long enqueue_calls;
  unsigned long long dispatch_calls;
  unsigned long long direct_local;
  unsigned long long preempt_kicks;
  unsigned long long throttled_bg;
  unsigned long long class_dispatches[OA_SCX_NUM_CLASSES];
  unsigned int exit_kind;
  unsigned int fallback_to_eevdf;
};

/* LSM trust domains, ops, path classes, and denial reasons mirrored from core/policy/lsm-policy.coax */
#define OA_LSM_DOMAIN_HOST_SESSION       0U
#define OA_LSM_DOMAIN_AGENT_HELPER       1U
#define OA_LSM_DOMAIN_PYLON_WORKER       2U
#define OA_LSM_DOMAIN_RESTRICTED_SERVICE 3U
#define OA_LSM_DOMAIN_UNTRUSTED_APP      4U
#define OA_LSM_DOMAIN_PSIONIC_CONF       5U

#define OA_LSM_OP_FILE_OPEN      1U
#define OA_LSM_OP_BPRM_EXEC      2U
#define OA_LSM_OP_SOCKET_CONNECT 3U
#define OA_LSM_OP_PTRACE_ACCESS  4U
#define OA_LSM_OP_PROC_MEM_OPEN  5U

#define OA_LSM_PATH_OTHER        0U
#define OA_LSM_PATH_SIGNER_VAULT 1U
#define OA_LSM_PATH_SSH_KEY      2U
#define OA_LSM_PATH_DOTENV       3U
#define OA_LSM_PATH_ETC_SHADOW   4U
#define OA_LSM_PATH_WORKSPACE    5U
#define OA_LSM_PATH_NIX_STORE    6U
#define OA_LSM_PATH_TMP_PUBLIC   7U
#define OA_LSM_PATH_PROC_MEM     8U

#define OA_LSM_REASON_ALLOW            0U
#define OA_LSM_REASON_UNKNOWN_DOMAIN   1U
#define OA_LSM_REASON_UNKNOWN_OP       2U
#define OA_LSM_REASON_SIGNER_CUSTODY   3U
#define OA_LSM_REASON_SSH_KEY_DENIED   4U
#define OA_LSM_REASON_DOTENV_DENIED    5U
#define OA_LSM_REASON_SHADOW_DENIED    6U
#define OA_LSM_REASON_WORKSPACE_DENIED 7U
#define OA_LSM_REASON_EXEC_DENIED      8U
#define OA_LSM_REASON_SOCKET_DENIED    9U
#define OA_LSM_REASON_GRANT_REQUIRED   10U
#define OA_LSM_REASON_POLICY_DENY      11U
#define OA_LSM_REASON_PTRACE_DENIED    12U
#define OA_LSM_REASON_PROC_MEM_DENIED  13U

#define OA_LSM_PATH_MAX 64

struct oa_lsm_denial_event {
  unsigned long long ts_ns;
  unsigned int pid;
  unsigned int tgid;
  unsigned int uid;
  unsigned int domain;
  unsigned int op;
  unsigned int path_class;
  unsigned int reason;
  int rc;
  unsigned int port;
  unsigned int reserved;
  char path[OA_LSM_PATH_MAX];
};

struct oa_lsm_stats {
  unsigned long long file_open_checks;
  unsigned long long file_open_denies;
  unsigned long long bprm_checks;
  unsigned long long bprm_denies;
  unsigned long long connect_checks;
  unsigned long long connect_denies;
  unsigned long long ptrace_checks;
  unsigned long long ptrace_denies;
};

#endif
