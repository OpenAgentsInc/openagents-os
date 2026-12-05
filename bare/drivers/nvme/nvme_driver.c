/* Firm reason: 6 (freestanding zero-libc Native PCIe NVMe 1.4+ controller driver & crash-safe dual-slot A/B CRC32 persistent state store implementation) */
#include "nvme_driver.h"
#include <stddef.h>

/* ---- Freestanding x86_64 I/O, MMIO & Barrier Primitives ---- */

static inline void nvme_outl(uint16_t port, uint32_t v) {
  __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}
static inline uint32_t nvme_inl(uint16_t port) {
  uint32_t v;
  __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}
static inline void nvme_mfence(void) {
  __asm__ volatile("mfence" ::: "memory");
}
static inline void nvme_pause(void) {
  __asm__ volatile("pause" ::: "memory");
}

static inline uint32_t nvme_r32(uint64_t base, uint32_t off) {
  return *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off);
}
static inline void nvme_w32(uint64_t base, uint32_t off, uint32_t v) {
  *(volatile uint32_t *)(uintptr_t)(base + (uint64_t)off) = v;
}
static inline uint64_t nvme_r64(uint64_t base, uint32_t off) {
  uint32_t lo = nvme_r32(base, off);
  uint32_t hi = nvme_r32(base, off + 4U);
  return (uint64_t)lo | ((uint64_t)hi << 32);
}
static inline void nvme_w64(uint64_t base, uint32_t off, uint64_t v) {
  nvme_w32(base, off, (uint32_t)(v & 0xFFFFFFFFULL));
  nvme_w32(base, off + 4U, (uint32_t)(v >> 32));
}

static void nvme_zero(void *dst, uint32_t n) {
  volatile uint8_t *p = (volatile uint8_t *)dst;
  for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

static void nvme_copy(uint8_t *dst, const uint8_t *src, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) dst[i] = src[i];
}

/* ---- PCI Config Space Access (ECAM + legacy 0xCF8/0xCFC fallback) ---- */

static uint32_t nvme_pci_r32(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
  if (ecam != 0) {
    uint64_t a = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + (uint64_t)(off & 0xFCU);
    return *(volatile uint32_t *)(uintptr_t)a;
  }
  uint32_t addr = 0x80000000U | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (uint32_t)(off & 0xFCU);
  nvme_outl(0xCF8, addr);
  return nvme_inl(0xCFC);
}

static void nvme_pci_w32(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v) {
  if (ecam != 0) {
    uint64_t a = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12) + (uint64_t)(off & 0xFCU);
    *(volatile uint32_t *)(uintptr_t)a = v;
    return;
  }
  uint32_t addr = 0x80000000U | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (uint32_t)(off & 0xFCU);
  nvme_outl(0xCF8, addr);
  nvme_outl(0xCFC, v);
}

static uint64_t nvme_pci_bar0(uint64_t ecam, uint8_t bus, uint8_t dev, uint8_t fn) {
  uint32_t lo = nvme_pci_r32(ecam, bus, dev, fn, 0x10U);
  if (lo & 1U) return 0ULL;
  uint64_t base = (uint64_t)(lo & ~0xFU);
  if (((lo >> 1) & 3U) == 2U) {
    uint32_t hi = nvme_pci_r32(ecam, bus, dev, fn, 0x14U);
    base |= ((uint64_t)hi << 32);
  }
  return base;
}

/* ---- NVMe Queue Structures ---- */

#define NVME_Q_DEPTH 16U

typedef struct __attribute__((packed)) {
  uint32_t cdw0;
  uint32_t nsid;
  uint32_t rsvd2;
  uint32_t rsvd3;
  uint64_t mptr;
  uint64_t prp1;
  uint64_t prp2;
  uint32_t cdw10;
  uint32_t cdw11;
  uint32_t cdw12;
  uint32_t cdw13;
  uint32_t cdw14;
  uint32_t cdw15;
} NvmeSqe;

typedef struct __attribute__((packed)) {
  uint32_t dw0;
  uint32_t dw1;
  uint32_t sq_head_id;
  uint32_t cid_status;
} NvmeCqe;

static NvmeSqe g_admin_sq[NVME_Q_DEPTH] __attribute__((aligned(4096)));
static NvmeCqe g_admin_cq[NVME_Q_DEPTH] __attribute__((aligned(4096)));
static NvmeSqe g_io_sq[NVME_Q_DEPTH]    __attribute__((aligned(4096)));
static NvmeCqe g_io_cq[NVME_Q_DEPTH]    __attribute__((aligned(4096)));
static uint8_t g_id_buf[4096]           __attribute__((aligned(4096)));
static uint8_t g_io_buf[4096]           __attribute__((aligned(4096)));
static uint8_t g_slot_a_buf[4096]       __attribute__((aligned(4096)));
static uint8_t g_slot_b_buf[4096]       __attribute__((aligned(4096)));

static uint64_t g_nvme_bar0 = 0;
static uint32_t g_dstrd_bytes = 4;
static uint32_t g_q_depth = NVME_Q_DEPTH;
static uint32_t g_block_size = 512;
static uint64_t g_nsze_lbas = 0;
static uint32_t g_nvme_ready = 0;

static uint32_t g_admin_sq_tail = 0;
static uint32_t g_admin_cq_head = 0;
static uint32_t g_admin_cq_phase = 1;

static uint32_t g_io_sq_tail = 0;
static uint32_t g_io_cq_head = 0;
static uint32_t g_io_cq_phase = 1;
static uint16_t g_next_cid = 1;

static uint64_t g_state_gen = 0;
static uint32_t g_next_write_slot = 0; /* 0 = Slot A, 1 = Slot B */

static uint32_t nvme_submit_sync(NvmeSqe *sq, NvmeCqe *cq,
                                 uint32_t *sq_tail, uint32_t *cq_head, uint32_t *cq_phase,
                                 uint32_t qid, const NvmeSqe *cmd) {
  uint32_t tail = *sq_tail;
  uint16_t cid = g_next_cid++;
  if (g_next_cid == 0U) g_next_cid = 1U;

  NvmeSqe entry = *cmd;
  entry.cdw0 = (entry.cdw0 & 0xFFFFU) | ((uint32_t)cid << 16);

  volatile uint32_t *dst = (volatile uint32_t *)&sq[tail];
  const uint32_t *src = (const uint32_t *)&entry;
  for (uint32_t i = 0; i < 16U; i++) dst[i] = src[i];
  nvme_mfence();

  tail++;
  if (tail == g_q_depth) tail = 0U;
  *sq_tail = tail;

  /* Ring Submission Queue Tail Doorbell: 0x1000 + (2 * qid) * dstrd_bytes */
  nvme_w32(g_nvme_bar0, 0x1000U + (2U * qid) * g_dstrd_bytes, tail);

  uint32_t head = *cq_head;
  uint32_t phase = *cq_phase;
  volatile NvmeCqe *cqe = &cq[head];
  uint32_t done = 0U;
  uint32_t cid_status = 0U;

  for (uint32_t spin = 0; spin < 8000000U; spin++) {
    nvme_mfence();
    cid_status = cqe->cid_status;
    if (((cid_status >> 16) & 1U) == phase) {
      done = 1U;
      break;
    }
    nvme_pause();
  }
  if (!done) return 0U;

  head++;
  if (head == g_q_depth) {
    head = 0U;
    phase ^= 1U;
  }
  *cq_head = head;
  *cq_phase = phase;

  /* Ring Completion Queue Head Doorbell: 0x1000 + (2 * qid + 1) * dstrd_bytes */
  nvme_w32(g_nvme_bar0, 0x1000U + (2U * qid + 1U) * g_dstrd_bytes, head);

  uint32_t status = (cid_status >> 17) & 0x7FFFU;
  uint16_t got_cid = (uint16_t)(cid_status & 0xFFFFU);
  return (status == 0U && got_cid == cid) ? 1U : 0U;
}

static void nvme_trim_ascii(char *dst, uint32_t cap, const uint8_t *src, uint32_t len) {
  uint32_t n = (len < cap - 1U) ? len : (cap - 1U);
  while (n > 0U && (src[n - 1U] == ' ' || src[n - 1U] == 0U)) n--;
  for (uint32_t i = 0; i < n; i++) {
    uint8_t c = src[i];
    dst[i] = (c >= 32U && c < 127U) ? (char)c : '_';
  }
  dst[n] = '\0';
}

uint32_t nvme_hw_init(uint64_t ecam_base, NvmeInfo *out_info) {
  g_nvme_ready = 0;
  g_state_gen = 0;
  g_next_write_slot = 0;
  if (out_info) nvme_zero(out_info, (uint32_t)sizeof(*out_info));

  uint64_t bar0 = 0;
  uint32_t found_bdf = 0;
  uint32_t found_vd = 0;

  for (uint32_t pass = 0; pass < 2U && bar0 == 0ULL; pass++) {
    uint64_t cfg = (pass == 0U) ? ecam_base : 0ULL;
    if (pass == 0U && ecam_base == 0ULL) continue;
    for (uint8_t bus = 0; bus < 16U && bar0 == 0ULL; bus++) {
      for (uint8_t dev = 0; dev < 32U && bar0 == 0ULL; dev++) {
        for (uint8_t fn = 0; fn < 8U && bar0 == 0ULL; fn++) {
          uint32_t vd = nvme_pci_r32(cfg, bus, dev, fn, 0x00U);
          if ((vd & 0xFFFFU) == 0xFFFFU) {
            if (fn == 0U) break;
            continue;
          }
          uint32_t cc = nvme_pci_r32(cfg, bus, dev, fn, 0x08U);
          if (((cc >> 8) & 0xFFFFFFU) == 0x010802U) {
            uint32_t cmd = nvme_pci_r32(cfg, bus, dev, fn, 0x04U);
            nvme_pci_w32(cfg, bus, dev, fn, 0x04U, (cmd & 0xFFFFU) | 0x0406U);
            uint64_t b = nvme_pci_bar0(cfg, bus, dev, fn);
            if (b != 0ULL) {
              bar0 = b;
              found_bdf = ((uint32_t)bus << 8) | ((uint32_t)dev << 3) | (uint32_t)fn;
              found_vd = vd;
              break;
            }
          }
          uint32_t hdr = nvme_pci_r32(cfg, bus, dev, fn, 0x0CU);
          if (fn == 0U && (((hdr >> 16) & 0x80U) == 0U)) break;
        }
      }
    }
  }
  if (bar0 == 0ULL) return 0U;

  g_nvme_bar0 = bar0;
  uint64_t cap = nvme_r64(bar0, 0x00U);
  uint32_t vs = nvme_r32(bar0, 0x08U);
  uint32_t mqes = (uint32_t)(cap & 0xFFFFULL) + 1U;
  uint32_t dstrd = (uint32_t)((cap >> 32) & 0xFULL);
  g_dstrd_bytes = 4U << dstrd;
  g_q_depth = (mqes < NVME_Q_DEPTH) ? mqes : NVME_Q_DEPTH;
  if (g_q_depth < 2U) return 0U;

  /* 1. Mask interrupts and disable controller (CC.EN = 0), wait for CSTS.RDY == 0. */
  nvme_w32(bar0, 0x0CU, 0xFFFFFFFFU); /* INTMS */
  nvme_w32(bar0, 0x14U, 0U);          /* CC = 0 */
  uint32_t disabled = 0U;
  for (uint32_t spin = 0; spin < 4000000U; spin++) {
    if ((nvme_r32(bar0, 0x1CU) & 1U) == 0U) { disabled = 1U; break; }
    nvme_pause();
  }
  if (!disabled) return 0U;

  /* 2. Zero Admin & IO queues and program AQA / ASQ / ACQ. */
  nvme_zero(g_admin_sq, sizeof(g_admin_sq));
  nvme_zero(g_admin_cq, sizeof(g_admin_cq));
  nvme_zero(g_io_sq, sizeof(g_io_sq));
  nvme_zero(g_io_cq, sizeof(g_io_cq));
  g_admin_sq_tail = 0U;
  g_admin_cq_head = 0U;
  g_admin_cq_phase = 1U;
  g_io_sq_tail = 0U;
  g_io_cq_head = 0U;
  g_io_cq_phase = 1U;

  uint32_t aqa = ((g_q_depth - 1U) << 16) | (g_q_depth - 1U);
  nvme_w32(bar0, 0x24U, aqa);
  nvme_w64(bar0, 0x28U, (uint64_t)(uintptr_t)g_admin_sq);
  nvme_w64(bar0, 0x30U, (uint64_t)(uintptr_t)g_admin_cq);
  nvme_mfence();

  /* 3. Enable controller: IOCQES=4 (16B), IOSQES=6 (64B), MPS=0 (4KiB), EN=1. */
  uint32_t cc = (4U << 20) | (6U << 16) | (0U << 7) | 1U;
  nvme_w32(bar0, 0x14U, cc);
  uint32_t ready = 0U;
  for (uint32_t spin = 0; spin < 8000000U; spin++) {
    uint32_t csts = nvme_r32(bar0, 0x1CU);
    if ((csts & 2U) != 0U) return 0U; /* CFS fatal status */
    if ((csts & 1U) != 0U) { ready = 1U; break; }
    nvme_pause();
  }
  if (!ready) return 0U;

  /* 4. Admin Identify Controller (opcode 0x06, CNS=1). */
  nvme_zero(g_id_buf, 4096U);
  NvmeSqe cmd;
  nvme_zero(&cmd, (uint32_t)sizeof(cmd));
  cmd.cdw0 = 0x06U;
  cmd.nsid = 0U;
  cmd.prp1 = (uint64_t)(uintptr_t)g_id_buf;
  cmd.cdw10 = 1U; /* CNS = Identify Controller */
  if (!nvme_submit_sync(g_admin_sq, g_admin_cq, &g_admin_sq_tail, &g_admin_cq_head, &g_admin_cq_phase, 0U, &cmd)) {
    return 0U;
  }
  char serial[24];
  char model[44];
  nvme_trim_ascii(serial, sizeof(serial), g_id_buf + 4, 20U);
  nvme_trim_ascii(model, sizeof(model), g_id_buf + 24, 40U);

  /* 5. Admin Identify Namespace 1 (opcode 0x06, NSID=1, CNS=0). */
  nvme_zero(g_id_buf, 4096U);
  nvme_zero(&cmd, (uint32_t)sizeof(cmd));
  cmd.cdw0 = 0x06U;
  cmd.nsid = 1U;
  cmd.prp1 = (uint64_t)(uintptr_t)g_id_buf;
  cmd.cdw10 = 0U; /* CNS = Identify Namespace */
  if (!nvme_submit_sync(g_admin_sq, g_admin_cq, &g_admin_sq_tail, &g_admin_cq_head, &g_admin_cq_phase, 0U, &cmd)) {
    return 0U;
  }
  uint64_t nsze = (uint64_t)g_id_buf[0]
                | ((uint64_t)g_id_buf[1] << 8)
                | ((uint64_t)g_id_buf[2] << 16)
                | ((uint64_t)g_id_buf[3] << 24)
                | ((uint64_t)g_id_buf[4] << 32)
                | ((uint64_t)g_id_buf[5] << 40)
                | ((uint64_t)g_id_buf[6] << 48)
                | ((uint64_t)g_id_buf[7] << 56);
  uint8_t flbas = g_id_buf[26] & 0x0FU;
  uint8_t lbads = g_id_buf[128U + (uint32_t)flbas * 4U + 2U];
  uint32_t bsz = (lbads >= 9U && lbads <= 12U) ? (1U << lbads) : 512U;
  if (nsze < 128ULL) return 0U;
  g_nsze_lbas = nsze;
  g_block_size = bsz;

  /* 6. Create IO Completion Queue (QID=1, opcode 0x05). */
  nvme_zero(&cmd, (uint32_t)sizeof(cmd));
  cmd.cdw0 = 0x05U;
  cmd.prp1 = (uint64_t)(uintptr_t)g_io_cq;
  cmd.cdw10 = ((g_q_depth - 1U) << 16) | 1U;
  cmd.cdw11 = 1U; /* PC=1, polled (IEN=0) */
  if (!nvme_submit_sync(g_admin_sq, g_admin_cq, &g_admin_sq_tail, &g_admin_cq_head, &g_admin_cq_phase, 0U, &cmd)) {
    return 0U;
  }

  /* 7. Create IO Submission Queue (QID=1, CQID=1, opcode 0x01). */
  nvme_zero(&cmd, (uint32_t)sizeof(cmd));
  cmd.cdw0 = 0x01U;
  cmd.prp1 = (uint64_t)(uintptr_t)g_io_sq;
  cmd.cdw10 = ((g_q_depth - 1U) << 16) | 1U;
  cmd.cdw11 = (1U << 16) | 1U; /* CQID=1 | PC=1 */
  if (!nvme_submit_sync(g_admin_sq, g_admin_cq, &g_admin_sq_tail, &g_admin_cq_head, &g_admin_cq_phase, 0U, &cmd)) {
    return 0U;
  }

  g_nvme_ready = 1U;
  if (out_info) {
    out_info->ready = 1U;
    out_info->pci_bdf = found_bdf;
    out_info->vendor_device = found_vd;
    out_info->mmio_base = bar0;
    out_info->version = vs;
    out_info->block_size = g_block_size;
    out_info->nsze_lbas = g_nsze_lbas;
    out_info->mqes = mqes;
    for (uint32_t i = 0; i < sizeof(serial); i++) out_info->serial[i] = serial[i];
    for (uint32_t i = 0; i < sizeof(model); i++) out_info->model[i] = model[i];
  }
  return 1U;
}

uint32_t nvme_hw_read_4k(uint64_t lba, uint8_t dst[4096]) {
  if (!g_nvme_ready || !dst) return 0U;
  uint32_t nblocks = 4096U / g_block_size;
  if (nblocks < 1U || lba >= g_nsze_lbas || (uint64_t)nblocks > g_nsze_lbas - lba) return 0U;

  nvme_zero(g_io_buf, 4096U);
  NvmeSqe cmd;
  nvme_zero(&cmd, (uint32_t)sizeof(cmd));
  cmd.cdw0 = 0x02U; /* NVM Read */
  cmd.nsid = 1U;
  cmd.prp1 = (uint64_t)(uintptr_t)g_io_buf;
  cmd.cdw10 = (uint32_t)(lba & 0xFFFFFFFFULL);
  cmd.cdw11 = (uint32_t)(lba >> 32);
  cmd.cdw12 = nblocks - 1U;

  if (!nvme_submit_sync(g_io_sq, g_io_cq, &g_io_sq_tail, &g_io_cq_head, &g_io_cq_phase, 1U, &cmd)) {
    return 0U;
  }
  nvme_mfence();
  nvme_copy(dst, g_io_buf, 4096U);
  return 1U;
}

uint32_t nvme_hw_write_4k(uint64_t lba, const uint8_t src[4096]) {
  if (!g_nvme_ready || !src) return 0U;
  uint32_t nblocks = 4096U / g_block_size;
  if (nblocks < 1U || lba >= g_nsze_lbas || (uint64_t)nblocks > g_nsze_lbas - lba) return 0U;

  nvme_copy(g_io_buf, src, 4096U);
  nvme_mfence();

  NvmeSqe cmd;
  nvme_zero(&cmd, (uint32_t)sizeof(cmd));
  cmd.cdw0 = 0x01U; /* NVM Write */
  cmd.nsid = 1U;
  cmd.prp1 = (uint64_t)(uintptr_t)g_io_buf;
  cmd.cdw10 = (uint32_t)(lba & 0xFFFFFFFFULL);
  cmd.cdw11 = (uint32_t)(lba >> 32);
  cmd.cdw12 = nblocks - 1U;

  return nvme_submit_sync(g_io_sq, g_io_cq, &g_io_sq_tail, &g_io_cq_head, &g_io_cq_phase, 1U, &cmd);
}

uint32_t nvme_hw_flush(void) {
  if (!g_nvme_ready) return 0U;
  NvmeSqe cmd;
  nvme_zero(&cmd, (uint32_t)sizeof(cmd));
  cmd.cdw0 = 0x00U; /* NVM Flush */
  cmd.nsid = 1U;
  return nvme_submit_sync(g_io_sq, g_io_cq, &g_io_sq_tail, &g_io_cq_head, &g_io_cq_phase, 1U, &cmd);
}

uint32_t nvme_crc32_ieee(const uint8_t *data, uint32_t len) {
  if (!data) return 0U;
  uint32_t crc = 0xFFFFFFFFU;
  for (uint32_t i = 0; i < len; i++) {
    crc ^= (uint32_t)data[i];
    for (uint32_t b = 0; b < 8U; b++) {
      if (crc & 1U) crc = (crc >> 1) ^ 0xEDB88320U;
      else crc >>= 1;
    }
  }
  return crc ^ 0xFFFFFFFFU;
}

static uint32_t nvme_parse_slot(const uint8_t page[4096], NvmePersistHdr *out_hdr, NvmePersistPayload *out_pay) {
  NvmePersistHdr h;
  nvme_copy((uint8_t *)&h, page, (uint32_t)sizeof(h));
  if (h.magic_lo != NVME_STATE_MAGIC_LO || h.magic_hi != NVME_STATE_MAGIC_HI) return 0U;
  if (h.version != NVME_STATE_VERSION || h.generation < 1ULL) return 0U;
  if (h.payload_len != (uint32_t)sizeof(NvmePersistPayload)) return 0U;
  if (sizeof(NvmePersistHdr) + h.payload_len > 4096U) return 0U;
  uint32_t calc = nvme_crc32_ieee(page + sizeof(NvmePersistHdr), h.payload_len);
  if (calc != h.crc32) return 0U;
  if (out_hdr) *out_hdr = h;
  if (out_pay) nvme_copy((uint8_t *)out_pay, page + sizeof(NvmePersistHdr), h.payload_len);
  return 1U;
}

uint32_t nvme_state_load(NvmePersistMeta *out_meta) {
  if (out_meta) nvme_zero(out_meta, (uint32_t)sizeof(*out_meta));
  if (!g_nvme_ready) return 0U;

  NvmePersistHdr ha, hb;
  NvmePersistPayload pa, pb;
  uint32_t a_ok = nvme_hw_read_4k(NVME_STATE_SLOT_A_LBA, g_slot_a_buf) && nvme_parse_slot(g_slot_a_buf, &ha, &pa);
  uint32_t b_ok = nvme_hw_read_4k(NVME_STATE_SLOT_B_LBA, g_slot_b_buf) && nvme_parse_slot(g_slot_b_buf, &hb, &pb);

  if (!a_ok && !b_ok) {
    g_state_gen = 0ULL;
    g_next_write_slot = 0U;
    return 0U;
  }

  uint32_t use_b = 0U;
  if (b_ok && (!a_ok || hb.generation > ha.generation)) {
    use_b = 1U;
  }

  const NvmePersistHdr *win_h = use_b ? &hb : &ha;
  const NvmePersistPayload *win_p = use_b ? &pb : &pa;
  g_state_gen = win_h->generation;
  g_next_write_slot = use_b ? 0U : 1U;

  if (out_meta) {
    out_meta->valid = 1U;
    out_meta->active_slot = use_b;
    out_meta->generation = win_h->generation;
    out_meta->crc32 = win_h->crc32;
    nvme_copy((uint8_t *)&out_meta->payload, (const uint8_t *)win_p, (uint32_t)sizeof(NvmePersistPayload));
  }
  return 1U;
}

uint32_t nvme_state_save(const NvmePersistPayload *payload, NvmePersistMeta *out_meta) {
  if (out_meta) nvme_zero(out_meta, (uint32_t)sizeof(*out_meta));
  if (!g_nvme_ready || !payload) return 0U;

  uint32_t target_slot = g_next_write_slot & 1U;
  uint64_t target_lba = (target_slot == 0U) ? NVME_STATE_SLOT_A_LBA : NVME_STATE_SLOT_B_LBA;
  uint64_t next_gen = g_state_gen + 1ULL;

  uint32_t crc = nvme_crc32_ieee((const uint8_t *)payload, (uint32_t)sizeof(NvmePersistPayload));
  NvmePersistHdr h;
  h.magic_lo = NVME_STATE_MAGIC_LO;
  h.magic_hi = NVME_STATE_MAGIC_HI;
  h.version = NVME_STATE_VERSION;
  h.reserved0 = 0U;
  h.generation = next_gen;
  h.payload_len = (uint32_t)sizeof(NvmePersistPayload);
  h.crc32 = crc;

  nvme_zero(g_slot_a_buf, 4096U);
  nvme_copy(g_slot_a_buf, (const uint8_t *)&h, (uint32_t)sizeof(h));
  nvme_copy(g_slot_a_buf + sizeof(h), (const uint8_t *)payload, (uint32_t)sizeof(NvmePersistPayload));

  if (!nvme_hw_write_4k(target_lba, g_slot_a_buf)) return 0U;
  if (!nvme_hw_flush()) return 0U;

  /* Readback verify CRC32 & generation directly from NVMe media. */
  NvmePersistHdr vh;
  NvmePersistPayload vp;
  if (!nvme_hw_read_4k(target_lba, g_slot_b_buf)) return 0U;
  if (!nvme_parse_slot(g_slot_b_buf, &vh, &vp)) return 0U;
  if (vh.generation != next_gen || vh.crc32 != crc) return 0U;

  g_state_gen = next_gen;
  g_next_write_slot = target_slot ^ 1U;

  if (out_meta) {
    out_meta->valid = 1U;
    out_meta->active_slot = target_slot;
    out_meta->generation = next_gen;
    out_meta->crc32 = crc;
    nvme_copy((uint8_t *)&out_meta->payload, (const uint8_t *)&vp, (uint32_t)sizeof(NvmePersistPayload));
  }
  return 1U;
}
