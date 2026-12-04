/* Firm reason: 1 (seL4 Microkit protection-domain entry shim for freestanding Coax oa_signer; zero libc) */
#include <stdint.h>
#include <stddef.h>
#include <microkit.h>
#include "oa_rpc_abi.h"
#include "freestanding_rt.h"

/* Patched by Microkit SDF <map mr="virtio_signer_ipc" ... setvar_vaddr="signer_ipc_buf" /> */
uintptr_t signer_ipc_buf;

/* Freestanding Coax exports from research/sel4/oa_signer_core.coax */
extern uint32_t oa_signer_init(
    coax_v_u8 vault,
    coax_v_u8 seed,
    int64_t host_uid,
    int64_t per_tx_cap_cents,
    int64_t daily_cap_cents);

extern uint32_t oa_signer_handle_rpc(
    coax_v_u8 vault,
    coax_v_u8 req,
    coax_v_u8 rep);

/*
 * Private vault state holding the 32-byte secp256k1 signing scalar and HMAC token key.
 * Lives exclusively in oa_signer.elf's private .bss address space: neither oa_virtio
 * nor guest_client has any page-table mapping or seL4 capability to this memory.
 */
static uint8_t g_vault[192] __attribute__((aligned(16)));
static uint64_t g_rpc_count = 0;

void init(void) {
    /* Deterministic prototype seed for reproducible live BIP-340 signature verification.
     * Production hardware builds mix TPM2/RNDR hardware entropy at first boot. */
    uint8_t seed[32];
    for (uint32_t i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(0xA5u ^ (i * 11u + 7u));
    }

    coax_v_u8 v_vault = { .data = g_vault, .count = (int64_t)sizeof(g_vault) };
    coax_v_u8 v_seed  = { .data = seed,    .count = 32 };

    uint32_t ok = oa_signer_init(
        v_vault,
        v_seed,
        1000,   /* host_uid */
        500,    /* per_tx_cap_cents ($5.00) */
        2000    /* daily_cap_cents ($20.00) */
    );

    /* Erase temporary seed buffer on stack immediately after vault derivation. */
    for (volatile uint32_t i = 0; i < 32; i++) {
        ((volatile uint8_t *)seed)[i] = 0;
    }

    if (ok != 1u) {
        microkit_dbg_puts("OA_SIGNER|ERROR init failed\n");
        return;
    }

    microkit_dbg_puts("OA_SIGNER|INIT ready pubkey=");
    oa_dbg_hex_bytes(&g_vault[32], 32);
    microkit_dbg_puts(" epoch=1 key_vaddr=");
    oa_dbg_hex64((uint64_t)(uintptr_t)&g_vault[0]);
    microkit_dbg_puts(" ipc_vaddr=");
    oa_dbg_hex64((uint64_t)signer_ipc_buf);
    microkit_dbg_puts("\n");
}

void notified(microkit_channel ch) {
    microkit_dbg_puts("OA_SIGNER|WARN unexpected notification ch=");
    oa_dbg_u64((uint64_t)ch);
    microkit_dbg_puts("\n");
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo) {
    (void)msginfo;
    if (ch != OA_CH_SIGNER_FROM_VIRTIO) {
        return microkit_msginfo_new(0, 0);
    }

    volatile oa_signer_ipc_t *ipc = (volatile oa_signer_ipc_t *)signer_ipc_buf;
    uint32_t req_len = ipc->req_len;
    if (req_len > sizeof(ipc->req_buf)) {
        ipc->rep_len = 0;
        return microkit_msginfo_new(0, 0);
    }

    uint8_t local_req[OA_RPC_REQ_BYTES];
    uint8_t local_rep[OA_RPC_REP_BYTES];
    uint32_t copy_len = req_len < OA_RPC_REQ_BYTES ? req_len : OA_RPC_REQ_BYTES;
    for (uint32_t i = 0; i < copy_len; i++) {
        local_req[i] = ipc->req_buf[i];
    }

    coax_v_u8 v_vault = { .data = g_vault,   .count = (int64_t)sizeof(g_vault) };
    coax_v_u8 v_req   = { .data = local_req, .count = (int64_t)copy_len };
    coax_v_u8 v_rep   = { .data = local_rep, .count = (int64_t)OA_RPC_REP_BYTES };

    uint32_t rep_len = oa_signer_handle_rpc(v_vault, v_req, v_rep);
    g_rpc_count++;

    if (rep_len > sizeof(ipc->rep_buf)) {
        rep_len = 0;
    }
    for (uint32_t i = 0; i < rep_len; i++) {
        ipc->rep_buf[i] = local_rep[i];
    }
    ipc->rep_len = rep_len;
    __asm__ volatile("dmb ish" ::: "memory");

    microkit_mr_set(0, (seL4_Word)rep_len);
    return microkit_msginfo_new(rep_len > 0 ? 1u : 0u, 1u);
}
