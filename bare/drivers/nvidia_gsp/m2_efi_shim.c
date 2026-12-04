/* Firm reason: 1 (freestanding UEFI PE32+ BSS arena provider bridging bare/boot/efi_entry.c to Coax M2 GPU rehearsal; zero libc) */
#include <stddef.h>
#include <stdint.h>
#include "m2_rehearsal.h"

/* Static 4 KiB-aligned BSS arenas keep UEFI stack footprint tiny (< 8 KiB on OVMF). */
static uint8_t  g_rom_buf[4096]       __attribute__((aligned(4096)));
static uint8_t  g_elf_buf[512]        __attribute__((aligned(64)));
static uint8_t  g_radix_arena[16384]  __attribute__((aligned(4096)));
static uint64_t g_radix_frames[513]   __attribute__((aligned(64)));
static uint8_t  g_tx_q[0x40000]       __attribute__((aligned(4096)));
static uint8_t  g_peer_q[0x40000]     __attribute__((aligned(4096)));
static uint8_t  g_wire_a[65536]       __attribute__((aligned(4096)));
static uint8_t  g_wire_b[65536]       __attribute__((aligned(4096)));
static uint8_t  g_frag_payload[131072] __attribute__((aligned(4096)));
static uint8_t  g_gmmu_tables[65536]  __attribute__((aligned(4096)));

/* Called by bare/boot/efi_entry.c after ExitBootServices + GDT/IDT + SSE enable. */
uint32_t oa_bare_main(
    uint32_t gop_w,
    uint32_t gop_h,
    uint32_t gop_stride,
    uint32_t gop_fmt,
    uint64_t gop_base,
    uint32_t acpi_ok,
    uint32_t mcfg_ok,
    uint32_t pcie_funcs,
    uint64_t cr3,
    uint64_t ia32_pat,
    uint32_t test_trap) {
  (void)gop_w;
  (void)gop_h;
  (void)gop_stride;
  (void)gop_fmt;
  (void)gop_base;
  (void)acpi_ok;
  (void)mcfg_ok;
  (void)test_trap;

  return oa_m2_rehearsal_run(
      cr3,
      ia32_pat,
      pcie_funcs,
      (coax_v_u8){g_rom_buf, (int64_t)sizeof(g_rom_buf)},
      (coax_v_u8){g_elf_buf, (int64_t)sizeof(g_elf_buf)},
      (coax_v_u8){g_radix_arena, (int64_t)sizeof(g_radix_arena)},
      (coax_v_u64){g_radix_frames, (int64_t)(sizeof(g_radix_frames) / sizeof(g_radix_frames[0]))},
      (coax_v_u8){g_tx_q, (int64_t)sizeof(g_tx_q)},
      (coax_v_u8){g_peer_q, (int64_t)sizeof(g_peer_q)},
      (coax_v_u8){g_wire_a, (int64_t)sizeof(g_wire_a)},
      (coax_v_u8){g_wire_b, (int64_t)sizeof(g_wire_b)},
      (coax_v_u8){g_frag_payload, (int64_t)sizeof(g_frag_payload)},
      (coax_v_u8){g_gmmu_tables, (int64_t)sizeof(g_gmmu_tables)});
}
