/* Firm reason: 6 (freestanding zero-libc Realtek RTL8125 2.5GbE PCIe NIC driver implementation) */
#include "rtl8125_driver.h"
#include <stddef.h>

#ifdef RTL8125_TEST_MMIO
static Rtl8125TestMmioOps g_test_ops;

void rtl8125_set_test_mmio(const Rtl8125TestMmioOps *ops) {
  if (ops) g_test_ops = *ops;
}

static inline uint8_t rtl_r8(uint64_t b, uint32_t o) { return g_test_ops.r8(b, o); }
static inline void rtl_w8(uint64_t b, uint32_t o, uint8_t v) { g_test_ops.w8(b, o, v); }
static inline void rtl_w16(uint64_t b, uint32_t o, uint16_t v) { g_test_ops.w16(b, o, v); }
static inline uint32_t rtl_r32(uint64_t b, uint32_t o) { return g_test_ops.r32(b, o); }
static inline void rtl_w32(uint64_t b, uint32_t o, uint32_t v) { g_test_ops.w32(b, o, v); }
static inline void rtl_mfence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void rtl_pause(void) {}
#else
static inline uint8_t rtl_r8(uint64_t b, uint32_t o) { return *(volatile uint8_t *)(uintptr_t)(b + o); }
static inline void rtl_w8(uint64_t b, uint32_t o, uint8_t v) { *(volatile uint8_t *)(uintptr_t)(b + o) = v; }
static inline void rtl_w16(uint64_t b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(uintptr_t)(b + o) = v; }
static inline uint32_t rtl_r32(uint64_t b, uint32_t o) { return *(volatile uint32_t *)(uintptr_t)(b + o); }
static inline void rtl_w32(uint64_t b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(uintptr_t)(b + o) = v; }
static inline void rtl_mfence(void) { __asm__ volatile("mfence" ::: "memory"); }
static inline void rtl_pause(void) { __asm__ volatile("pause" ::: "memory"); }
#endif

static uint64_t    g_rtl_mmio = 0;
static uint32_t    g_rtl_ready = 0;
static uint32_t    g_rtl_rx_cur = 0;
static uint32_t    g_rtl_tx_cur = 0;
static uint8_t     g_rtl_mac[6];

/* 256-byte aligned RX and TX descriptor rings (4 KiB page aligned satisfies 256 B requirement) */
static Rtl8125Desc g_rtl_rx_ring[RTL8125_NUM_RX] __attribute__((aligned(4096)));
static Rtl8125Desc g_rtl_tx_ring[RTL8125_NUM_TX] __attribute__((aligned(4096)));
static uint8_t     g_rtl_rx_buf[RTL8125_NUM_RX][RTL8125_BUF_SZ] __attribute__((aligned(4096)));
static uint8_t     g_rtl_tx_buf[RTL8125_NUM_TX][RTL8125_BUF_SZ] __attribute__((aligned(4096)));

uint32_t rtl8125_init_mmio(uint64_t mmio_base, uint8_t out_mac[6]) {
  g_rtl_ready = 0;
  if (!mmio_base) return 0U;
  g_rtl_mmio = mmio_base;

  /* 1. Mask and acknowledge all interrupts (pure polled Ring-0 operation). */
  rtl_w32(mmio_base, RTL8125_REG_IMR, 0U);
  rtl_w32(mmio_base, RTL8125_REG_ISR, 0xFFFFFFFFU);

  /* 2. Soft reset NIC via CR.RST (bit 4) and wait for hardware clear. */
  rtl_w8(mmio_base, RTL8125_REG_CR, RTL8125_CR_RST);
  uint32_t reset_done = 0U;
  for (uint32_t spin = 0; spin < 200000U; spin++) {
    if ((rtl_r8(mmio_base, RTL8125_REG_CR) & RTL8125_CR_RST) == 0U) {
      reset_done = 1U;
      break;
    }
    rtl_pause();
  }
  if (!reset_done) return 0U;

  /* 3. Read hardware 6-byte MAC from IDR0..IDR5. */
  uint32_t idr0 = rtl_r32(mmio_base, RTL8125_REG_IDR0);
  uint32_t idr4 = rtl_r32(mmio_base, RTL8125_REG_IDR4);
  g_rtl_mac[0] = (uint8_t)(idr0 & 0xFFU);
  g_rtl_mac[1] = (uint8_t)((idr0 >> 8) & 0xFFU);
  g_rtl_mac[2] = (uint8_t)((idr0 >> 16) & 0xFFU);
  g_rtl_mac[3] = (uint8_t)((idr0 >> 24) & 0xFFU);
  g_rtl_mac[4] = (uint8_t)(idr4 & 0xFFU);
  g_rtl_mac[5] = (uint8_t)((idr4 >> 8) & 0xFFU);
  if (out_mac) {
    for (uint32_t i = 0; i < 6U; i++) out_mac[i] = g_rtl_mac[i];
  }

  /* 4. Populate 32-entry RX and TX descriptor rings with OWN/EOR wrap flags. */
  for (uint32_t i = 0; i < RTL8125_NUM_RX; i++) {
    uint32_t flags = RTL8125_DESC_OWN | RTL8125_BUF_SZ;
    if (i + 1U == RTL8125_NUM_RX) flags |= RTL8125_DESC_EOR;
    g_rtl_rx_ring[i].opts1 = flags;
    g_rtl_rx_ring[i].opts2 = 0U;
    g_rtl_rx_ring[i].addr = (uint64_t)(uintptr_t)g_rtl_rx_buf[i];
  }
  for (uint32_t i = 0; i < RTL8125_NUM_TX; i++) {
    uint32_t flags = (i + 1U == RTL8125_NUM_TX) ? RTL8125_DESC_EOR : 0U;
    g_rtl_tx_ring[i].opts1 = flags;
    g_rtl_tx_ring[i].opts2 = 0U;
    g_rtl_tx_ring[i].addr = (uint64_t)(uintptr_t)g_rtl_tx_buf[i];
  }
  g_rtl_rx_cur = 0U;
  g_rtl_tx_cur = 0U;
  rtl_mfence();

  /* 5. Unlock EEPROM/config registers, program RDSAR/TNPDS/RMS/MTPS/TCR/RCR, re-lock. */
  rtl_w8(mmio_base, RTL8125_REG_CFG9346, 0xC0U);

  uint64_t rx_pa = (uint64_t)(uintptr_t)g_rtl_rx_ring;
  uint64_t tx_pa = (uint64_t)(uintptr_t)g_rtl_tx_ring;
  rtl_w32(mmio_base, RTL8125_REG_RDSAR_LO, (uint32_t)(rx_pa & 0xFFFFFFFFULL));
  rtl_w32(mmio_base, RTL8125_REG_RDSAR_HI, (uint32_t)(rx_pa >> 32));
  rtl_w32(mmio_base, RTL8125_REG_TNPDS_LO, (uint32_t)(tx_pa & 0xFFFFFFFFULL));
  rtl_w32(mmio_base, RTL8125_REG_TNPDS_HI, (uint32_t)(tx_pa >> 32));

  rtl_w16(mmio_base, RTL8125_REG_RMS, (uint16_t)RTL8125_BUF_SZ);
  rtl_w8(mmio_base, RTL8125_REG_MTPS, 0x3BU); /* Max TX packet size (>= 1536 B) */
  rtl_w32(mmio_base, RTL8125_REG_MAR0, 0xFFFFFFFFU);
  rtl_w32(mmio_base, RTL8125_REG_MAR4, 0xFFFFFFFFU);

  /* Enable Receiver & Transmitter before programming TCR/RCR (Realtek recommendation). */
  rtl_w8(mmio_base, RTL8125_REG_CR, RTL8125_CR_RE | RTL8125_CR_TE);
  /* TCR: IFG normal (3 << 24) | Max DMA burst unlimited (7 << 8) */
  rtl_w32(mmio_base, RTL8125_REG_TCR, (3U << 24) | (7U << 8));
  /* RCR: RXFTH unlimited (7 << 13) | MXDMA unlimited (7 << 8) | AB|AM|APM|AAP (0x0F) */
  rtl_w32(mmio_base, RTL8125_REG_RCR, (7U << 13) | (7U << 8) | 0x0FU);

  rtl_w8(mmio_base, RTL8125_REG_CFG9346, 0x00U);
  rtl_w32(mmio_base, RTL8125_REG_ISR, 0xFFFFFFFFU);
  rtl_mfence();

  g_rtl_ready = 1U;
  return 1U;
}

uint32_t rtl8125_link_mbps(void) {
  if (!g_rtl_ready) return 0U;
  uint8_t st = rtl_r8(g_rtl_mmio, RTL8125_REG_PHYSTATUS);
  if ((st & 0x02U) == 0U) return 0U;
  if (st & 0x40U) return 2500U;
  if (st & 0x10U) return 1000U;
  if (st & 0x08U) return 100U;
  if (st & 0x04U) return 10U;
  return 0U;
}

uint32_t rtl8125_rx_poll(uint8_t *dst, uint32_t cap) {
  if (!g_rtl_ready || !dst || cap == 0U) return 0U;
  uint32_t idx = g_rtl_rx_cur;
  volatile Rtl8125Desc *d = &g_rtl_rx_ring[idx];
  rtl_mfence();
  uint32_t o1 = d->opts1;
  if ((o1 & RTL8125_DESC_OWN) != 0U) return 0U; /* Still owned by NIC */

  uint32_t flen = o1 & 0x3FFFU;
  if (flen > 4U) flen -= 4U; /* Strip 4-byte Ethernet CRC/FCS */
  if (flen > cap) flen = cap;
  if (flen > RTL8125_BUF_SZ) flen = RTL8125_BUF_SZ;

  const uint8_t *src = g_rtl_rx_buf[idx];
  for (uint32_t i = 0; i < flen; i++) dst[i] = src[i];

  /* Recycle RX descriptor back to NIC with OWN (and EOR on final slot). */
  uint32_t rearm = RTL8125_DESC_OWN | RTL8125_BUF_SZ;
  if (idx + 1U == RTL8125_NUM_RX) rearm |= RTL8125_DESC_EOR;
  d->opts2 = 0U;
  d->addr = (uint64_t)(uintptr_t)g_rtl_rx_buf[idx];
  rtl_mfence();
  d->opts1 = rearm;
  rtl_mfence();

  g_rtl_rx_cur = (idx + 1U == RTL8125_NUM_RX) ? 0U : (idx + 1U);
  return flen;
}

uint32_t rtl8125_tx_send(const uint8_t *frame, uint32_t len) {
  if (!g_rtl_ready || !frame || len == 0U || len > 1514U) return 0U;
  uint32_t idx = g_rtl_tx_cur;
  volatile Rtl8125Desc *d = &g_rtl_tx_ring[idx];

  for (uint32_t spin = 0; spin < 200000U; spin++) {
    if ((d->opts1 & RTL8125_DESC_OWN) == 0U) break;
    rtl_pause();
  }
  if ((d->opts1 & RTL8125_DESC_OWN) != 0U) return 0U;

  uint8_t *dst = g_rtl_tx_buf[idx];
  for (uint32_t i = 0; i < len; i++) dst[i] = frame[i];
  uint32_t wire_len = (len < 60U) ? 60U : len;
  for (uint32_t i = len; i < wire_len; i++) dst[i] = 0U;

  uint32_t flags = RTL8125_DESC_OWN | RTL8125_DESC_FS | RTL8125_DESC_LS | wire_len;
  if (idx + 1U == RTL8125_NUM_TX) flags |= RTL8125_DESC_EOR;

  d->addr = (uint64_t)(uintptr_t)dst;
  d->opts2 = 0U;
  rtl_mfence();
  d->opts1 = flags;
  rtl_mfence();

  g_rtl_tx_cur = (idx + 1U == RTL8125_NUM_TX) ? 0U : (idx + 1U);

  /* Ring RTL8125 Normal Priority Queue TX doorbell (TPPoll 0x90 bit 0). */
  rtl_w8(g_rtl_mmio, RTL8125_REG_TPPOLL, 0x01U);

  for (uint32_t spin = 0; spin < 200000U; spin++) {
    if ((d->opts1 & RTL8125_DESC_OWN) == 0U) return 1U;
    rtl_pause();
  }
  return 1U;
}
