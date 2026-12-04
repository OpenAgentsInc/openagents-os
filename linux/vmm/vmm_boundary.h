/* Firm reason: 6 (narrow #boundary C header declaring OS syscall effects for linux/vmm: AF_VSOCK/AF_UNIX/TCP sockets, post-DNS getaddrinfo & verified-IP connect, fork/exec/waitpid/kill, host resource stats, and durable file I/O) */
#ifndef OA_VMM_BOUNDARY_H
#define OA_VMM_BOUNDARY_H

#include <stdint.h>
#include "tool-native.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Process, clock, signal, env, stdio */
int64_t vmm_now_ms(void);
int64_t vmm_now_sec(void);
int64_t vmm_sleep_ms(int64_t ms);
int64_t vmm_getpid(void);
int64_t vmm_signal_install(void);
int64_t vmm_signal_stopped(void);
int64_t vmm_getenv(coax_v_u8 name, coax_v_u8 out);
int64_t vmm_stdout_write(coax_v_u8 s);
int64_t vmm_stderr_write(coax_v_u8 s);

/* Host resource statistics (fills 3 little-endian int64s or returns individual values) */
int64_t vmm_host_free_ram_gb(void);
int64_t vmm_host_total_cores(void);
int64_t vmm_host_free_disk_gb(coax_v_u8 path);

/* Durable filesystem & workspace staging primitives */
int64_t vmm_mkdir_p(coax_v_u8 path);
int64_t vmm_path_exists(coax_v_u8 path);
int64_t vmm_file_read(coax_v_u8 path, coax_v_u8 out);
int64_t vmm_file_write(coax_v_u8 path, coax_v_u8 data);
int64_t vmm_file_append_line(coax_v_u8 path, coax_v_u8 line);
int64_t vmm_remove_file(coax_v_u8 path);
int64_t vmm_remove_tree(coax_v_u8 path);
int64_t vmm_dir_list_entries(coax_v_u8 dir_path, coax_v_u8 out);
int64_t vmm_dir_walk_rel(coax_v_u8 root_dir, coax_v_u8 out);
int64_t vmm_copy_file_rel(coax_v_u8 src_root, coax_v_u8 dst_root, coax_v_u8 rel_path);
int64_t vmm_mkdir_rel(coax_v_u8 dst_root, coax_v_u8 rel_path);

/* Socket transport: AF_VSOCK (Linux), AF_UNIX, TCP loopback, verified-IP connect, and relay */
int64_t vmm_listen_vsock(int64_t port);
int64_t vmm_listen_unix(coax_v_u8 sock_path);
int64_t vmm_listen_tcp_loopback(int64_t port);
int64_t vmm_accept(int64_t listen_fd, int64_t timeout_ms);
int64_t vmm_connect_vsock(int64_t cid, int64_t port, int64_t timeout_ms);
int64_t vmm_connect_unix(coax_v_u8 sock_path, int64_t timeout_ms);
int64_t vmm_read_bytes(int64_t fd, coax_v_u8 out, int64_t timeout_ms);
int64_t vmm_read_line(int64_t fd, coax_v_u8 out, int64_t timeout_ms);
int64_t vmm_read_http_headers(int64_t fd, coax_v_u8 out, int64_t timeout_ms);
int64_t vmm_write_all(int64_t fd, coax_v_u8 data, int64_t timeout_ms);
int64_t vmm_close_fd(int64_t fd);

/* Post-DNS IP resolution & verified-IP connect (zero second DNS lookup!) */
/* vmm_parse_ip_literal returns: 0 = not an IP literal, 4 = IPv4 (4 bytes in out), 6 = IPv6 (16 bytes in out) */
int64_t vmm_parse_ip_literal(coax_v_u8 host, coax_v_u8 out_bytes);
/* vmm_resolve_host fills out_records with [family_byte (4 or 6), 16 raw bytes] * N and returns N (or < 0 on error) */
int64_t vmm_resolve_host(coax_v_u8 host, coax_v_u8 out_records);
int64_t vmm_connect_ip(int64_t family, coax_v_u8 ip_bytes, int64_t port, int64_t timeout_ms);
int64_t vmm_tunnel_bidir(int64_t fd_a, int64_t fd_b, int64_t timeout_ms);

/* Subprocess lifecycle (QEMU KVM microVMs & workroom helpers) */
/* argv_nul is NUL-delimited argv strings ending with double NUL (or count in argv_nul.count) */
int64_t vmm_spawn_argv(coax_v_u8 argv_nul, coax_v_u8 log_path);
int64_t vmm_pid_alive(int64_t pid);
int64_t vmm_kill_pid(int64_t pid, int64_t sig);
int64_t vmm_wait_pid(int64_t pid, int64_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* OA_VMM_BOUNDARY_H */
