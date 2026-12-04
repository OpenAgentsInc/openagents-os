/* Firm reason: 1 (seL4 Microkit protection-domain entry shim for freestanding Coax oa_virtio; zero libc) */
#include <stdint.h>
#include <stddef.h>
#include <microkit.h>
#include "oa_rpc_abi.h"
#include "freestanding_rt.h"

/* Patched by Microkit SDF <map ... setvar_vaddr="..." /> */
uintptr_t guest_ring_buf;
uintptr_t signer_ipc_buf;

/* Freestanding Coax exports from research/sel4/oa_virtio_pd.coax (wrapping linux/vmm/oa-virtio-console.coax) */
extern uint32_t oa_virtio_init(coax_v_u8 vstate);
extern uint32_t oa_virtio_pop_tx(coax_v_u8 vstate, coax_v_u8 ring, coax_v_u8 tx_out);
extern uint32_t oa_virtio_deliver_rx(coax_v_u8 vstate, coax_v_u8 ring, coax_v_u8 payload, uint32_t payload_len);
extern uint32_t oa_virtio_dropped_count(coax_v_u8 vstate);

static uint8_t g_vstate[64] __attribute__((aligned(16)));
static uint8_t g_tx_frame[1024] __attribute__((aligned(16)));
static uint8_t g_rx_frame[1024] __attribute__((aligned(16)));

void init(void) {
    coax_v_u8 v_state = { .data = g_vstate, .count = (int64_t)sizeof(g_vstate) };
    uint32_t rc = oa_virtio_init(v_state);
    if (rc != 0u) {
        microkit_dbg_puts("OA_VIRTIO|ERROR init failed rc=");
        oa_dbg_u64((uint64_t)rc);
        microkit_dbg_puts("\n");
        return;
    }
    microkit_dbg_puts("OA_VIRTIO|INIT ready queue_size=8 guest_ring=");
    oa_dbg_hex64((uint64_t)guest_ring_buf);
    microkit_dbg_puts(" signer_ipc=");
    oa_dbg_hex64((uint64_t)signer_ipc_buf);
    microkit_dbg_puts("\n");
}

void notified(microkit_channel ch) {
    microkit_dbg_puts("OA_VIRTIO|WARN unexpected notification ch=");
    oa_dbg_u64((uint64_t)ch);
    microkit_dbg_puts("\n");
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo) {
    (void)msginfo;
    if (ch != OA_CH_VIRTIO_FROM_GUEST) {
        return microkit_msginfo_new(1u, 0);
    }

    __asm__ volatile("dmb ish" ::: "memory");

    coax_v_u8 v_state = { .data = g_vstate, .count = (int64_t)sizeof(g_vstate) };
    coax_v_u8 v_ring  = { .data = (uint8_t *)guest_ring_buf, .count = (int64_t)OA_RING_TOTAL_BYTES };
    coax_v_u8 v_tx    = { .data = g_tx_frame, .count = (int64_t)sizeof(g_tx_frame) };

    /* 1. Validate & pop guest TX descriptor chain via pure Coax oa-virtio-console.coax */
    uint32_t tx_rc = oa_virtio_pop_tx(v_state, v_ring, v_tx);
    uint32_t tx_err = tx_rc >> 16;
    uint32_t tx_len = tx_rc & 0xFFFFu;
    if (tx_err != OA_VIRTQ_ERR_OK) {
        /* Malicious or corrupt ring frame dropped cleanly before ever contacting oa_signer! */
        return microkit_msginfo_new(tx_err, 0);
    }

    /* 2. Copy validated frame into dedicated virtio_signer_ipc page and PPC oa_signer PD */
    volatile oa_signer_ipc_t *ipc = (volatile oa_signer_ipc_t *)signer_ipc_buf;
    ipc->req_len = tx_len;
    for (uint32_t i = 0; i < tx_len; i++) {
        ipc->req_buf[i] = g_tx_frame[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");

    microkit_msginfo srep = microkit_ppcall(OA_CH_VIRTIO_TO_SIGNER, microkit_msginfo_new(1u, 0));
    __asm__ volatile("dmb ish" ::: "memory");

    uint32_t rep_ok  = (uint32_t)microkit_msginfo_get_label(srep);
    uint32_t rep_len = ipc->rep_len;
    if (rep_ok == 0u || rep_len == 0u || rep_len > sizeof(g_rx_frame)) {
        return microkit_msginfo_new(10u, 0);
    }
    for (uint32_t i = 0; i < rep_len; i++) {
        g_rx_frame[i] = ipc->rep_buf[i];
    }

    /* 3. Scatter signer reply into validated guest RX writable descriptor chain */
    coax_v_u8 v_rx = { .data = g_rx_frame, .count = (int64_t)sizeof(g_rx_frame) };
    uint32_t rx_rc = oa_virtio_deliver_rx(v_state, v_ring, v_rx, rep_len);
    uint32_t rx_err = rx_rc >> 16;
    uint32_t rx_written = rx_rc & 0xFFFFu;
    __asm__ volatile("dmb ish" ::: "memory");

    if (rx_err != OA_VIRTQ_ERR_OK) {
        return microkit_msginfo_new(rx_err, 0);
    }
    microkit_mr_set(0, (seL4_Word)rx_written);
    return microkit_msginfo_new(OA_VIRTQ_ERR_OK, 1u);
}
