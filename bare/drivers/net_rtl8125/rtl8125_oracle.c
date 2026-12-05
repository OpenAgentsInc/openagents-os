/* Firm reason: 5 (deterministic host MMIO & DMA descriptor-ring oracle harness verifying Realtek RTL8125 2.5GbE driver init, MAC parse, link decode, TX doorbell & RX ring wrap) */
#ifndef RTL8125_TEST_MMIO
#define RTL8125_TEST_MMIO
#endif
#include "rtl8125_driver.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIM_MMIO_BASE 0xFEA00000ULL

static uint8_t  g_regs[256];
static uint32_t g_reset_polls = 0;
static uint32_t g_reset_count = 0;
static uint32_t g_tx_doorbells = 0;
static uint32_t g_tx_hw_idx = 0;
static uint32_t g_tx_captured = 0;
static uint32_t g_tx_eor_seen = 0;
static uint8_t  g_last_tx[1600];
static uint32_t g_last_tx_len = 0;

static uint64_t sim_read_u64_reg(uint32_t lo_off, uint32_t hi_off) {
  uint32_t lo = 0, hi = 0;
  memcpy(&lo, &g_regs[lo_off], 4);
  memcpy(&hi, &g_regs[hi_off], 4);
  return (uint64_t)lo | ((uint64_t)hi << 32);
}

static void sim_process_tx_ring(void) {
  uint64_t tnpds = sim_read_u64_reg(RTL8125_REG_TNPDS_LO, RTL8125_REG_TNPDS_HI);
  if (!tnpds) return;
  Rtl8125Desc *ring = (Rtl8125Desc *)(uintptr_t)tnpds;
  while (1) {
    Rtl8125Desc *d = &ring[g_tx_hw_idx];
    if ((d->opts1 & RTL8125_DESC_OWN) == 0U) break;
    if ((d->opts1 & RTL8125_DESC_FS) == 0U || (d->opts1 & RTL8125_DESC_LS) == 0U) {
      fprintf(stderr, "FAIL: TX desc %u missing FS/LS\n", g_tx_hw_idx);
      exit(1);
    }
    uint32_t flen = d->opts1 & 0x3FFFU;
    if (flen < 60U || flen > 1514U) {
      fprintf(stderr, "FAIL: TX desc %u bad wire len %u\n", g_tx_hw_idx, flen);
      exit(1);
    }
    const uint8_t *buf = (const uint8_t *)(uintptr_t)d->addr;
    memcpy(g_last_tx, buf, flen);
    g_last_tx_len = flen;
    g_tx_captured++;
    int is_eor = (d->opts1 & RTL8125_DESC_EOR) != 0U;
    if (g_tx_hw_idx + 1U == RTL8125_NUM_TX && !is_eor) {
      fprintf(stderr, "FAIL: final TX desc missing EOR\n");
      exit(1);
    }
    if (g_tx_hw_idx + 1U < RTL8125_NUM_TX && is_eor) {
      fprintf(stderr, "FAIL: non-final TX desc %u has EOR\n", g_tx_hw_idx);
      exit(1);
    }
    if (is_eor) g_tx_eor_seen++;
    d->opts1 &= ~RTL8125_DESC_OWN;
    g_tx_hw_idx = is_eor ? 0U : (g_tx_hw_idx + 1U);
  }
}

static uint8_t sim_r8(uint64_t base, uint32_t off) {
  if (base != SIM_MMIO_BASE || off >= sizeof(g_regs)) { fprintf(stderr, "FAIL: bad r8\n"); exit(1); }
  if (off == RTL8125_REG_CR && (g_regs[off] & RTL8125_CR_RST)) {
    g_reset_polls++;
    if (g_reset_polls >= 2U) g_regs[off] &= (uint8_t)~RTL8125_CR_RST;
  }
  return g_regs[off];
}

static void sim_w8(uint64_t base, uint32_t off, uint8_t v) {
  if (base != SIM_MMIO_BASE || off >= sizeof(g_regs)) { fprintf(stderr, "FAIL: bad w8\n"); exit(1); }
  g_regs[off] = v;
  if (off == RTL8125_REG_CR && (v & RTL8125_CR_RST)) {
    g_reset_count++;
    g_reset_polls = 0;
  } else if (off == RTL8125_REG_TPPOLL && (v & 0x01U)) {
    g_tx_doorbells++;
    sim_process_tx_ring();
    g_regs[off] = 0;
  }
}

static uint16_t sim_r16(uint64_t base, uint32_t off) {
  if (base != SIM_MMIO_BASE || off + 2 > sizeof(g_regs)) { fprintf(stderr, "FAIL: bad r16\n"); exit(1); }
  uint16_t v = 0;
  memcpy(&v, &g_regs[off], 2);
  return v;
}

static void sim_w16(uint64_t base, uint32_t off, uint16_t v) {
  if (base != SIM_MMIO_BASE || off + 2 > sizeof(g_regs)) { fprintf(stderr, "FAIL: bad w16\n"); exit(1); }
  memcpy(&g_regs[off], &v, 2);
}

static uint32_t sim_r32(uint64_t base, uint32_t off) {
  if (base != SIM_MMIO_BASE || off + 4 > sizeof(g_regs)) { fprintf(stderr, "FAIL: bad r32\n"); exit(1); }
  uint32_t v = 0;
  memcpy(&v, &g_regs[off], 4);
  return v;
}

static void sim_w32(uint64_t base, uint32_t off, uint32_t v) {
  if (base != SIM_MMIO_BASE || off + 4 > sizeof(g_regs)) { fprintf(stderr, "FAIL: bad w32\n"); exit(1); }
  memcpy(&g_regs[off], &v, 4);
}

static void sim_inject_rx(uint32_t slot, const uint8_t *payload, uint32_t plen) {
  uint64_t rdsar = sim_read_u64_reg(RTL8125_REG_RDSAR_LO, RTL8125_REG_RDSAR_HI);
  Rtl8125Desc *ring = (Rtl8125Desc *)(uintptr_t)rdsar;
  Rtl8125Desc *d = &ring[slot];
  if ((d->opts1 & RTL8125_DESC_OWN) == 0U) {
    fprintf(stderr, "FAIL: RX slot %u not owned by NIC\n", slot);
    exit(1);
  }
  uint8_t *buf = (uint8_t *)(uintptr_t)d->addr;
  memcpy(buf, payload, plen);
  /* Append dummy 4-byte FCS as real Realtek hardware reports len + 4 */
  memset(buf + plen, 0xA5, 4);
  uint32_t keep_eor = d->opts1 & RTL8125_DESC_EOR;
  d->opts1 = keep_eor | (plen + 4U); /* Clear OWN -> hand to driver */
}

int main(void) {
  memset(g_regs, 0, sizeof(g_regs));
  /* Program synthetic test MAC 02:0A:05:81:25:01 (locally administered IEEE test MAC) */
  const uint8_t want_mac[6] = {0x02, 0x0A, 0x05, 0x81, 0x25, 0x01};
  memcpy(&g_regs[RTL8125_REG_IDR0], want_mac, 6);
  g_regs[RTL8125_REG_PHYSTATUS] = 0x42; /* LinkUp + 2500 Mbps */

  Rtl8125TestMmioOps ops = { sim_r8, sim_w8, sim_r16, sim_w16, sim_r32, sim_w32 };
  rtl8125_set_test_mmio(&ops);

  uint8_t mac[6] = {0};
  if (rtl8125_init_mmio(SIM_MMIO_BASE, mac) != 1U) {
    fprintf(stderr, "FAIL: rtl8125_init_mmio failed\n");
    return 1;
  }
  if (g_reset_count != 1U) {
    fprintf(stderr, "FAIL: expected 1 soft reset, got %u\n", g_reset_count);
    return 1;
  }
  if (memcmp(mac, want_mac, 6) != 0) {
    fprintf(stderr, "FAIL: MAC mismatch\n");
    return 1;
  }
  if ((g_regs[RTL8125_REG_CR] & (RTL8125_CR_RE | RTL8125_CR_TE)) != (RTL8125_CR_RE | RTL8125_CR_TE)) {
    fprintf(stderr, "FAIL: CR RE|TE not enabled\n");
    return 1;
  }
  if (g_regs[RTL8125_REG_CFG9346] != 0x00U) {
    fprintf(stderr, "FAIL: CFG9346 not re-locked\n");
    return 1;
  }
  uint64_t rdsar = sim_read_u64_reg(RTL8125_REG_RDSAR_LO, RTL8125_REG_RDSAR_HI);
  uint64_t tnpds = sim_read_u64_reg(RTL8125_REG_TNPDS_LO, RTL8125_REG_TNPDS_HI);
  if (rdsar == 0 || (rdsar & 0xFFULL) != 0 || tnpds == 0 || (tnpds & 0xFFULL) != 0) {
    fprintf(stderr, "FAIL: RDSAR/TNPDS not 256B aligned\n");
    return 1;
  }

  /* Verify PHYStatus link-speed decode across 2500 / 1000 / 100 / 10 / down */
  if (rtl8125_link_mbps() != 2500U) { fprintf(stderr, "FAIL: expected 2500 Mbps\n"); return 1; }
  g_regs[RTL8125_REG_PHYSTATUS] = 0x12;
  if (rtl8125_link_mbps() != 1000U) { fprintf(stderr, "FAIL: expected 1000 Mbps\n"); return 1; }
  g_regs[RTL8125_REG_PHYSTATUS] = 0x0A;
  if (rtl8125_link_mbps() != 100U) { fprintf(stderr, "FAIL: expected 100 Mbps\n"); return 1; }
  g_regs[RTL8125_REG_PHYSTATUS] = 0x40; /* Link bit down */
  if (rtl8125_link_mbps() != 0U) { fprintf(stderr, "FAIL: expected link down\n"); return 1; }
  g_regs[RTL8125_REG_PHYSTATUS] = 0x42;

  /* Verify TX ring across 70 frames (2 full ring wraps + runt padding + MTU reject) */
  uint8_t oversized[1515];
  memset(oversized, 0xCC, sizeof(oversized));
  if (rtl8125_tx_send(oversized, 1515U) != 0U || rtl8125_tx_send(oversized, 0U) != 0U) {
    fprintf(stderr, "FAIL: MTU bounds check failed\n");
    return 1;
  }
  for (uint32_t i = 0; i < 70U; i++) {
    uint8_t pkt[128];
    uint32_t len = (i == 0U) ? 42U : (60U + (i % 64U)); /* test runt 42B -> 60B padding */
    for (uint32_t k = 0; k < len; k++) pkt[k] = (uint8_t)((i + k) & 0xFFU);
    if (rtl8125_tx_send(pkt, len) != 1U) {
      fprintf(stderr, "FAIL: tx_send %u failed\n", i);
      return 1;
    }
    uint32_t want_wire = (len < 60U) ? 60U : len;
    if (g_last_tx_len != want_wire || memcmp(g_last_tx, pkt, len) != 0) {
      fprintf(stderr, "FAIL: tx_send %u captured payload mismatch\n", i);
      return 1;
    }
    for (uint32_t k = len; k < want_wire; k++) {
      if (g_last_tx[k] != 0U) { fprintf(stderr, "FAIL: runt pad non-zero\n"); return 1; }
    }
  }
  if (g_tx_doorbells != 70U || g_tx_captured != 70U || g_tx_eor_seen != 2U) {
    fprintf(stderr, "FAIL: TX counters db=%u cap=%u eor=%u\n", g_tx_doorbells, g_tx_captured, g_tx_eor_seen);
    return 1;
  }

  /* Verify RX ring across 70 frames (2 full ring wraps + OWN/EOR recycling) */
  uint8_t rx_out[1600];
  if (rtl8125_rx_poll(rx_out, sizeof(rx_out)) != 0U) {
    fprintf(stderr, "FAIL: empty RX poll returned non-zero\n");
    return 1;
  }
  for (uint32_t i = 0; i < 70U; i++) {
    uint32_t slot = i % RTL8125_NUM_RX;
    uint8_t frame[200];
    uint32_t flen = 64U + (i % 100U);
    for (uint32_t k = 0; k < flen; k++) frame[k] = (uint8_t)((i * 7U + k) & 0xFFU);
    sim_inject_rx(slot, frame, flen);
    uint32_t got = rtl8125_rx_poll(rx_out, sizeof(rx_out));
    if (got != flen || memcmp(rx_out, frame, flen) != 0) {
      fprintf(stderr, "FAIL: RX frame %u mismatch (got=%u want=%u)\n", i, got, flen);
      return 1;
    }
  }
  /* Verify last RX slot still has OWN|EOR set after full wraps */
  Rtl8125Desc *rx_ring = (Rtl8125Desc *)(uintptr_t)rdsar;
  if ((rx_ring[RTL8125_NUM_RX - 1U].opts1 & (RTL8125_DESC_OWN | RTL8125_DESC_EOR)) !=
      (RTL8125_DESC_OWN | RTL8125_DESC_EOR)) {
    fprintf(stderr, "FAIL: final RX descriptor missing OWN|EOR after wraps\n");
    return 1;
  }

  printf("RTL8125_ORACLE: PASS pci=10ec:8125 mac=%02x:%02x:%02x:%02x:%02x:%02x link=%uMbps tx=%u(wraps=%u) rx=70(wraps=2)\n",
         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], rtl8125_link_mbps(), g_tx_captured, g_tx_eor_seen);
  return 0;
}
