/* Firm reason: 1 (freestanding binary ABI & shared-memory ring layout across seL4 Microkit protection domains; zero libc) */
#ifndef OA_SEL4_RPC_ABI_H
#define OA_SEL4_RPC_ABI_H

#include <stdint.h>

/* ---- Binary RPC framing constants (matched byte-for-byte in oa_signer_core.coax) ---- */

#define OA_RPC_MAGIC            0x4F415331u /* "OAS1" */
#define OA_RPC_VERSION          1u
#define OA_RPC_REQ_BYTES        96u
#define OA_RPC_REP_BYTES        192u
#define OA_RPC_MAX_PAYLOAD      52u

/* Signer operations (aligned with core/hal/signer_ops.coax SignerOp) */
#define OA_OP_PUBKEY            1u
#define OA_OP_SIGN_NOSTR        2u
#define OA_OP_SPEND             3u
#define OA_OP_MINT_TOKEN        4u
#define OA_OP_REVOKE_EPOCH      6u
#define OA_OP_PING              7u

/* Trust domains (aligned with core/policy/signer-policy.coax DomainKind) */
#define OA_DOMAIN_HOST_SESSION  0u
#define OA_DOMAIN_AGENT_VM      1u
#define OA_DOMAIN_PYLON_VM      2u
#define OA_DOMAIN_UNTRUSTED_APP 3u

/* Policy verdicts (aligned with core/policy/signer-policy.coax SignerVerdict) */
#define OA_VERDICT_DENY         0u
#define OA_VERDICT_ALLOW        1u
#define OA_VERDICT_HUMAN        2u

/* Reason codes */
#define OA_REASON_OK            0u
#define OA_REASON_BAD_FRAME     1u
#define OA_REASON_STALE_EPOCH   2u
#define OA_REASON_KIND_DENIED   3u
#define OA_REASON_HOST_UID      4u
#define OA_REASON_SPEND_DENIED  5u
#define OA_REASON_HUMAN_NEEDED  6u
#define OA_REASON_SIGN_FAILED   7u
#define OA_REASON_TOKEN_DENIED  8u
#define OA_REASON_UNKNOWN_OP    9u

/* VirtIO 1.2 descriptor flags (aligned with linux/vmm/oa-virtio-console.coax) */
#define OA_VIRTQ_SIZE           8u
#define OA_VIRTQ_DESC_F_NEXT    1u
#define OA_VIRTQ_DESC_F_WRITE   2u
#define OA_VIRTQ_DESC_F_INDIRECT 4u

/* VirtIO error codes (aligned with linux/vmm/oa-virtio-console.coax VirtqErr) */
#define OA_VIRTQ_ERR_OK         0u
#define OA_VIRTQ_ERR_CYCLE      4u
#define OA_VIRTQ_ERR_GUEST_OOB  5u
#define OA_VIRTQ_ERR_INDIRECT   9u

/*
 * Shared memory region 1: guest_virtio_ring (64 KiB mapped ONLY into guest_client & oa_virtio).
 * Fixed little-endian layout parsed directly by pure Coax (oa_virtio_pd.coax -> oa-virtio-console.coax):
 *   Offset     Size  Field
 *   0x0000     4     tx_avail_idx (u32 LE)
 *   0x0004     4     tx_used_idx  (u32 LE)
 *   0x0008     4     rx_avail_idx (u32 LE)
 *   0x000C     4     rx_used_idx  (u32 LE)
 *   0x0010   128     tx_desc[8]   (8 x 16B standard VirtIO 1.2 virtq_desc LE)
 *   0x0090    16     tx_avail_ring[8] (u16 LE)
 *   0x00A0    64     tx_used_ring[8]  (8 x {u32 id, u32 len} LE)
 *   0x00E0   128     rx_desc[8]   (8 x 16B standard VirtIO 1.2 virtq_desc LE)
 *   0x0160    16     rx_avail_ring[8] (u16 LE)
 *   0x0170    64     rx_used_ring[8]  (8 x {u32 id, u32 len} LE)
 *   0x01B0    80     reserved / padding to 0x0200
 *   0x0200  8192     guest_ram[8192] (bounded guest DMA buffer)
 */
#define OA_RING_TOTAL_BYTES     0x2200u
#define OA_RING_TX_AVAIL_IDX    0x0000u
#define OA_RING_TX_USED_IDX     0x0004u
#define OA_RING_RX_AVAIL_IDX    0x0008u
#define OA_RING_RX_USED_IDX     0x000Cu
#define OA_RING_TX_DESC_OFF     0x0010u
#define OA_RING_TX_AVAIL_OFF    0x0090u
#define OA_RING_TX_USED_OFF     0x00A0u
#define OA_RING_RX_DESC_OFF     0x00E0u
#define OA_RING_RX_AVAIL_OFF    0x0160u
#define OA_RING_RX_USED_OFF     0x0170u
#define OA_RING_GUEST_RAM_OFF   0x0200u
#define OA_RING_GUEST_RAM_BYTES 8192u

/*
 * Shared memory region 2: virtio_signer_ipc (16 KiB mapped ONLY into oa_virtio & oa_signer).
 * guest_client has ZERO capability or page-table mapping to this region.
 */
typedef struct {
    uint32_t req_len;
    uint32_t rep_len;
    uint8_t  req_buf[1024];
    uint8_t  rep_buf[1024];
} oa_signer_ipc_t;

/* Channel IDs declared in openagents_sel4.system */
#define OA_CH_GUEST_TO_VIRTIO   0u
#define OA_CH_VIRTIO_FROM_GUEST 0u
#define OA_CH_VIRTIO_TO_SIGNER  1u
#define OA_CH_SIGNER_FROM_VIRTIO 0u

/* Coax slice view layout matching `coax header` ABI for `[] u8` */
typedef struct {
    uint8_t *data;
    int64_t  count;
} coax_v_u8;

/* Little-endian helpers for C shims */
static inline void oa_put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void oa_put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void oa_put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
    }
}

static inline uint32_t oa_get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0]
        | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16)
        | ((uint32_t)p[3] << 24);
}

static inline int64_t oa_get_i64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (i * 8);
    }
    return (int64_t)v;
}

#endif /* OA_SEL4_RPC_ABI_H */
