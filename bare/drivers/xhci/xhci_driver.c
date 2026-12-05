/* Firm reason: 6 (freestanding zero-libc PCIe USB xHCI 1.1+ host controller & USB HID boot keyboard/mouse driver post-ExitBootServices) */
#include "xhci_driver.h"
#include <stddef.h>

/* ---- Freestanding x86_64 I/O, MMIO & Barrier Primitives ---- */

static inline void xhci_outl(uint16_t port, uint32_t v) {
  __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}
static inline uint32_t xhci_inl(uint16_t port) {
  uint32_t v;
  __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}
static inline void xhci_mfence(void) {
  __asm__ volatile("mfence" ::: "memory");
}
static inline void xhci_pause(void) {
  __asm__ volatile("pause" ::: "memory");
}

static inline uint32_t xhci_r32(uint64_t base, uint32_t off) {
  return *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off);
}
static inline void xhci_w32(uint64_t base, uint32_t off, uint32_t v) {
  *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off) = v;
}
static inline void xhci_w64(uint64_t base, uint32_t off, uint64_t v) {
  *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off) = (uint32_t)(v & 0xFFFFFFFFULL);
  *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off + 4ULL) = (uint32_t)(v >> 32);
}

static void xhci_zero(void *dst, uint32_t n) {
  volatile uint8_t *p = (volatile uint8_t *)dst;
  for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

static void xhci_spin_delay(uint32_t iters) {
  for (uint32_t i = 0; i < iters; i++) xhci_pause();
}

/* ---- PCI Config Access (ECAM + legacy 0xCF8/0xCFC fallback) ---- */

static uint32_t xhci_pci_r32(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
  if (ecam != 0) {
    uint64_t a = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + (uint64_t)(off & 0xFCU);
    return *(volatile uint32_t *)(uintptr_t)a;
  }
  uint32_t addr = 0x80000000U | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (uint32_t)(off & 0xFCU);
  xhci_outl(0xCF8, addr);
  return xhci_inl(0xCFC);
}

static void xhci_pci_w32(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v) {
  if (ecam != 0) {
    uint64_t a = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + (uint64_t)(off & 0xFCU);
    *(volatile uint32_t *)(uintptr_t)a = v;
    return;
  }
  uint32_t addr = 0x80000000U | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (uint32_t)(off & 0xFCU);
  xhci_outl(0xCF8, addr);
  xhci_outl(0xCFC, v);
}

static uint64_t xhci_pci_bar0(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn) {
  uint32_t lo = xhci_pci_r32(ecam, bus, dev, fn, 0x10U);
  if (lo & 1U) return 0ULL;
  uint64_t base = (uint64_t)(lo & ~0xFU);
  if (((lo >> 1) & 3U) == 2U) {
    uint32_t hi = xhci_pci_r32(ecam, bus, dev, fn, 0x14U);
    base |= ((uint64_t)hi << 32);
  }
  return base;
}

/* ---- xHCI Hardware Structures ---- */

#define XHCI_RING_TRBS     64U
#define XHCI_USABLE_TRBS   (XHCI_RING_TRBS - 1U)
#define XHCI_MAX_DEV_SLOTS 8U
#define XHCI_MAX_SCRATCH   32U
#define XHCI_EVT_Q_CAP     32U

#define TRB_TYPE_NORMAL    1U
#define TRB_TYPE_SETUP     2U
#define TRB_TYPE_DATA      3U
#define TRB_TYPE_STATUS    4U
#define TRB_TYPE_LINK      6U
#define TRB_TYPE_EN_SLOT   9U
#define TRB_TYPE_ADDR_DEV  11U
#define TRB_TYPE_CFG_EP    12U
#define TRB_TYPE_EVAL_CTX  13U
#define TRB_TYPE_XFER_EVT  32U
#define TRB_TYPE_CMD_EVT   33U

typedef struct __attribute__((packed)) {
  uint64_t param;
  uint32_t status;
  uint32_t ctrl;
} XhciTrb;

typedef struct __attribute__((packed)) {
  uint64_t base;
  uint32_t size;
  uint32_t rsvd;
} XhciErstEntry;

typedef struct {
  uint32_t active;
  uint32_t kind;       /* OA_XHCI_EVT_KBD or OA_XHCI_EVT_MOUSE */
  uint32_t slot_id;
  uint32_t port_num;
  uint32_t speed;
  uint32_t ep0_enq;
  uint32_t ep0_cycle;
  uint32_t intr_dci;
  uint32_t intr_mps;
  uint32_t intr_enq;
  uint32_t intr_cycle;
  uint8_t  prev_kbd[8];
} XhciHidDev;

/* Static 4 KiB / 64 B aligned identity-mapped DMA arenas */
static uint64_t      g_dcbaa[256]                             __attribute__((aligned(4096)));
static uint64_t      g_scratch_arr[XHCI_MAX_SCRATCH]          __attribute__((aligned(4096)));
static uint8_t       g_scratch_pages[XHCI_MAX_SCRATCH][4096]  __attribute__((aligned(4096)));
static XhciTrb       g_cmd_ring[XHCI_RING_TRBS]               __attribute__((aligned(4096)));
static XhciTrb       g_evt_ring[XHCI_RING_TRBS]               __attribute__((aligned(4096)));
static XhciErstEntry g_erst[1]                                __attribute__((aligned(64)));
static uint8_t       g_in_ctx[33 * 64]                        __attribute__((aligned(4096)));
static uint8_t       g_out_ctx[XHCI_MAX_DEV_SLOTS][32 * 64]   __attribute__((aligned(4096)));
static XhciTrb       g_ep0_ring[XHCI_MAX_DEV_SLOTS][XHCI_RING_TRBS]  __attribute__((aligned(4096)));
static XhciTrb       g_intr_ring[XHCI_MAX_DEV_SLOTS][XHCI_RING_TRBS] __attribute__((aligned(4096)));
static uint8_t       g_ctrl_buf[512]                          __attribute__((aligned(4096)));
static uint8_t       g_hid_buf[XHCI_MAX_DEV_SLOTS][64]        __attribute__((aligned(64)));

static XhciHidDev    g_hid_devs[XHCI_MAX_DEV_SLOTS];
static XhciRawEvent  g_evt_q[XHCI_EVT_Q_CAP];
static uint32_t      g_evt_q_head = 0;
static uint32_t      g_evt_q_tail = 0;

static uint64_t g_op_base = 0;
static uint64_t g_rt_base = 0;
static uint64_t g_db_base = 0;
static uint32_t g_ctx_sz = 32;
static uint32_t g_max_slots = 0;
static uint32_t g_max_ports = 0;
static uint32_t g_cmd_enq = 0;
static uint32_t g_cmd_cycle = 1;
static uint32_t g_evt_deq = 0;
static uint32_t g_evt_cycle = 1;
static uint32_t g_ready = 0;

static void xhci_evt_q_push(uint32_t kind, uint32_t slot_id, const uint8_t rep[8]) {
  uint32_t next = (g_evt_q_tail + 1U) % XHCI_EVT_Q_CAP;
  if (next == g_evt_q_head) return;
  g_evt_q[g_evt_q_tail].kind = kind;
  g_evt_q[g_evt_q_tail].slot_id = slot_id;
  for (uint32_t i = 0; i < 8U; i++) g_evt_q[g_evt_q_tail].report[i] = rep[i];
  g_evt_q_tail = next;
}

static void xhci_ring_db(uint32_t slot_id, uint32_t target) {
  xhci_mfence();
  xhci_w32(g_db_base, slot_id * 4U, target);
}

static uint64_t xhci_ring_push(XhciTrb *ring, uint32_t *enq, uint32_t *cycle,
                               uint64_t param, uint32_t status, uint32_t ctrl_no_c) {
  uint32_t idx = *enq;
  uint32_t cyc = *cycle;
  volatile XhciTrb *t = &ring[idx];
  uint64_t trb_pa = (uint64_t)(uintptr_t)&ring[idx];
  t->param = param;
  t->status = status;
  xhci_mfence();
  t->ctrl = (ctrl_no_c & ~1U) | (cyc & 1U);
  xhci_mfence();

  idx++;
  if (idx == XHCI_USABLE_TRBS) {
    /* Update Link TRB at final slot to match current cycle, toggle cycle bit, wrap to 0. */
    volatile XhciTrb *lnk = &ring[XHCI_USABLE_TRBS];
    lnk->param = (uint64_t)(uintptr_t)ring;
    lnk->status = 0;
    xhci_mfence();
    lnk->ctrl = (TRB_TYPE_LINK << 10) | (1U << 1) | (cyc & 1U);
    xhci_mfence();
    *enq = 0;
    *cycle = cyc ^ 1U;
  } else {
    *enq = idx;
  }
  return trb_pa;
}

static void xhci_update_erdp(void) {
  uint64_t ir0 = g_rt_base + 0x20ULL;
  uint64_t erdp = (uint64_t)(uintptr_t)&g_evt_ring[g_evt_deq];
  xhci_w64(ir0, 0x18U, erdp | (1ULL << 3)); /* EHB=1 clears Event Handler Busy */
}

static uint32_t xhci_pop_hw_event(XhciTrb *out) {
  volatile XhciTrb *e = &g_evt_ring[g_evt_deq];
  xhci_mfence();
  if ((e->ctrl & 1U) != g_evt_cycle) return 0;
  out->param = e->param;
  out->status = e->status;
  out->ctrl = e->ctrl;

  g_evt_deq++;
  if (g_evt_deq == XHCI_RING_TRBS) {
    g_evt_deq = 0;
    g_evt_cycle ^= 1U;
  }
  xhci_update_erdp();
  return 1;
}

static uint32_t xhci_wait_cmd(uint64_t cmd_pa, XhciTrb *out_evt) {
  for (uint32_t spin = 0; spin < 4000000U; spin++) {
    XhciTrb ev;
    if (xhci_pop_hw_event(&ev)) {
      uint32_t ty = (ev.ctrl >> 10) & 0x3FU;
      if (ty == TRB_TYPE_CMD_EVT && ev.param == cmd_pa) {
        if (out_evt) *out_evt = ev;
        uint32_t cc = (ev.status >> 24) & 0xFFU;
        return (cc == 1U) ? 1U : 0U;
      }
    } else {
      xhci_pause();
    }
  }
  return 0;
}

static uint32_t xhci_wait_xfer(uint32_t slot_id, uint32_t dci, uint64_t status_pa) {
  for (uint32_t spin = 0; spin < 4000000U; spin++) {
    XhciTrb ev;
    if (xhci_pop_hw_event(&ev)) {
      uint32_t ty = (ev.ctrl >> 10) & 0x3FU;
      if (ty == TRB_TYPE_XFER_EVT) {
        uint32_t eslot = (ev.ctrl >> 24) & 0xFFU;
        uint32_t edci = (ev.ctrl >> 16) & 0x1FU;
        uint32_t cc = (ev.status >> 24) & 0xFFU;
        if (eslot == slot_id && edci == dci) {
          if (ev.param == status_pa) {
            return (cc == 1U || cc == 13U) ? 1U : 0U;
          }
          if (cc != 1U && cc != 13U) {
            return 0U; /* STALL / transaction error on earlier stage */
          }
        }
      }
    } else {
      xhci_pause();
    }
  }
  return 0;
}

static uint32_t xhci_ctrl_xfer(uint32_t dev_idx, uint8_t bmReqType, uint8_t bReq,
                               uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                               uint8_t *data_buf) {
  XhciHidDev *d = &g_hid_devs[dev_idx];
  XhciTrb *ring = g_ep0_ring[dev_idx];
  uint64_t setup_pkt = (uint64_t)bmReqType
                     | ((uint64_t)bReq << 8)
                     | ((uint64_t)wValue << 16)
                     | ((uint64_t)wIndex << 32)
                     | ((uint64_t)wLength << 48);
  uint32_t is_in = (bmReqType & 0x80U) ? 1U : 0U;
  uint32_t trt = (wLength == 0U) ? 0U : (is_in ? 3U : 2U);

  /* Setup Stage TRB: IDT=1 (bit 6), TRT in bits [17:16], length=8 */
  (void)xhci_ring_push(ring, &d->ep0_enq, &d->ep0_cycle,
                       setup_pkt, 8U,
                       (TRB_TYPE_SETUP << 10) | (1U << 6) | (trt << 16));

  if (wLength > 0U && data_buf) {
    /* Data Stage TRB: DIR=is_in (bit 16) */
    (void)xhci_ring_push(ring, &d->ep0_enq, &d->ep0_cycle,
                         (uint64_t)(uintptr_t)data_buf, (uint32_t)wLength,
                         (TRB_TYPE_DATA << 10) | (is_in << 16));
  }

  /* Status Stage TRB: IOC=1 (bit 5), DIR=0 if Data IN else 1 */
  uint32_t st_dir = (wLength > 0U && is_in) ? 0U : 1U;
  uint64_t st_pa = xhci_ring_push(ring, &d->ep0_enq, &d->ep0_cycle,
                                  0ULL, 0U,
                                  (TRB_TYPE_STATUS << 10) | (1U << 5) | (st_dir << 16));

  xhci_ring_db(d->slot_id, 1U); /* EP0 DCI = 1 */
  return xhci_wait_xfer(d->slot_id, 1U, st_pa);
}

static void xhci_arm_intr_in(uint32_t dev_idx) {
  XhciHidDev *d = &g_hid_devs[dev_idx];
  uint32_t len = (d->intr_mps > 0U && d->intr_mps <= 64U) ? d->intr_mps : 8U;
  xhci_zero(g_hid_buf[dev_idx], 64U);
  /* Normal TRB: Type=1, ISP=1 (bit 2), IOC=1 (bit 5) */
  (void)xhci_ring_push(g_intr_ring[dev_idx], &d->intr_enq, &d->intr_cycle,
                       (uint64_t)(uintptr_t)g_hid_buf[dev_idx], len,
                       (TRB_TYPE_NORMAL << 10) | (1U << 5) | (1U << 2));
  xhci_ring_db(d->slot_id, d->intr_dci);
}

static uint32_t *xhci_in_entry(uint32_t idx) {
  return (uint32_t *)(void *)(g_in_ctx + (uint64_t)idx * (uint64_t)g_ctx_sz);
}

static uint32_t *xhci_out_entry(uint32_t dev_idx, uint32_t idx) {
  return (uint32_t *)(void *)(g_out_ctx[dev_idx] + (uint64_t)idx * (uint64_t)g_ctx_sz);
}

static void xhci_bios_handoff(uint64_t bar0, uint32_t hccparams1) {
  uint32_t off = ((hccparams1 >> 16) & 0xFFFFU) * 4U;
  for (uint32_t hops = 0; hops < 64U && off != 0U; hops++) {
    uint32_t cap = xhci_r32(bar0, off);
    uint32_t id = cap & 0xFFU;
    uint32_t next = ((cap >> 8) & 0xFFU) * 4U;
    if (id == 1U) {
      /* USBLEGSUP: claim OS ownership (bit 24) and wait for BIOS ownership (bit 16) to clear. */
      xhci_w32(bar0, off, cap | (1U << 24));
      for (uint32_t spin = 0; spin < 2000000U; spin++) {
        if ((xhci_r32(bar0, off) & (1U << 16)) == 0U) break;
        xhci_pause();
      }
      /* Disable BIOS legacy SMIs in USBLEGCTLSTS (off + 4). */
      uint32_t ctl = xhci_r32(bar0, off + 4U);
      ctl &= 0x000E1FEEU;
      ctl |= 0xE0000000U;
      xhci_w32(bar0, off + 4U, ctl);
      return;
    }
    if (next == 0U) break;
    off += next;
  }
}

static uint32_t xhci_enumerate_port(uint32_t port_num, uint32_t dev_idx) {
  uint32_t portsc_off = 0x400U + (port_num - 1U) * 0x10U;
  uint32_t ps = xhci_r32(g_op_base, portsc_off);
  if ((ps & 1U) == 0U) return 0U; /* CCS == 0: nothing attached */

  /* USB2 ports need Port Reset (PR) to enter Enabled state; preserve PP (bit 9) only! */
  if ((ps & 2U) == 0U) {
    xhci_w32(g_op_base, portsc_off, (ps & (1U << 9)) | (1U << 4));
    for (uint32_t spin = 0; spin < 2000000U; spin++) {
      uint32_t cur = xhci_r32(g_op_base, portsc_off);
      if ((cur & (1U << 21)) != 0U || ((cur & (1U << 4)) == 0U && (cur & 2U) != 0U)) break;
      xhci_pause();
    }
    ps = xhci_r32(g_op_base, portsc_off);
    xhci_w32(g_op_base, portsc_off, (ps & (1U << 9)) | 0x00FE0000U); /* clear RW1C status bits */
    xhci_spin_delay(20000U);
    ps = xhci_r32(g_op_base, portsc_off);
  }
  if ((ps & 3U) != 3U) return 0U; /* Not connected + enabled */

  uint32_t speed = (ps >> 10) & 0xFU;
  uint32_t ep0_mps = 8U;
  if (speed == 3U) ep0_mps = 64U;
  else if (speed >= 4U) ep0_mps = 512U;

  /* 1. Enable Slot */
  uint64_t cmd_pa = xhci_ring_push(g_cmd_ring, &g_cmd_enq, &g_cmd_cycle,
                                   0ULL, 0U, (TRB_TYPE_EN_SLOT << 10));
  xhci_ring_db(0U, 0U);
  XhciTrb ev;
  if (!xhci_wait_cmd(cmd_pa, &ev)) return 0U;
  uint32_t slot_id = (ev.ctrl >> 24) & 0xFFU;
  if (slot_id < 1U || slot_id > g_max_slots) return 0U;

  /* 2. Address Device (BSR = 0) */
  XhciHidDev *d = &g_hid_devs[dev_idx];
  xhci_zero(d, (uint32_t)sizeof(*d));
  d->slot_id = slot_id;
  d->port_num = port_num;
  d->speed = speed;
  d->ep0_enq = 0;
  d->ep0_cycle = 1;
  d->intr_enq = 0;
  d->intr_cycle = 1;

  xhci_zero(g_out_ctx[dev_idx], sizeof(g_out_ctx[dev_idx]));
  xhci_zero(g_ep0_ring[dev_idx], sizeof(g_ep0_ring[dev_idx]));
  xhci_zero(g_intr_ring[dev_idx], sizeof(g_intr_ring[dev_idx]));
  xhci_zero(g_in_ctx, sizeof(g_in_ctx));

  g_dcbaa[slot_id] = (uint64_t)(uintptr_t)g_out_ctx[dev_idx];
  xhci_mfence();

  uint32_t *icc = xhci_in_entry(0U);
  icc[1] = (1U << 0) | (1U << 1); /* Add Slot + EP0 */

  uint32_t *sc = xhci_in_entry(1U);
  sc[0] = (1U << 27) | (speed << 20); /* ContextEntries=1, Speed */
  sc[1] = (port_num << 16);           /* RootHubPortNumber (1-based) */

  uint32_t *ep0 = xhci_in_entry(2U);
  ep0[1] = (3U << 1) | (4U << 3) | (ep0_mps << 16); /* CErr=3, Control BiDir, MPS */
  uint64_t ep0_deq = (uint64_t)(uintptr_t)g_ep0_ring[dev_idx] | 1ULL;
  ep0[2] = (uint32_t)(ep0_deq & 0xFFFFFFFFULL);
  ep0[3] = (uint32_t)(ep0_deq >> 32);
  ep0[4] = 8U; /* AverageTRBLength */

  xhci_mfence();
  cmd_pa = xhci_ring_push(g_cmd_ring, &g_cmd_enq, &g_cmd_cycle,
                          (uint64_t)(uintptr_t)g_in_ctx, 0U,
                          (TRB_TYPE_ADDR_DEV << 10) | (slot_id << 24));
  xhci_ring_db(0U, 0U);
  if (!xhci_wait_cmd(cmd_pa, &ev)) return 0U;

  /* 3. GET_DESCRIPTOR(Device, 8 bytes) to learn real bMaxPacketSize0 */
  xhci_zero(g_ctrl_buf, 64U);
  if (xhci_ctrl_xfer(dev_idx, 0x80U, 0x06U, 0x0100U, 0U, 8U, g_ctrl_buf)) {
    uint32_t real_mps = g_ctrl_buf[7];
    if (speed == 1U && real_mps >= 8U && real_mps <= 64U && real_mps != ep0_mps) {
      xhci_zero(g_in_ctx, sizeof(g_in_ctx));
      icc = xhci_in_entry(0U);
      icc[1] = (1U << 1);
      ep0 = xhci_in_entry(2U);
      ep0[1] = (3U << 1) | (4U << 3) | (real_mps << 16);
      xhci_mfence();
      cmd_pa = xhci_ring_push(g_cmd_ring, &g_cmd_enq, &g_cmd_cycle,
                              (uint64_t)(uintptr_t)g_in_ctx, 0U,
                              (TRB_TYPE_EVAL_CTX << 10) | (slot_id << 24));
      xhci_ring_db(0U, 0U);
      (void)xhci_wait_cmd(cmd_pa, &ev);
    }
  }

  /* 4. GET_DESCRIPTOR(Configuration, 9 bytes then full length <= 256) */
  xhci_zero(g_ctrl_buf, 256U);
  if (!xhci_ctrl_xfer(dev_idx, 0x80U, 0x06U, 0x0200U, 0U, 9U, g_ctrl_buf)) return 0U;
  uint16_t tot_len = (uint16_t)g_ctrl_buf[2] | ((uint16_t)g_ctrl_buf[3] << 8);
  if (tot_len < 9U) return 0U;
  if (tot_len > 256U) tot_len = 256U;
  uint8_t cfg_val = g_ctrl_buf[5];
  if (cfg_val == 0U) cfg_val = 1U;

  xhci_zero(g_ctrl_buf, 256U);
  if (!xhci_ctrl_xfer(dev_idx, 0x80U, 0x06U, 0x0200U, 0U, tot_len, g_ctrl_buf)) return 0U;

  /* Parse descriptors for HID Keyboard (protocol 1) or HID Mouse (protocol 2) + Interrupt IN EP */
  uint32_t found_kind = OA_XHCI_EVT_NONE;
  uint8_t iface_num = 0;
  uint32_t cur_iface_kind = OA_XHCI_EVT_NONE;
  uint32_t intr_dci = 0;
  uint32_t intr_mps = 8U;
  uint8_t intr_binterval = 10U;

  uint32_t off = 0;
  while (off + 2U <= tot_len) {
    uint8_t dlen = g_ctrl_buf[off];
    uint8_t dtype = g_ctrl_buf[off + 1U];
    if (dlen < 2U || off + dlen > tot_len) break;
    if (dtype == 4U && dlen >= 9U) {
      /* Interface Descriptor */
      uint8_t iclass = g_ctrl_buf[off + 5U];
      uint8_t iproto = g_ctrl_buf[off + 7U];
      if (iclass == 3U && (iproto == 1U || iproto == 2U)) {
        cur_iface_kind = (iproto == 1U) ? OA_XHCI_EVT_KBD : OA_XHCI_EVT_MOUSE;
        iface_num = g_ctrl_buf[off + 2U];
      } else {
        cur_iface_kind = OA_XHCI_EVT_NONE;
      }
    } else if (dtype == 5U && dlen >= 7U && cur_iface_kind != OA_XHCI_EVT_NONE && found_kind == OA_XHCI_EVT_NONE) {
      /* Endpoint Descriptor */
      uint8_t ep_addr = g_ctrl_buf[off + 2U];
      uint8_t ep_attr = g_ctrl_buf[off + 3U];
      if ((ep_addr & 0x80U) != 0U && (ep_attr & 3U) == 3U) {
        uint32_t ep_num = ep_addr & 0x0FU;
        if (ep_num >= 1U && ep_num <= 15U) {
          intr_dci = ep_num * 2U + 1U;
          intr_mps = ((uint32_t)g_ctrl_buf[off + 4U] | ((uint32_t)g_ctrl_buf[off + 5U] << 8)) & 0x7FFU;
          if (intr_mps < 3U) intr_mps = 8U;
          if (intr_mps > 64U) intr_mps = 64U;
          intr_binterval = g_ctrl_buf[off + 6U];
          found_kind = cur_iface_kind;
        }
      }
    }
    off += dlen;
  }

  if (found_kind == OA_XHCI_EVT_NONE || intr_dci < 3U || intr_dci > 31U) return 0U;

  /* 5. SET_CONFIGURATION, SET_PROTOCOL(Boot=0), SET_IDLE(0) */
  if (!xhci_ctrl_xfer(dev_idx, 0x00U, 0x09U, (uint16_t)cfg_val, 0U, 0U, NULL)) return 0U;
  (void)xhci_ctrl_xfer(dev_idx, 0x21U, 0x0BU, 0U, (uint16_t)iface_num, 0U, NULL);
  (void)xhci_ctrl_xfer(dev_idx, 0x21U, 0x0AU, 0U, (uint16_t)iface_num, 0U, NULL);

  /* 6. Configure Endpoint for Interrupt IN DCI */
  xhci_zero(g_in_ctx, sizeof(g_in_ctx));
  icc = xhci_in_entry(0U);
  icc[1] = (1U << 0) | (1U << intr_dci);

  uint32_t *out_sc = xhci_out_entry(dev_idx, 0U);
  sc = xhci_in_entry(1U);
  for (uint32_t i = 0; i < 8U; i++) sc[i] = out_sc[i];
  sc[0] = (sc[0] & ~(0x1FU << 27)) | (intr_dci << 27);

  uint32_t iv_exp = 6U; /* 2^6 * 125us = 8 ms default */
  if (speed >= 3U && intr_binterval >= 1U && intr_binterval <= 16U) {
    iv_exp = (uint32_t)(intr_binterval - 1U);
  }

  uint32_t *ep = xhci_in_entry(1U + intr_dci);
  ep[0] = (iv_exp << 16);
  ep[1] = (3U << 1) | (7U << 3) | (intr_mps << 16); /* CErr=3, Interrupt IN (7), MPS */
  uint64_t intr_deq = (uint64_t)(uintptr_t)g_intr_ring[dev_idx] | 1ULL;
  ep[2] = (uint32_t)(intr_deq & 0xFFFFFFFFULL);
  ep[3] = (uint32_t)(intr_deq >> 32);
  ep[4] = intr_mps | (intr_mps << 16); /* AvgTRBLen | MaxESITPayloadLo */

  xhci_mfence();
  cmd_pa = xhci_ring_push(g_cmd_ring, &g_cmd_enq, &g_cmd_cycle,
                          (uint64_t)(uintptr_t)g_in_ctx, 0U,
                          (TRB_TYPE_CFG_EP << 10) | (slot_id << 24));
  xhci_ring_db(0U, 0U);
  if (!xhci_wait_cmd(cmd_pa, &ev)) return 0U;

  /* 7. Activate HID device & post initial Interrupt IN TRB */
  d->active = 1U;
  d->kind = found_kind;
  d->intr_dci = intr_dci;
  d->intr_mps = intr_mps;
  xhci_arm_intr_in(dev_idx);
  return found_kind;
}

uint32_t xhci_hw_init(uint64_t ecam_base, XhciInfo *out_info) {
  g_ready = 0;
  g_evt_q_head = 0;
  g_evt_q_tail = 0;
  xhci_zero(g_hid_devs, (uint32_t)sizeof(g_hid_devs));
  if (out_info) xhci_zero(out_info, (uint32_t)sizeof(*out_info));

  uint64_t bar0 = 0;
  uint32_t found_bdf = 0;
  uint32_t found_vd = 0;

  for (uint32_t pass = 0; pass < 2U && bar0 == 0ULL; pass++) {
    uint64_t cfg = (pass == 0U) ? ecam_base : 0ULL;
    if (pass == 0U && ecam_base == 0ULL) continue;
    for (uint8_t bus = 0; bus < 16U && bar0 == 0ULL; bus++) {
      for (uint8_t dev = 0; dev < 32U && bar0 == 0ULL; dev++) {
        for (uint8_t fn = 0; fn < 8U && bar0 == 0ULL; fn++) {
          uint32_t vd = xhci_pci_r32(cfg, bus, dev, fn, 0x00U);
          if ((vd & 0xFFFFU) == 0xFFFFU) {
            if (fn == 0U) break;
            continue;
          }
          uint32_t cc = xhci_pci_r32(cfg, bus, dev, fn, 0x08U);
          if (((cc >> 8) & 0xFFFFFFU) == 0x0C0330U) {
            uint32_t cmd = xhci_pci_r32(cfg, bus, dev, fn, 0x04U);
            xhci_pci_w32(cfg, bus, dev, fn, 0x04U, (cmd & 0xFFFFU) | 0x0406U);
            uint64_t b = xhci_pci_bar0(cfg, bus, dev, fn);
            if (b != 0ULL) {
              bar0 = b;
              found_bdf = ((uint32_t)bus << 8) | ((uint32_t)dev << 3) | (uint32_t)fn;
              found_vd = vd;
              break;
            }
          }
          uint32_t hdr = xhci_pci_r32(cfg, bus, dev, fn, 0x0CU);
          if (fn == 0U && (((hdr >> 16) & 0x80U) == 0U)) break;
        }
      }
    }
  }
  if (bar0 == 0ULL) return 0U;

  uint32_t cap0 = xhci_r32(bar0, 0x00U);
  uint32_t caplen = cap0 & 0xFFU;
  uint32_t hcsparams1 = xhci_r32(bar0, 0x04U);
  uint32_t hcsparams2 = xhci_r32(bar0, 0x08U);
  uint32_t hccparams1 = xhci_r32(bar0, 0x10U);
  uint32_t dboff = xhci_r32(bar0, 0x14U) & ~0x3U;
  uint32_t rtsoff = xhci_r32(bar0, 0x18U) & ~0x1FU;
  if (caplen < 0x20U || dboff == 0U || rtsoff == 0U) return 0U;

  g_op_base = bar0 + (uint64_t)caplen;
  g_db_base = bar0 + (uint64_t)dboff;
  g_rt_base = bar0 + (uint64_t)rtsoff;
  g_ctx_sz = ((hccparams1 & (1U << 2)) != 0U) ? 64U : 32U;
  g_max_slots = hcsparams1 & 0xFFU;
  g_max_ports = (hcsparams1 >> 24) & 0xFFU;
  if (g_max_slots > 32U) g_max_slots = 32U;
  if (g_max_slots == 0U || g_max_ports == 0U) return 0U;

  /* 1. BIOS -> OS handoff via USBLEGSUP extended capability */
  xhci_bios_handoff(bar0, hccparams1);

  /* 2. Wait CNR clear, halt controller, reset controller */
  for (uint32_t spin = 0; spin < 2000000U; spin++) {
    if ((xhci_r32(g_op_base, 0x04U) & (1U << 11)) == 0U) break;
    xhci_pause();
  }
  uint32_t usbcmd = xhci_r32(g_op_base, 0x00U);
  xhci_w32(g_op_base, 0x00U, usbcmd & ~1U);
  for (uint32_t spin = 0; spin < 2000000U; spin++) {
    if ((xhci_r32(g_op_base, 0x04U) & 1U) != 0U) break;
    xhci_pause();
  }
  xhci_w32(g_op_base, 0x00U, (1U << 1)); /* HCRST */
  for (uint32_t spin = 0; spin < 4000000U; spin++) {
    uint32_t c = xhci_r32(g_op_base, 0x00U);
    uint32_t s = xhci_r32(g_op_base, 0x04U);
    if ((c & (1U << 1)) == 0U && (s & (1U << 11)) == 0U) break;
    xhci_pause();
  }
  if ((xhci_r32(g_op_base, 0x04U) & (1U << 11)) != 0U) return 0U;

  /* 3. Program CONFIG, DCBAAP (+ scratchpad buffers), Command Ring, Event Ring (ERST) */
  xhci_w32(g_op_base, 0x38U, g_max_slots);
  xhci_zero(g_dcbaa, sizeof(g_dcbaa));

  uint32_t max_sp = (((hcsparams2 >> 21) & 0x1FU) << 5) | ((hcsparams2 >> 27) & 0x1FU);
  if (max_sp > XHCI_MAX_SCRATCH) max_sp = XHCI_MAX_SCRATCH;
  if (max_sp > 0U) {
    for (uint32_t i = 0; i < max_sp; i++) {
      xhci_zero(g_scratch_pages[i], 4096U);
      g_scratch_arr[i] = (uint64_t)(uintptr_t)g_scratch_pages[i];
    }
    g_dcbaa[0] = (uint64_t)(uintptr_t)g_scratch_arr;
  }
  xhci_w64(g_op_base, 0x30U, (uint64_t)(uintptr_t)g_dcbaa);

  xhci_zero(g_cmd_ring, sizeof(g_cmd_ring));
  g_cmd_enq = 0;
  g_cmd_cycle = 1;
  xhci_w64(g_op_base, 0x18U, (uint64_t)(uintptr_t)g_cmd_ring | 1ULL);

  xhci_zero(g_evt_ring, sizeof(g_evt_ring));
  g_evt_deq = 0;
  g_evt_cycle = 1;
  g_erst[0].base = (uint64_t)(uintptr_t)g_evt_ring;
  g_erst[0].size = XHCI_RING_TRBS;
  g_erst[0].rsvd = 0;
  xhci_mfence();

  uint64_t ir0 = g_rt_base + 0x20ULL;
  xhci_w32(ir0, 0x00U, 0U); /* IMAN polled */
  xhci_w32(ir0, 0x08U, 1U); /* ERSTSZ = 1 */
  xhci_w64(ir0, 0x18U, (uint64_t)(uintptr_t)g_evt_ring | (1ULL << 3));
  xhci_w64(ir0, 0x10U, (uint64_t)(uintptr_t)g_erst);
  xhci_w32(g_op_base, 0x14U, 0U); /* DNCTRL */

  /* 4. Start xHCI controller (USBCMD.RS = 1) */
  xhci_mfence();
  xhci_w32(g_op_base, 0x00U, 1U);
  for (uint32_t spin = 0; spin < 2000000U; spin++) {
    if ((xhci_r32(g_op_base, 0x04U) & 1U) == 0U) break;
    xhci_pause();
  }
  if ((xhci_r32(g_op_base, 0x04U) & 1U) != 0U) return 0U;
  xhci_spin_delay(50000U);

  /* 5. Scan root hub ports and enumerate USB HID boot keyboards & mice */
  uint32_t dev_idx = 0;
  uint32_t kbd_slot = 0;
  uint32_t mouse_slot = 0;
  for (uint32_t p = 1U; p <= g_max_ports && dev_idx < XHCI_MAX_DEV_SLOTS; p++) {
    uint32_t kind = xhci_enumerate_port(p, dev_idx);
    if (kind != OA_XHCI_EVT_NONE) {
      if (kind == OA_XHCI_EVT_KBD && kbd_slot == 0U) kbd_slot = g_hid_devs[dev_idx].slot_id;
      if (kind == OA_XHCI_EVT_MOUSE && mouse_slot == 0U) mouse_slot = g_hid_devs[dev_idx].slot_id;
      dev_idx++;
    }
  }

  g_ready = 1U;
  if (out_info) {
    out_info->ready = 1U;
    out_info->pci_bdf = found_bdf;
    out_info->vendor_device = found_vd;
    out_info->mmio_base = bar0;
    out_info->max_slots = g_max_slots;
    out_info->max_ports = g_max_ports;
    out_info->kbd_slot = kbd_slot;
    out_info->mouse_slot = mouse_slot;
    out_info->hid_devices = dev_idx;
  }
  return 1U;
}

uint32_t xhci_hw_poll_event(XhciRawEvent *out_evt) {
  if (!g_ready || !out_evt) return OA_XHCI_EVT_NONE;

  /* Drain pending hardware Transfer Events into software FIFO and re-arm Interrupt IN TRBs. */
  for (uint32_t iter = 0; iter < 16U; iter++) {
    XhciTrb ev;
    if (!xhci_pop_hw_event(&ev)) break;
    uint32_t ty = (ev.ctrl >> 10) & 0x3FU;
    if (ty != TRB_TYPE_XFER_EVT) continue;
    uint32_t eslot = (ev.ctrl >> 24) & 0xFFU;
    uint32_t edci = (ev.ctrl >> 16) & 0x1FU;
    uint32_t cc = (ev.status >> 24) & 0xFFU;
    for (uint32_t i = 0; i < XHCI_MAX_DEV_SLOTS; i++) {
      XhciHidDev *d = &g_hid_devs[i];
      if (!d->active || d->slot_id != eslot || d->intr_dci != edci) continue;
      if (cc == 1U || cc == 13U) {
        uint8_t rep[8];
        for (uint32_t k = 0; k < 8U; k++) rep[k] = g_hid_buf[i][k];
        if (d->kind == OA_XHCI_EVT_KBD) {
          /* Emit report only when a newly pressed keycode appears (ignore pure releases/duplicates). */
          uint8_t filtered[8];
          filtered[0] = rep[0];
          filtered[1] = 0;
          uint32_t out_n = 2U;
          for (uint32_t k = 2U; k < 8U; k++) {
            uint8_t code = rep[k];
            if (code < 0x04U) continue;
            uint32_t seen = 0U;
            for (uint32_t p = 2U; p < 8U; p++) {
              if (d->prev_kbd[p] == code) { seen = 1U; break; }
            }
            if (!seen && out_n < 8U) filtered[out_n++] = code;
          }
          while (out_n < 8U) filtered[out_n++] = 0;
          for (uint32_t k = 0; k < 8U; k++) d->prev_kbd[k] = rep[k];
          if (filtered[2] >= 0x04U) {
            xhci_evt_q_push(OA_XHCI_EVT_KBD, d->slot_id, filtered);
          }
        } else if (d->kind == OA_XHCI_EVT_MOUSE) {
          if (rep[0] != 0U || rep[1] != 0U || rep[2] != 0U) {
            xhci_evt_q_push(OA_XHCI_EVT_MOUSE, d->slot_id, rep);
          }
        }
      }
      /* Always re-arm Interrupt IN TRB so subsequent keystrokes/mouse moves keep flowing! */
      xhci_arm_intr_in(i);
      break;
    }
  }

  if (g_evt_q_head == g_evt_q_tail) return OA_XHCI_EVT_NONE;
  *out_evt = g_evt_q[g_evt_q_head];
  g_evt_q_head = (g_evt_q_head + 1U) % XHCI_EVT_Q_CAP;
  return out_evt->kind;
}
