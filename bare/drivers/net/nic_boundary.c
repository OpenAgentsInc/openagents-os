/* Firm reason: 6 (freestanding zero-libc PCI DMA ring driver for Intel e1000 8086:100e and virtio-net 1af4:1000/1041 + RDTSC timer) */
#include "nic_boundary.h"
#include "../net_rtl8125/rtl8125_driver.h"
#include <stddef.h>

/* ---- x86_64 Port I/O, MMIO, Fences & RDTSC ---- */

static inline void io_outb(uint16_t port, uint8_t v) {
  __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}
static inline void io_outw(uint16_t port, uint16_t v) {
  __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(port));
}
static inline void io_outl(uint16_t port, uint32_t v) {
  __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}
static inline uint8_t io_inb(uint16_t port) {
  uint8_t v;
  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}
static inline uint16_t io_inw(uint16_t port) {
  uint16_t v;
  __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}
static inline uint32_t io_inl(uint16_t port) {
  uint32_t v;
  __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}
static inline void hw_mfence(void) {
  __asm__ volatile("mfence" ::: "memory");
}
static inline uint64_t hw_rdtsc(void) {
  uint32_t lo = 0, hi = 0;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline uint32_t mmio_r32(uint64_t base, uint32_t off) {
  return *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off);
}
static inline void mmio_w32(uint64_t base, uint32_t off, uint32_t val) {
  *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off) = val;
}
static inline uint16_t mmio_r16(uint64_t base, uint32_t off) {
  return *(volatile uint16_t *)(uintptr_t)(base + (uint64_t)off);
}
static inline void mmio_w16(uint64_t base, uint32_t off, uint16_t val) {
  *(volatile uint16_t *)(uintptr_t)(base + (uint64_t)off) = val;
}
static inline uint8_t mmio_r8(uint64_t base, uint32_t off) {
  return *(volatile uint8_t *)(uintptr_t)(base + (uint64_t)off);
}
static inline void mmio_w8(uint64_t base, uint32_t off, uint8_t val) {
  *(volatile uint8_t *)(uintptr_t)(base + (uint64_t)off) = val;
}

static uint64_t g_tsc_per_ms = 2000000ULL;
static uint64_t g_tsc_start = 0;

void oa_time_calibrate(uint64_t ticks_per_ms, uint64_t start_tsc) {
  g_tsc_per_ms = (ticks_per_ms >= 10000ULL) ? ticks_per_ms : 2000000ULL;
  g_tsc_start = start_tsc;
}

uint32_t oa_now_ms(void) {
  uint64_t now = hw_rdtsc();
  if (now <= g_tsc_start) return 0;
  return (uint32_t)((now - g_tsc_start) / g_tsc_per_ms);
}

void oa_cpu_relax(void) {
  __asm__ volatile("pause" ::: "memory");
}

/* ---- PCI Config Space Access (ECAM or Legacy 0xCF8/0xCFC) ---- */

static uint32_t pci_cfg_r32(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
  if (ecam != 0) {
    uint64_t a = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + (uint64_t)(off & 0xFCU);
    return *(volatile uint32_t *)(uintptr_t)a;
  }
  uint32_t addr = 0x80000000U | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (uint32_t)(off & 0xFCU);
  io_outl(0xCF8, addr);
  return io_inl(0xCFC);
}

static void pci_cfg_w32(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val) {
  if (ecam != 0) {
    uint64_t a = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + (uint64_t)(off & 0xFCU);
    *(volatile uint32_t *)(uintptr_t)a = val;
    return;
  }
  uint32_t addr = 0x80000000U | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (uint32_t)(off & 0xFCU);
  io_outl(0xCF8, addr);
  io_outl(0xCFC, val);
}

static uint8_t pci_cfg_r8(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
  uint32_t w = pci_cfg_r32(ecam, bus, dev, fn, off & 0xFCU);
  return (uint8_t)((w >> ((off & 3U) * 8U)) & 0xFFU);
}

static uint64_t pci_read_bar(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t bar_idx, uint8_t *is_io) {
  uint8_t off = (uint8_t)(0x10U + bar_idx * 4U);
  uint32_t lo = pci_cfg_r32(ecam, bus, dev, fn, off);
  if (lo & 1U) {
    if (is_io) *is_io = 1;
    return (uint64_t)(lo & ~3U);
  }
  if (is_io) *is_io = 0;
  uint64_t addr = (uint64_t)(lo & ~0xFU);
  if (((lo >> 1) & 3U) == 2U && bar_idx < 5) {
    uint32_t hi = pci_cfg_r32(ecam, bus, dev, fn, (uint8_t)(off + 4U));
    addr |= ((uint64_t)hi << 32);
  }
  return addr;
}

/* ---- Active NIC Driver State ---- */

static uint32_t g_nic_kind = OA_NIC_KIND_NONE;
static uint8_t g_nic_mac[6];

/* ---- Intel e1000 (82540EM: 8086:100e / 100f / 10d3) ---- */

#define E1000_NUM_RX 32U
#define E1000_NUM_TX 32U
#define E1000_BUF_SZ 2048U

typedef struct __attribute__((packed)) {
  uint64_t addr;
  uint16_t length;
  uint16_t checksum;
  uint8_t status;
  uint8_t errors;
  uint16_t special;
} E1000RxDesc;

typedef struct __attribute__((packed)) {
  uint64_t addr;
  uint16_t length;
  uint8_t cso;
  uint8_t cmd;
  uint8_t status;
  uint8_t css;
  uint16_t special;
} E1000TxDesc;

static uint64_t g_e1000_mmio = 0;
static E1000RxDesc g_e1000_rx[E1000_NUM_RX] __attribute__((aligned(4096)));
static E1000TxDesc g_e1000_tx[E1000_NUM_TX] __attribute__((aligned(4096)));
static uint8_t g_rx_bufs[E1000_NUM_RX][E1000_BUF_SZ] __attribute__((aligned(4096)));
static uint8_t g_tx_bufs[E1000_NUM_TX][E1000_BUF_SZ] __attribute__((aligned(4096)));
static uint32_t g_e1000_rx_cur = 0;
static uint32_t g_e1000_tx_cur = 0;

static uint16_t e1000_eeprom_read(uint64_t base, uint8_t addr) {
  mmio_w32(base, 0x0014U, 1U | ((uint32_t)addr << 8));
  for (uint32_t i = 0; i < 100000U; i++) {
    uint32_t v = mmio_r32(base, 0x0014U);
    if (v & (1U << 4)) {
      return (uint16_t)((v >> 16) & 0xFFFFU);
    }
    oa_cpu_relax();
  }
  return 0;
}

static uint32_t e1000_init(uint64_t mmio_base) {
  if (!mmio_base) return 0;
  g_e1000_mmio = mmio_base;

  /* Mask IRQs and reset NIC. */
  mmio_w32(mmio_base, 0x00D8U, 0xFFFFFFFFU);
  mmio_w32(mmio_base, 0x0000U, mmio_r32(mmio_base, 0x0000U) | (1U << 26));
  for (uint32_t i = 0; i < 200000U; i++) {
    if ((mmio_r32(mmio_base, 0x0000U) & (1U << 26)) == 0) break;
    oa_cpu_relax();
  }
  mmio_w32(mmio_base, 0x00D8U, 0xFFFFFFFFU);
  (void)mmio_r32(mmio_base, 0x00C0U);

  /* Set Link Up (SLU) + Auto-Speed Detection Enable (ASDE). */
  uint32_t ctrl = mmio_r32(mmio_base, 0x0000U);
  ctrl |= (1U << 6) | (1U << 5);
  ctrl &= ~((1U << 3) | (1U << 7) | (1U << 30) | (1U << 31));
  mmio_w32(mmio_base, 0x0000U, ctrl);

  /* Read MAC address from RAL0/RAH0 (with EEPROM fallback). */
  uint32_t ral = mmio_r32(mmio_base, 0x5400U);
  uint32_t rah = mmio_r32(mmio_base, 0x5404U);
  if (ral != 0 || (rah & 0xFFFFU) != 0) {
    g_nic_mac[0] = (uint8_t)(ral & 0xFFU);
    g_nic_mac[1] = (uint8_t)((ral >> 8) & 0xFFU);
    g_nic_mac[2] = (uint8_t)((ral >> 16) & 0xFFU);
    g_nic_mac[3] = (uint8_t)((ral >> 24) & 0xFFU);
    g_nic_mac[4] = (uint8_t)(rah & 0xFFU);
    g_nic_mac[5] = (uint8_t)((rah >> 8) & 0xFFU);
  } else {
    uint16_t w0 = e1000_eeprom_read(mmio_base, 0);
    uint16_t w1 = e1000_eeprom_read(mmio_base, 1);
    uint16_t w2 = e1000_eeprom_read(mmio_base, 2);
    g_nic_mac[0] = (uint8_t)(w0 & 0xFFU);
    g_nic_mac[1] = (uint8_t)(w0 >> 8);
    g_nic_mac[2] = (uint8_t)(w1 & 0xFFU);
    g_nic_mac[3] = (uint8_t)(w1 >> 8);
    g_nic_mac[4] = (uint8_t)(w2 & 0xFFU);
    g_nic_mac[5] = (uint8_t)(w2 >> 8);
    ral = (uint32_t)g_nic_mac[0] | ((uint32_t)g_nic_mac[1] << 8) | ((uint32_t)g_nic_mac[2] << 16) | ((uint32_t)g_nic_mac[3] << 24);
    rah = (uint32_t)g_nic_mac[4] | ((uint32_t)g_nic_mac[5] << 8) | (1U << 31);
    mmio_w32(mmio_base, 0x5400U, ral);
    mmio_w32(mmio_base, 0x5404U, rah);
  }

  /* Clear Multicast Table Array. */
  for (uint32_t i = 0; i < 128U; i++) {
    mmio_w32(mmio_base, 0x5200U + i * 4U, 0U);
  }

  /* Configure RX descriptor ring. */
  for (uint32_t i = 0; i < E1000_NUM_RX; i++) {
    g_e1000_rx[i].addr = (uint64_t)(uintptr_t)g_rx_bufs[i];
    g_e1000_rx[i].length = 0;
    g_e1000_rx[i].checksum = 0;
    g_e1000_rx[i].status = 0;
    g_e1000_rx[i].errors = 0;
    g_e1000_rx[i].special = 0;
  }
  uint64_t rx_pa = (uint64_t)(uintptr_t)g_e1000_rx;
  mmio_w32(mmio_base, 0x2800U, (uint32_t)(rx_pa & 0xFFFFFFFFULL));
  mmio_w32(mmio_base, 0x2804U, (uint32_t)(rx_pa >> 32));
  mmio_w32(mmio_base, 0x2808U, E1000_NUM_RX * (uint32_t)sizeof(E1000RxDesc));
  mmio_w32(mmio_base, 0x2810U, 0U);
  mmio_w32(mmio_base, 0x2818U, E1000_NUM_RX - 1U);
  g_e1000_rx_cur = 0;

  /* Configure TX descriptor ring. */
  for (uint32_t i = 0; i < E1000_NUM_TX; i++) {
    g_e1000_tx[i].addr = (uint64_t)(uintptr_t)g_tx_bufs[i];
    g_e1000_tx[i].length = 0;
    g_e1000_tx[i].cso = 0;
    g_e1000_tx[i].cmd = 0;
    g_e1000_tx[i].status = 1U; /* DD */
    g_e1000_tx[i].css = 0;
    g_e1000_tx[i].special = 0;
  }
  uint64_t tx_pa = (uint64_t)(uintptr_t)g_e1000_tx;
  mmio_w32(mmio_base, 0x3800U, (uint32_t)(tx_pa & 0xFFFFFFFFULL));
  mmio_w32(mmio_base, 0x3804U, (uint32_t)(tx_pa >> 32));
  mmio_w32(mmio_base, 0x3808U, E1000_NUM_TX * (uint32_t)sizeof(E1000TxDesc));
  mmio_w32(mmio_base, 0x3810U, 0U);
  mmio_w32(mmio_base, 0x3818U, 0U);
  g_e1000_tx_cur = 0;

  /* Enable RX (EN|SBP|UPE|MPE|BAM|BSIZE_2048|SECRC) and TX (EN|PSP|CT=15|COLD=64). */
  mmio_w32(mmio_base, 0x0410U, 0x0060200AU);
  mmio_w32(mmio_base, 0x0400U, (1U << 1) | (1U << 3) | (15U << 4) | (64U << 12));
  mmio_w32(mmio_base, 0x0100U, (1U << 1) | (1U << 2) | (1U << 3) | (1U << 4) | (1U << 15) | (1U << 26));
  hw_mfence();
  return OA_NIC_KIND_E1000;
}

static uint32_t e1000_rx_poll(uint8_t *dst, uint32_t cap) {
  volatile E1000RxDesc *d = &g_e1000_rx[g_e1000_rx_cur];
  if ((d->status & 1U) == 0) return 0;
  hw_mfence();
  uint32_t n = d->length;
  if (n > cap) n = cap;
  if (n > E1000_BUF_SZ) n = E1000_BUF_SZ;
  const uint8_t *src = g_rx_bufs[g_e1000_rx_cur];
  for (uint32_t i = 0; i < n; i++) dst[i] = src[i];
  d->status = 0;
  d->errors = 0;
  hw_mfence();
  uint32_t old = g_e1000_rx_cur;
  g_e1000_rx_cur = (g_e1000_rx_cur + 1U) % E1000_NUM_RX;
  mmio_w32(g_e1000_mmio, 0x2818U, old);
  return n;
}

static uint32_t e1000_tx_send(const uint8_t *frame, uint32_t len) {
  if (!frame || len == 0 || len > 1518U) return 0;
  uint32_t idx = g_e1000_tx_cur;
  volatile E1000TxDesc *d = &g_e1000_tx[idx];
  for (uint32_t spin = 0; spin < 200000U; spin++) {
    if (d->status & 1U) break;
    oa_cpu_relax();
  }
  uint8_t *dst = g_tx_bufs[idx];
  for (uint32_t i = 0; i < len; i++) dst[i] = frame[i];
  /* Pad runt Ethernet frames to 60 bytes so peer NICs never drop them. */
  uint32_t wire_len = (len < 60U) ? 60U : len;
  for (uint32_t i = len; i < wire_len; i++) dst[i] = 0;

  d->addr = (uint64_t)(uintptr_t)dst;
  d->length = (uint16_t)wire_len;
  d->cso = 0;
  d->cmd = (uint8_t)((1U << 0) | (1U << 1) | (1U << 3)); /* EOP | IFCS | RS */
  d->status = 0;
  d->css = 0;
  d->special = 0;
  hw_mfence();

  g_e1000_tx_cur = (idx + 1U) % E1000_NUM_TX;
  mmio_w32(g_e1000_mmio, 0x3818U, g_e1000_tx_cur);
  for (uint32_t spin = 0; spin < 200000U; spin++) {
    if (d->status & 1U) return 1;
    oa_cpu_relax();
  }
  return 1;
}

/* ---- VirtIO-Net (Legacy 1af4:1000 & Modern 1af4:1041) Split Virtqueues ---- */

#define VQ_SIZE 32U

typedef struct __attribute__((packed)) {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
} VqDesc;

typedef struct __attribute__((packed)) {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[VQ_SIZE];
  uint16_t used_event;
} VqAvail;

typedef struct __attribute__((packed)) {
  uint32_t id;
  uint32_t len;
} VqUsedElem;

typedef struct __attribute__((packed)) {
  uint16_t flags;
  uint16_t idx;
  VqUsedElem ring[VQ_SIZE];
  uint16_t avail_event;
} VqUsed;

/* Page-aligned legacy virtqueue ring layout (desc + avail on page 0, used on page 1). */
typedef struct {
  VqDesc desc[VQ_SIZE];
  VqAvail avail;
  uint8_t pad[4096 - sizeof(VqDesc) * VQ_SIZE - sizeof(VqAvail)];
  VqUsed used;
} VqRing __attribute__((aligned(4096)));

static VqRing g_vq_rx __attribute__((aligned(4096)));
static VqRing g_vq_tx __attribute__((aligned(4096)));
static uint16_t g_vio_io = 0;
static uint64_t g_vio_common = 0;
static uint64_t g_vio_notify = 0;
static uint32_t g_vio_notify_mult = 0;
static uint32_t g_vio_hdr_len = 10U;
static uint16_t g_vio_rx_last = 0;
static uint16_t g_vio_tx_last = 0;
static uint16_t g_vio_tx_cur = 0;

static void virtio_populate_rx(void) {
  for (uint32_t i = 0; i < VQ_SIZE; i++) {
    g_vq_rx.desc[i].addr = (uint64_t)(uintptr_t)g_rx_bufs[i];
    g_vq_rx.desc[i].len = E1000_BUF_SZ;
    g_vq_rx.desc[i].flags = 2U; /* VIRTQ_DESC_F_WRITE */
    g_vq_rx.desc[i].next = 0;
    g_vq_rx.avail.ring[i] = (uint16_t)i;
  }
  g_vq_rx.avail.flags = 1U; /* NO_INTERRUPT */
  g_vq_rx.avail.idx = (uint16_t)VQ_SIZE;
  g_vq_rx.used.idx = 0;
  g_vio_rx_last = 0;
  g_vq_tx.avail.flags = 1U;
  g_vq_tx.avail.idx = 0;
  g_vq_tx.used.idx = 0;
  g_vio_tx_last = 0;
  g_vio_tx_cur = 0;
  hw_mfence();
}

static uint32_t virtio_legacy_init(uint16_t io_base) {
  if (!io_base) return 0;
  g_vio_io = io_base;
  g_vio_hdr_len = 10U;
  io_outb((uint16_t)(io_base + 18U), 0U);      /* reset */
  io_outb((uint16_t)(io_base + 18U), 1U | 2U); /* ACKNOWLEDGE | DRIVER */
  uint32_t host_f = io_inl((uint16_t)(io_base + 0U));
  io_outl((uint16_t)(io_base + 4U), host_f & (1U << 5)); /* VIRTIO_NET_F_MAC only */
  for (uint32_t i = 0; i < 6U; i++) {
    g_nic_mac[i] = io_inb((uint16_t)(io_base + 20U + i));
  }
  virtio_populate_rx();

  /* Queue 0 (RX) */
  io_outw((uint16_t)(io_base + 14U), 0U);
  io_outl((uint16_t)(io_base + 8U), (uint32_t)(((uint64_t)(uintptr_t)&g_vq_rx) >> 12));
  /* Queue 1 (TX) */
  io_outw((uint16_t)(io_base + 14U), 1U);
  io_outl((uint16_t)(io_base + 8U), (uint32_t)(((uint64_t)(uintptr_t)&g_vq_tx) >> 12));

  io_outb((uint16_t)(io_base + 18U), 1U | 2U | 4U); /* DRIVER_OK */
  io_outw((uint16_t)(io_base + 16U), 0U);           /* kick RX */
  return OA_NIC_KIND_VIRTIO_LEGACY;
}

static uint32_t virtio_modern_init(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn) {
  uint8_t cap = pci_cfg_r8(ecam, bus, dev, fn, 0x34U);
  uint64_t common = 0, notify = 0, devcfg = 0;
  uint32_t nmult = 0;
  for (uint32_t hops = 0; hops < 48U && cap >= 0x40U; hops++) {
    uint8_t id = pci_cfg_r8(ecam, bus, dev, fn, cap);
    uint8_t next = pci_cfg_r8(ecam, bus, dev, fn, (uint8_t)(cap + 1U));
    if (id == 0x09U) {
      uint8_t cfg_type = pci_cfg_r8(ecam, bus, dev, fn, (uint8_t)(cap + 3U));
      uint8_t bar = pci_cfg_r8(ecam, bus, dev, fn, (uint8_t)(cap + 4U));
      uint32_t off = pci_cfg_r32(ecam, bus, dev, fn, (uint8_t)(cap + 8U));
      uint8_t is_io = 0;
      uint64_t bar_base = pci_read_bar(ecam, bus, dev, fn, bar, &is_io);
      if (!is_io && bar_base) {
        if (cfg_type == 1U) common = bar_base + off;
        else if (cfg_type == 2U) {
          notify = bar_base + off;
          nmult = pci_cfg_r32(ecam, bus, dev, fn, (uint8_t)(cap + 16U));
        } else if (cfg_type == 4U) devcfg = bar_base + off;
      }
    }
    cap = next;
  }
  if (!common || !notify || !devcfg) return 0;
  g_vio_common = common;
  g_vio_notify = notify;
  g_vio_notify_mult = nmult;
  g_vio_hdr_len = 12U;

  mmio_w8(common, 0x14U, 0U);      /* reset */
  mmio_w8(common, 0x14U, 1U | 2U); /* ACK | DRIVER */
  mmio_w32(common, 0x00U, 0U);
  uint32_t f0 = mmio_r32(common, 0x04U);
  mmio_w32(common, 0x08U, 0U);
  mmio_w32(common, 0x0CU, f0 & (1U << 5)); /* MAC */
  mmio_w32(common, 0x00U, 1U);
  uint32_t f1 = mmio_r32(common, 0x04U);
  mmio_w32(common, 0x08U, 1U);
  mmio_w32(common, 0x0CU, f1 & 1U); /* VERSION_1 */
  mmio_w8(common, 0x14U, 1U | 2U | 8U); /* FEATURES_OK */

  for (uint32_t i = 0; i < 6U; i++) g_nic_mac[i] = mmio_r8(devcfg, i);
  virtio_populate_rx();

  for (uint16_t q = 0; q < 2U; q++) {
    VqRing *r = (q == 0) ? &g_vq_rx : &g_vq_tx;
    mmio_w16(common, 0x16U, q);
    mmio_w16(common, 0x18U, (uint16_t)VQ_SIZE);
    uint64_t da = (uint64_t)(uintptr_t)r->desc;
    uint64_t aa = (uint64_t)(uintptr_t)&r->avail;
    uint64_t ua = (uint64_t)(uintptr_t)&r->used;
    mmio_w32(common, 0x20U, (uint32_t)da); mmio_w32(common, 0x24U, (uint32_t)(da >> 32));
    mmio_w32(common, 0x28U, (uint32_t)aa); mmio_w32(common, 0x2CU, (uint32_t)(aa >> 32));
    mmio_w32(common, 0x30U, (uint32_t)ua); mmio_w32(common, 0x34U, (uint32_t)(ua >> 32));
    mmio_w16(common, 0x1CU, 1U); /* queue_enable */
  }
  mmio_w8(common, 0x14U, 1U | 2U | 8U | 4U); /* DRIVER_OK */
  mmio_w16(common, 0x16U, 0U);
  uint16_t noff = mmio_r16(common, 0x1EU);
  mmio_w16(notify, (uint32_t)noff * nmult, 0U);
  return OA_NIC_KIND_VIRTIO_MODERN;
}

static void virtio_kick(uint16_t q) {
  hw_mfence();
  if (g_nic_kind == OA_NIC_KIND_VIRTIO_LEGACY) {
    io_outw((uint16_t)(g_vio_io + 16U), q);
  } else if (g_nic_kind == OA_NIC_KIND_VIRTIO_MODERN) {
    mmio_w16(g_vio_common, 0x16U, q);
    uint16_t noff = mmio_r16(g_vio_common, 0x1EU);
    mmio_w16(g_vio_notify, (uint32_t)noff * g_vio_notify_mult, q);
  }
}

static uint32_t virtio_rx_poll(uint8_t *dst, uint32_t cap) {
  hw_mfence();
  uint16_t uidx = *(volatile uint16_t *)&g_vq_rx.used.idx;
  if (uidx == g_vio_rx_last) return 0;
  VqUsedElem e = g_vq_rx.used.ring[g_vio_rx_last % VQ_SIZE];
  g_vio_rx_last++;
  uint32_t id = e.id % VQ_SIZE;
  uint32_t total = e.len;
  uint32_t plen = (total > g_vio_hdr_len) ? (total - g_vio_hdr_len) : 0U;
  if (plen > cap) plen = cap;
  const uint8_t *src = g_rx_bufs[id] + g_vio_hdr_len;
  for (uint32_t i = 0; i < plen; i++) dst[i] = src[i];
  /* Recycle descriptor back to RX avail ring. */
  g_vq_rx.avail.ring[g_vq_rx.avail.idx % VQ_SIZE] = (uint16_t)id;
  hw_mfence();
  g_vq_rx.avail.idx++;
  virtio_kick(0U);
  return plen;
}

static uint32_t virtio_tx_send(const uint8_t *frame, uint32_t len) {
  if (!frame || len == 0 || len + g_vio_hdr_len > E1000_BUF_SZ) return 0;
  uint16_t idx = g_vio_tx_cur;
  g_vio_tx_cur = (uint16_t)((g_vio_tx_cur + 1U) % VQ_SIZE);
  uint8_t *buf = g_tx_bufs[idx];
  for (uint32_t i = 0; i < g_vio_hdr_len; i++) buf[i] = 0;
  for (uint32_t i = 0; i < len; i++) buf[g_vio_hdr_len + i] = frame[i];
  g_vq_tx.desc[idx].addr = (uint64_t)(uintptr_t)buf;
  g_vq_tx.desc[idx].len = g_vio_hdr_len + len;
  g_vq_tx.desc[idx].flags = 0;
  g_vq_tx.desc[idx].next = 0;
  g_vq_tx.avail.ring[g_vq_tx.avail.idx % VQ_SIZE] = idx;
  hw_mfence();
  g_vq_tx.avail.idx++;
  virtio_kick(1U);
  for (uint32_t spin = 0; spin < 200000U; spin++) {
    if (*(volatile uint16_t *)&g_vq_tx.used.idx != g_vio_tx_last) {
      g_vio_tx_last = *(volatile uint16_t *)&g_vq_tx.used.idx;
      break;
    }
    oa_cpu_relax();
  }
  return 1;
}

/* ---- Unified PCI Probe & Public Boundary Functions ---- */

uint32_t nic_hw_init(uint64_t ecam_base, uint8_t out_mac[6]) {
  g_nic_kind = OA_NIC_KIND_NONE;
  for (uint32_t pass = 0; pass < 2U && g_nic_kind == OA_NIC_KIND_NONE; pass++) {
    uint64_t cfg = (pass == 0) ? ecam_base : 0ULL;
    if (pass == 0 && ecam_base == 0) continue;
    for (uint8_t bus = 0; bus < 8U && g_nic_kind == OA_NIC_KIND_NONE; bus++) {
      for (uint8_t dev = 0; dev < 32U && g_nic_kind == OA_NIC_KIND_NONE; dev++) {
        for (uint8_t fn = 0; fn < 8U && g_nic_kind == OA_NIC_KIND_NONE; fn++) {
          uint32_t id = pci_cfg_r32(cfg, bus, dev, fn, 0x00U);
          uint16_t ven = (uint16_t)(id & 0xFFFFU);
          uint16_t did = (uint16_t)(id >> 16);
          if (ven == 0xFFFFU) {
            if (fn == 0) break;
            continue;
          }
          /* Enable PCI I/O + Memory Space + Bus Master (+ disable INTx). */
          if (ven == 0x8086U && (did == 0x100EU || did == 0x100FU || did == 0x10D3U)) {
            uint32_t cmd = pci_cfg_r32(cfg, bus, dev, fn, 0x04U);
            pci_cfg_w32(cfg, bus, dev, fn, 0x04U, (cmd & 0xFFFFU) | 0x0407U);
            uint8_t is_io = 0;
            uint64_t bar0 = pci_read_bar(cfg, bus, dev, fn, 0, &is_io);
            if (!is_io && bar0) g_nic_kind = e1000_init(bar0);
          } else if (ven == 0x1AF4U && did == 0x1000U) {
            uint32_t cmd = pci_cfg_r32(cfg, bus, dev, fn, 0x04U);
            pci_cfg_w32(cfg, bus, dev, fn, 0x04U, (cmd & 0xFFFFU) | 0x0407U);
            uint8_t is_io = 0;
            uint64_t bar0 = pci_read_bar(cfg, bus, dev, fn, 0, &is_io);
            if (is_io && bar0) g_nic_kind = virtio_legacy_init((uint16_t)bar0);
          } else if (ven == 0x1AF4U && did == 0x1041U) {
            uint32_t cmd = pci_cfg_r32(cfg, bus, dev, fn, 0x04U);
            pci_cfg_w32(cfg, bus, dev, fn, 0x04U, (cmd & 0xFFFFU) | 0x0407U);
            g_nic_kind = virtio_modern_init(cfg, bus, dev, fn);
          } else if (ven == RTL8125_VENDOR_ID && (did == RTL8125_DEV_ID_8125 || did == RTL8125_DEV_ID_8126)) {
            uint32_t cmd = pci_cfg_r32(cfg, bus, dev, fn, 0x04U);
            pci_cfg_w32(cfg, bus, dev, fn, 0x04U, (cmd & 0xFFFFU) | 0x0407U);
            uint8_t is_io = 0;
            uint64_t mmio = pci_read_bar(cfg, bus, dev, fn, 2, &is_io);
            if (is_io || !mmio) {
              mmio = pci_read_bar(cfg, bus, dev, fn, 0, &is_io);
            }
            if (!is_io && mmio && rtl8125_init_mmio(mmio, g_nic_mac)) {
              g_nic_kind = OA_NIC_KIND_RTL8125;
            }
          }
          if (fn == 0 && (pci_cfg_r8(cfg, bus, dev, fn, 0x0EU) & 0x80U) == 0) break;
        }
      }
    }
  }
  if (g_nic_kind != OA_NIC_KIND_NONE && out_mac) {
    for (uint32_t i = 0; i < 6U; i++) out_mac[i] = g_nic_mac[i];
  }
  return g_nic_kind;
}

uint32_t nic_hw_rx_poll(uint8_t *dst, uint32_t cap) {
  if (!dst || cap == 0) return 0;
  if (g_nic_kind == OA_NIC_KIND_E1000) return e1000_rx_poll(dst, cap);
  if (g_nic_kind == OA_NIC_KIND_RTL8125) return rtl8125_rx_poll(dst, cap);
  if (g_nic_kind == OA_NIC_KIND_VIRTIO_LEGACY || g_nic_kind == OA_NIC_KIND_VIRTIO_MODERN) {
    return virtio_rx_poll(dst, cap);
  }
  return 0;
}

uint32_t nic_hw_tx_send(const uint8_t *frame, uint32_t len) {
  if (g_nic_kind == OA_NIC_KIND_E1000) return e1000_tx_send(frame, len);
  if (g_nic_kind == OA_NIC_KIND_RTL8125) return rtl8125_tx_send(frame, len);
  if (g_nic_kind == OA_NIC_KIND_VIRTIO_LEGACY || g_nic_kind == OA_NIC_KIND_VIRTIO_MODERN) {
    return virtio_tx_send(frame, len);
  }
  return 0;
}
