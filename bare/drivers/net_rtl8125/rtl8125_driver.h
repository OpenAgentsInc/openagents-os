/* Firm reason: 6 (freestanding zero-libc Realtek RTL8125 2.5GbE PCIe NIC driver header) */
#ifndef OA_RTL8125_DRIVER_H
#define OA_RTL8125_DRIVER_H

#include <stdint.h>

#define RTL8125_VENDOR_ID       0x10ECU
#define RTL8125_DEV_ID_8125     0x8125U
#define RTL8125_DEV_ID_8126     0x8126U

/* RTL8125 MMIO Register Offsets */
#define RTL8125_REG_IDR0        0x00U
#define RTL8125_REG_IDR4        0x04U
#define RTL8125_REG_MAR0        0x08U
#define RTL8125_REG_MAR4        0x0CU
#define RTL8125_REG_TNPDS_LO    0x20U
#define RTL8125_REG_TNPDS_HI    0x24U
#define RTL8125_REG_CR          0x37U
#define RTL8125_REG_IMR         0x38U
#define RTL8125_REG_ISR         0x3CU
#define RTL8125_REG_TCR         0x40U
#define RTL8125_REG_RCR         0x44U
#define RTL8125_REG_CFG9346     0x50U
#define RTL8125_REG_PHYSTATUS   0x6CU
#define RTL8125_REG_TPPOLL      0x90U
#define RTL8125_REG_RMS         0xDAU
#define RTL8125_REG_RDSAR_LO    0xE4U
#define RTL8125_REG_RDSAR_HI    0xE8U
#define RTL8125_REG_MTPS        0xECU

/* Command Register (CR) bits */
#define RTL8125_CR_RST          0x10U
#define RTL8125_CR_RE           0x08U
#define RTL8125_CR_TE           0x04U

/* Descriptor Flags */
#define RTL8125_DESC_OWN        (1U << 31)
#define RTL8125_DESC_EOR        (1U << 30)
#define RTL8125_DESC_FS         (1U << 29)
#define RTL8125_DESC_LS         (1U << 28)

#define RTL8125_NUM_RX          32U
#define RTL8125_NUM_TX          32U
#define RTL8125_BUF_SZ          2048U

typedef struct __attribute__((packed)) {
  uint32_t opts1;
  uint32_t opts2;
  uint64_t addr;
} Rtl8125Desc;

/* Initialize Realtek RTL8125 directly from an already-discovered MMIO BAR base.
 * Reads hardware MAC into out_mac[6], resets NIC, sets up RX/TX DMA rings, enables TX/RX.
 * Returns 1 on success, 0 on failure. */
uint32_t rtl8125_init_mmio(uint64_t mmio_base, uint8_t out_mac[6]);

/* Decode active link speed in Mbps (0, 10, 100, 1000, 2500) from PHYStatus (0x6C). */
uint32_t rtl8125_link_mbps(void);

/* Poll RTL8125 RX descriptor ring for one Ethernet frame; returns byte len (>0) or 0. */
uint32_t rtl8125_rx_poll(uint8_t *dst, uint32_t cap);

/* Transmit one raw Ethernet frame over RTL8125 TX ring (pads runt < 60 to 60); returns 1 on success. */
uint32_t rtl8125_tx_send(const uint8_t *frame, uint32_t len);

#ifdef RTL8125_TEST_MMIO
typedef struct {
  uint8_t  (*r8)(uint64_t base, uint32_t off);
  void     (*w8)(uint64_t base, uint32_t off, uint8_t v);
  uint16_t (*r16)(uint64_t base, uint32_t off);
  void     (*w16)(uint64_t base, uint32_t off, uint16_t v);
  uint32_t (*r32)(uint64_t base, uint32_t off);
  void     (*w32)(uint64_t base, uint32_t off, uint32_t v);
} Rtl8125TestMmioOps;

void rtl8125_set_test_mmio(const Rtl8125TestMmioOps *ops);
#endif

#endif /* OA_RTL8125_DRIVER_H */
