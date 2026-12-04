/* Firm reason: 1 (seL4 Microkit guest_client PD driving live signed RPC, negative security/virtio checks, and ARMv8 latency benchmarks; zero libc) */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <microkit.h>
#include "oa_rpc_abi.h"
#include "freestanding_rt.h"

/* Patched by Microkit SDF <map mr="guest_virtio_ring" ... setvar_vaddr="guest_ring_buf" /> */
uintptr_t guest_ring_buf;

static uint32_t g_tx_avail = 0;
static uint32_t g_rx_avail = 0;
static uint32_t g_failures = 0;

static void check_fail(const char *label) {
    g_failures++;
    microkit_dbg_puts("SEL4_FAIL: ");
    microkit_dbg_puts(label);
    microkit_dbg_puts("\n");
}

static void write_virtq_desc(uint8_t *ring, uint32_t table_off, uint32_t idx,
                             uint64_t addr, uint32_t len, uint16_t flags, uint16_t next) {
    uint8_t *d = ring + table_off + idx * 16u;
    oa_put_u64_le(d + 0, addr);
    oa_put_u32_le(d + 8, len);
    oa_put_u16_le(d + 12, flags);
    oa_put_u16_le(d + 14, next);
}

static void build_req(uint8_t *req, uint8_t op, uint8_t domain, int64_t grant_epoch,
                      int64_t peer_uid, int64_t kind_or_ttl, int64_t amount_or_ts,
                      const char *payload) {
    memset(req, 0, OA_RPC_REQ_BYTES);
    oa_put_u32_le(req + 0, OA_RPC_MAGIC);
    req[4] = OA_RPC_VERSION;
    req[5] = op;
    req[6] = domain;
    oa_put_u64_le(req + 8,  (uint64_t)grant_epoch);
    oa_put_u64_le(req + 16, (uint64_t)peer_uid);
    oa_put_u64_le(req + 24, (uint64_t)kind_or_ttl);
    oa_put_u64_le(req + 32, (uint64_t)amount_or_ts);
    uint32_t n = 0;
    if (payload) {
        while (payload[n] && n < OA_RPC_MAX_PAYLOAD) {
            req[44 + n] = (uint8_t)payload[n];
            n++;
        }
    }
    oa_put_u32_le(req + 40, n);
}

/*
 * Submit one RPC request from guest_client -> oa_virtio (via 2-descriptor scatter-gather TX & RX
 * VirtIO 1.2 split-virtqueue chains in guest_virtio_ring) -> oa_signer (via seL4 PPC).
 */
static uint32_t virtio_rpc_call(const uint8_t *req, uint8_t *rep_out, uint32_t *rx_bytes_out) {
    uint8_t *ring = (uint8_t *)guest_ring_buf;
    uint8_t *gram = ring + OA_RING_GUEST_RAM_OFF;

    /* Split 96-byte request across two non-contiguous TX descriptors (40B + 56B) */
    memcpy(gram + 0x0100u, req, 40u);
    memcpy(gram + 0x0200u, req + 40u, 56u);
    write_virtq_desc(ring, OA_RING_TX_DESC_OFF, 0u, 0x0100u, 40u, OA_VIRTQ_DESC_F_NEXT, 1u);
    write_virtq_desc(ring, OA_RING_TX_DESC_OFF, 1u, 0x0200u, 56u, 0u, 0u);

    uint32_t tx_slot = g_tx_avail % OA_VIRTQ_SIZE;
    oa_put_u16_le(ring + OA_RING_TX_AVAIL_OFF + tx_slot * 2u, 0u);
    g_tx_avail++;
    oa_put_u32_le(ring + OA_RING_TX_AVAIL_IDX, g_tx_avail);

    /* Split 192-byte RX reply across two non-contiguous writable RX descriptors (64B + 128B) */
    memset(gram + 0x0400u, 0, 64u);
    memset(gram + 0x0500u, 0, 128u);
    write_virtq_desc(ring, OA_RING_RX_DESC_OFF, 2u, 0x0400u, 64u,
                     OA_VIRTQ_DESC_F_WRITE | OA_VIRTQ_DESC_F_NEXT, 3u);
    write_virtq_desc(ring, OA_RING_RX_DESC_OFF, 3u, 0x0500u, 128u,
                     OA_VIRTQ_DESC_F_WRITE, 0u);

    uint32_t rx_slot = g_rx_avail % OA_VIRTQ_SIZE;
    oa_put_u16_le(ring + OA_RING_RX_AVAIL_OFF + rx_slot * 2u, 2u);
    g_rx_avail++;
    oa_put_u32_le(ring + OA_RING_RX_AVAIL_IDX, g_rx_avail);

    __asm__ volatile("dmb ish" ::: "memory");

    /* Synchronous seL4 Protected Procedure Call into oa_virtio PD */
    microkit_msginfo resp = microkit_ppcall(OA_CH_GUEST_TO_VIRTIO, microkit_msginfo_new(1u, 0));
    __asm__ volatile("dmb ish" ::: "memory");

    uint32_t err = (uint32_t)microkit_msginfo_get_label(resp);
    uint32_t written = (microkit_msginfo_get_count(resp) >= 1u) ? (uint32_t)microkit_mr_get(0) : 0u;
    if (rx_bytes_out) *rx_bytes_out = written;
    if (err == OA_VIRTQ_ERR_OK && rep_out) {
        memcpy(rep_out, gram + 0x0400u, 64u);
        memcpy(rep_out + 64u, gram + 0x0500u, 128u);
    }
    return err;
}

static bool bytes_all_zero(const uint8_t *b, size_t n) {
    uint8_t acc = 0;
    for (size_t i = 0; i < n; i++) acc |= b[i];
    return acc == 0;
}

void init(void) {
    microkit_dbg_puts("GUEST_CLIENT|INIT start guest_ring=");
    oa_dbg_hex64((uint64_t)guest_ring_buf);
    microkit_dbg_puts("\n");

    uint8_t req[OA_RPC_REQ_BYTES];
    uint8_t rep[OA_RPC_REP_BYTES];
    uint32_t rx_n = 0;

    /* ---- 1. Capability isolation: guest_client has NO channel to oa_signer (channel 1) ---- */
    if ((microkit_pps & (1ULL << 1)) != 0ULL) {
        check_fail("guest_client unexpectedly holds PPC cap on ch 1");
    } else {
        microkit_msginfo denied_ch = microkit_ppcall(1u, microkit_msginfo_new(1u, 0));
        if (microkit_msginfo_get_label(denied_ch) == 0u && microkit_msginfo_get_count(denied_ch) == 0u) {
            microkit_dbg_puts("SEL4_ISOLATION_CHANNEL_DENIED_OK ch=1 microkit_pps=");
            oa_dbg_hex64((uint64_t)microkit_pps);
            microkit_dbg_puts("\n");
        } else {
            check_fail("ungranted ch 1 returned non-zero msginfo");
        }
    }

    /* ---- 2. Pubkey RPC over VirtIO + seL4 PPC ---- */
    build_req(req, OA_OP_PUBKEY, OA_DOMAIN_AGENT_VM, 1, 2000, 0, 0, "");
    uint32_t err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rx_n != OA_RPC_REP_BYTES || rep[4] != 1u || bytes_all_zero(rep + 32, 32)) {
        check_fail("pubkey RPC failed");
    } else {
        microkit_dbg_puts("SEL4_PUBKEY_RPC_OK pubkey=");
        oa_dbg_hex_bytes(rep + 32, 32);
        microkit_dbg_puts(" epoch=");
        oa_dbg_i64(oa_get_i64_le(rep + 8));
        microkit_dbg_puts("\n");
    }

    /* ---- 3. Valid Nostr BIP-340 Signing RPC (agent_vm, kind=1, epoch=1) ---- */
    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_AGENT_VM, 1, 2000, 1, 1733330001,
              "openagents-os-sel4-m7-signed-rpc");
    err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rx_n != OA_RPC_REP_BYTES ||
        rep[4] != 1u || rep[5] != OA_VERDICT_ALLOW ||
        oa_get_i64_le(rep + 16) != 1 || bytes_all_zero(rep + 96, 64)) {
        check_fail("valid sign_nostr RPC failed");
    } else {
        microkit_dbg_puts("SEL4_SIGNED_RPC_OK pubkey=");
        oa_dbg_hex_bytes(rep + 32, 32);
        microkit_dbg_puts(" id=");
        oa_dbg_hex_bytes(rep + 64, 32);
        microkit_dbg_puts(" sig=");
        oa_dbg_hex_bytes(rep + 96, 64);
        microkit_dbg_puts("\n");
    }

    /* ---- 4. Scoped Token Minting (agent_vm TTL clamped 1800s -> 600s + HMAC-SHA256) ---- */
    build_req(req, OA_OP_MINT_TOKEN, OA_DOMAIN_AGENT_VM, 1, 2000, 1800, 0, "model:qwen4");
    err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rep[4] != 1u || rep[5] != OA_VERDICT_ALLOW ||
        oa_get_i64_le(rep + 16) != 600 || bytes_all_zero(rep + 64, 32)) {
        check_fail("token mint RPC failed");
    } else {
        microkit_dbg_puts("SEL4_TOKEN_MINT_OK granted_ttl_s=600 mac=");
        oa_dbg_hex_bytes(rep + 64, 32);
        microkit_dbg_puts("\n");
    }

    /* ---- 5. Allowed USD-Credit Spend ($4.00 within $5.00 per-tx & $20.00 daily caps) ---- */
    build_req(req, OA_OP_SPEND, OA_DOMAIN_AGENT_VM, 1, 2000, 0, 400, "");
    err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rep[4] != 1u || rep[5] != OA_VERDICT_ALLOW ||
        oa_get_i64_le(rep + 16) != 400 || oa_get_i64_le(rep + 24) != 1600) {
        check_fail("allowed spend RPC failed");
    } else {
        microkit_dbg_puts("SEL4_SPEND_ALLOW_OK spent_cents=400 remaining_cents=1600\n");
    }

    /* ---- 6. Negative Security Check A: untrusted_app denied signing ---- */
    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_UNTRUSTED_APP, 1, 2000, 1, 1733330002, "untrusted");
    err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rep[4] != 0u || rep[5] != OA_VERDICT_DENY || !bytes_all_zero(rep + 96, 64)) {
        check_fail("untrusted_app was not denied");
    } else {
        microkit_dbg_puts("SEL4_NEG_UNTRUSTED_DENY_OK reason=");
        oa_dbg_u64((uint64_t)rep[6]);
        microkit_dbg_puts("\n");
    }

    /* ---- 7. Negative Security Check B: agent_vm denied metadata(0) & wallet(23194) kinds ---- */
    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_AGENT_VM, 1, 2000, 23194, 1733330003, "wallet-tx");
    err = virtio_rpc_call(req, rep, &rx_n);
    uint8_t k23194_ok = rep[4];
    uint8_t k23194_v  = rep[5];
    bool k23194_zero  = bytes_all_zero(rep + 96, 64);

    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_AGENT_VM, 1, 2000, 0, 1733330004, "profile");
    uint32_t err2 = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || err2 != OA_VIRTQ_ERR_OK ||
        k23194_ok != 0u || k23194_v != OA_VERDICT_DENY || !k23194_zero ||
        rep[4] != 0u || rep[5] != OA_VERDICT_DENY || !bytes_all_zero(rep + 96, 64)) {
        check_fail("forbidden agent_vm kinds were not denied");
    } else {
        microkit_dbg_puts("SEL4_NEG_FORBIDDEN_KIND_DENY_OK kinds=0,23194\n");
    }

    /* ---- 8. Negative Security Check C: non-host UID cannot spoof host_session ---- */
    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_HOST_SESSION, 1, 2000, 0, 1733330005, "spoof");
    err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rep[4] != 0u || rep[5] != OA_VERDICT_DENY ||
        rep[6] != OA_REASON_HOST_UID || !bytes_all_zero(rep + 96, 64)) {
        check_fail("host_session spoofing was not denied");
    } else {
        microkit_dbg_puts("SEL4_NEG_HOST_SPOOF_DENY_OK reason=host_uid_required\n");
    }

    /* ---- 9. Negative Security Check D: per-tx approval escalation & daily over-cap refusal ---- */
    build_req(req, OA_OP_SPEND, OA_DOMAIN_AGENT_VM, 1, 2000, 0, 600, "");
    err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rep[4] != 0u || rep[5] != OA_VERDICT_HUMAN || oa_get_i64_le(rep + 16) != 400) {
        check_fail("per-tx approval escalation failed");
    } else {
        microkit_dbg_puts("SEL4_NEG_SPEND_APPROVAL_OK amount_cents=600 verdict=require_human_approval\n");
    }

    build_req(req, OA_OP_SPEND, OA_DOMAIN_AGENT_VM, 1, 2000, 0, 1700, "");
    err = virtio_rpc_call(req, rep, &rx_n);
    if (err != OA_VIRTQ_ERR_OK || rep[4] != 0u || rep[5] != OA_VERDICT_DENY || oa_get_i64_le(rep + 16) != 400) {
        check_fail("over-cap spend was not denied");
    } else {
        microkit_dbg_puts("SEL4_NEG_SPEND_OVERCAP_DENY_OK amount_cents=1700 spent_still=400\n");
    }

    /* ---- 10. Negative Security Check E: malicious VirtIO rings dropped in oa_virtio PD ---- */
    {
        uint8_t *ring = (uint8_t *)guest_ring_buf;
        /* E1: self-loop descriptor cycle desc[4].next = 4 */
        write_virtq_desc(ring, OA_RING_TX_DESC_OFF, 4u, 0x0100u, 32u, OA_VIRTQ_DESC_F_NEXT, 4u);
        uint32_t s1 = g_tx_avail % OA_VIRTQ_SIZE;
        oa_put_u16_le(ring + OA_RING_TX_AVAIL_OFF + s1 * 2u, 4u);
        g_tx_avail++;
        oa_put_u32_le(ring + OA_RING_TX_AVAIL_IDX, g_tx_avail);
        __asm__ volatile("dmb ish" ::: "memory");
        uint32_t e_cyc = (uint32_t)microkit_msginfo_get_label(
            microkit_ppcall(OA_CH_GUEST_TO_VIRTIO, microkit_msginfo_new(1u, 0)));

        /* E2: OOB guest physical address (0x10000 > 8192B guest RAM) */
        write_virtq_desc(ring, OA_RING_TX_DESC_OFF, 5u, 0x10000u, 96u, 0u, 0u);
        uint32_t s2 = g_tx_avail % OA_VIRTQ_SIZE;
        oa_put_u16_le(ring + OA_RING_TX_AVAIL_OFF + s2 * 2u, 5u);
        g_tx_avail++;
        oa_put_u32_le(ring + OA_RING_TX_AVAIL_IDX, g_tx_avail);
        __asm__ volatile("dmb ish" ::: "memory");
        uint32_t e_oob = (uint32_t)microkit_msginfo_get_label(
            microkit_ppcall(OA_CH_GUEST_TO_VIRTIO, microkit_msginfo_new(1u, 0)));

        /* E3: indirect descriptor flag refused */
        write_virtq_desc(ring, OA_RING_TX_DESC_OFF, 6u, 0x0100u, 32u, OA_VIRTQ_DESC_F_INDIRECT, 0u);
        uint32_t s3 = g_tx_avail % OA_VIRTQ_SIZE;
        oa_put_u16_le(ring + OA_RING_TX_AVAIL_OFF + s3 * 2u, 6u);
        g_tx_avail++;
        oa_put_u32_le(ring + OA_RING_TX_AVAIL_IDX, g_tx_avail);
        __asm__ volatile("dmb ish" ::: "memory");
        uint32_t e_ind = (uint32_t)microkit_msginfo_get_label(
            microkit_ppcall(OA_CH_GUEST_TO_VIRTIO, microkit_msginfo_new(1u, 0)));

        if (e_cyc != OA_VIRTQ_ERR_CYCLE || e_oob != OA_VIRTQ_ERR_GUEST_OOB || e_ind != OA_VIRTQ_ERR_INDIRECT) {
            check_fail("malicious virtio ring errors mismatch");
        } else {
            microkit_dbg_puts("SEL4_NEG_VIRTIO_MALICIOUS_OK cycle_err=4 oob_err=5 indirect_err=9\n");
        }
    }

    /* ---- 11. Negative Security Check F: epoch revocation & stale epoch refusal ---- */
    /* F1: non-host UID 2000 cannot revoke */
    build_req(req, OA_OP_REVOKE_EPOCH, OA_DOMAIN_HOST_SESSION, 1, 2000, 0, 0, "");
    err = virtio_rpc_call(req, rep, &rx_n);
    bool nonhost_denied = (err == OA_VIRTQ_ERR_OK && rep[4] == 0u && rep[6] == OA_REASON_HOST_UID);

    /* F2: host UID 1000 revokes epoch 1 -> 2 */
    build_req(req, OA_OP_REVOKE_EPOCH, OA_DOMAIN_HOST_SESSION, 1, 1000, 0, 0, "");
    err = virtio_rpc_call(req, rep, &rx_n);
    bool revoked = (err == OA_VIRTQ_ERR_OK && rep[4] == 1u && oa_get_i64_le(rep + 8) == 2);

    /* F3: stale grant_epoch=1 is now immediately denied */
    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_AGENT_VM, 1, 2000, 1, 1733330006, "stale-epoch");
    err = virtio_rpc_call(req, rep, &rx_n);
    bool stale_denied = (err == OA_VIRTQ_ERR_OK && rep[4] == 0u && rep[5] == OA_VERDICT_DENY &&
                         rep[6] == OA_REASON_STALE_EPOCH && bytes_all_zero(rep + 96, 64));

    /* F4: fresh grant_epoch=2 succeeds */
    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_AGENT_VM, 2, 2000, 1, 1733330007, "epoch2-ok");
    err = virtio_rpc_call(req, rep, &rx_n);
    bool fresh_ok = (err == OA_VIRTQ_ERR_OK && rep[4] == 1u && rep[5] == OA_VERDICT_ALLOW &&
                     !bytes_all_zero(rep + 96, 64));

    if (!nonhost_denied || !revoked || !stale_denied || !fresh_ok) {
        check_fail("epoch revocation flow failed");
    } else {
        microkit_dbg_puts("SEL4_EPOCH_REVOKE_AND_STALE_DENY_OK new_epoch=2\n");
    }

    /* ---- 12. Live ARMv8 CNTPCT_EL0 Latency Benchmarks ---- */
    uint64_t freq_hz = oa_read_cntfrq();
    if (freq_hz == 0) freq_hz = 62500000ULL;

    /* Bench 1: 200 iterations of full guest -> oa_virtio (split-virtqueue) -> oa_signer (#authority policy) */
    const uint32_t ipc_iters = 200u;
    build_req(req, OA_OP_PING, OA_DOMAIN_AGENT_VM, 2, 2000, 1, 0, "bench-ping");
    /* Warmup */
    (void)virtio_rpc_call(req, rep, &rx_n);
    uint64_t t0 = oa_read_cntpct();
    for (uint32_t i = 0; i < ipc_iters; i++) {
        uint32_t b_err = virtio_rpc_call(req, rep, &rx_n);
        if (b_err != OA_VIRTQ_ERR_OK || rep[4] != 1u) {
            check_fail("bench IPC ping failed");
            break;
        }
    }
    uint64_t t1 = oa_read_cntpct();
    uint64_t ipc_ticks = t1 - t0;
    uint64_t ipc_avg_ticks = ipc_ticks / ipc_iters;
    uint64_t ipc_avg_ns = (ipc_ticks * 1000000000ULL) / (freq_hz * (uint64_t)ipc_iters);
    microkit_dbg_puts("SEL4_BENCH_IPC_VIRTIO iters=");
    oa_dbg_u64(ipc_iters);
    microkit_dbg_puts(" cntfrq_hz=");
    oa_dbg_u64(freq_hz);
    microkit_dbg_puts(" total_ticks=");
    oa_dbg_u64(ipc_ticks);
    microkit_dbg_puts(" avg_ticks=");
    oa_dbg_u64(ipc_avg_ticks);
    microkit_dbg_puts(" avg_ns=");
    oa_dbg_u64(ipc_avg_ns);
    microkit_dbg_puts("\n");

    /* Bench 2: 5 iterations of full end-to-end constant-time BIP-340 Schnorr signing over VirtIO + seL4 PPC */
    const uint32_t sign_iters = 5u;
    build_req(req, OA_OP_SIGN_NOSTR, OA_DOMAIN_AGENT_VM, 2, 2000, 1, 1733330010, "bench-bip340");
    uint64_t s0 = oa_read_cntpct();
    for (uint32_t i = 0; i < sign_iters; i++) {
        uint32_t s_err = virtio_rpc_call(req, rep, &rx_n);
        if (s_err != OA_VIRTQ_ERR_OK || rep[4] != 1u) {
            check_fail("bench BIP-340 sign failed");
            break;
        }
    }
    uint64_t s1 = oa_read_cntpct();
    uint64_t sign_ticks = s1 - s0;
    uint64_t sign_avg_ticks = sign_ticks / sign_iters;
    uint64_t sign_avg_us = (sign_ticks * 1000000ULL) / (freq_hz * (uint64_t)sign_iters);
    microkit_dbg_puts("SEL4_BENCH_SIGN_BIP340 iters=");
    oa_dbg_u64(sign_iters);
    microkit_dbg_puts(" total_ticks=");
    oa_dbg_u64(sign_ticks);
    microkit_dbg_puts(" avg_ticks=");
    oa_dbg_u64(sign_avg_ticks);
    microkit_dbg_puts(" avg_us=");
    oa_dbg_u64(sign_avg_us);
    microkit_dbg_puts("\n");

    if (g_failures == 0u) {
        microkit_dbg_puts("SEL4_PROTOTYPE_PASS\n");
    } else {
        microkit_dbg_puts("SEL4_PROTOTYPE_FAIL failures=");
        oa_dbg_u64(g_failures);
        microkit_dbg_puts("\n");
    }
}

void notified(microkit_channel ch) {
    (void)ch;
}
