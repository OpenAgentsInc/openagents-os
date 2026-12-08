/* Firm reason: 6 (narrow #boundary C header declaring OS syscall effects for oa-signer: AF_UNIX SO_PEERCRED/getpeereid, /dev/tpmrm0 TPM2 I/O, 0700/0600 fstat/chmod, explicit_bzero) */
#ifndef OA_TPM2_BOUNDARY_H
#define OA_TPM2_BOUNDARY_H

#include <stdint.h>
#include "tool-native.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef COAX_STRING_DEFINED
#define COAX_STRING_DEFINED
typedef struct { const char *data; int64_t count; } coax_string;
#endif

/* Vault permission / file boundary result codes */
#define OA_VAULT_OK            0
#define OA_VAULT_MISSING       1
#define OA_VAULT_ERR_IO       -1
#define OA_VAULT_ERR_DIR_PERM -2
#define OA_VAULT_ERR_FILE_PERM -3
#define OA_VAULT_ERR_UID      -4
#define OA_VAULT_ERR_TYPE     -5
#define OA_VAULT_ERR_PATH     -6
#define OA_VAULT_ERR_SIZE     -7

/* OACI v1 hardware-bound P-256 ECDH op & TPM2 key label (RFC-002 §4.2) */
#define OA_OP_OACI_HW_PSK      7
#define OA_OACI_PSK_LABEL      "openagents.oaci.psk.v1"

/* TPM2 probe result codes */
#define OA_TPM2_ABSENT         0
#define OA_TPM2_DEV_READY      1
#define OA_TPM2_TOOLS_READY    2
#define OA_TPM2_ERR           -1

/* Process, clock, signal, env, stdout/stderr, and memory wipe effects */
int64_t oa_geteuid(void);
int64_t oa_now_sec(void);
int64_t oa_signal_install(void);
int64_t oa_signal_stopped(void);
int64_t oa_getenv(coax_v_u8 name, coax_v_u8 out);
int64_t oa_explicit_zero(coax_v_u8 buf);
int64_t oa_stdout_write(coax_v_u8 s);
int64_t oa_stderr_write(coax_v_u8 s);

/* Strict 0700 dir + 0600 regular file vault storage effects */
int64_t oa_vault_ensure_dir(coax_v_u8 dir_path);
int64_t oa_vault_stat_dir_mode(coax_v_u8 dir_path);
int64_t oa_vault_check_file(coax_v_u8 file_path);
int64_t oa_vault_file_mode(coax_v_u8 file_path);
int64_t oa_vault_file_uid(coax_v_u8 file_path);
int64_t oa_vault_read_file(coax_v_u8 file_path, coax_v_u8 out);
int64_t oa_vault_write_file(coax_v_u8 dir_path, coax_v_u8 file_path, coax_v_u8 data);

/* TPM2 device probe (/dev/tpmrm0 or OA_SIGNER_TPM_DEV), TPM2_GetRandom, and tpm2-tools sealing */
int64_t oa_tpm2_probe(coax_v_u8 dev_path);
int64_t oa_tpm2_get_random(coax_v_u8 dev_path, coax_v_u8 out);
int64_t oa_tpm2_seal_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 secret);
int64_t oa_tpm2_unseal_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 out_secret);
int64_t oa_tpm2_seal_oaci_psk_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 secret);
int64_t oa_tpm2_unseal_oaci_psk_tools(coax_v_u8 state_dir, coax_v_u8 tcti, coax_v_u8 out_secret);

/* AF_UNIX server socket with SO_PEERCRED / getpeereid + non-blocking line I/O */
int64_t oa_unix_listen(coax_v_u8 sock_path, int64_t mode);
int64_t oa_unix_poll(int64_t timeout_ms);
int64_t oa_unix_take_line(coax_v_u8 out_buf);
int64_t oa_last_conn_id(void);
int64_t oa_peer_uid(int64_t conn_id);
int64_t oa_peer_pid(int64_t conn_id);
int64_t oa_unix_send_line(int64_t conn_id, coax_v_u8 line);
int64_t oa_unix_close_server(void);

/* AF_UNIX client single-request/reply helper with hard poll timeout */
int64_t oa_unix_exchange(coax_v_u8 sock_path, coax_v_u8 req_line, coax_v_u8 out_reply, int64_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* OA_TPM2_BOUNDARY_H */
