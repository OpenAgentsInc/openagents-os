/* Firm reason: 2 (offline C11 Clang R610 ABI layout, WPR2, Radix3, VBIOS, GMMU v2, and QMD v03_00 byte-for-byte differential oracle linked against Coax-emitted freestanding driver C) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ga10x_ad10x.h"

/* ---- Freestanding runtime trap & host mock MMIO shims for linking ga10x_ad10x.c ---- */

_Noreturn void coax_os_trap(const char *file, int32_t line, const char *what) {
  fprintf(stderr, "FATAL COAX_TRAP %s:%d: %s\n", file ? file : "?", line, what ? what : "?");
  abort();
}

uint32_t oa_mmio_rd32(uint64_t addr) { (void)addr; return 0; }
void oa_mmio_wr32(uint64_t addr, uint32_t val) { (void)addr; (void)val; }
uint64_t oa_mmio_rd64(uint64_t addr) { (void)addr; return 0; }
void oa_mmio_wr64(uint64_t addr, uint64_t val) { (void)addr; (void)val; }
uint32_t oa_dma_rd32(uint64_t p) { (void)p; return 0; }
void oa_dma_wr32(uint64_t p, uint32_t v) { (void)p; (void)v; }
uint64_t oa_dma_rd64(uint64_t p) { (void)p; return 0; }
void oa_dma_wr64(uint64_t p, uint64_t v) { (void)p; (void)v; }
uint32_t oa_pci_ecam_rd32(uint64_t b, uint32_t o) { (void)b; (void)o; return 0xFFFFFFFFU; }
void oa_pci_ecam_wr16(uint64_t b, uint32_t o, uint16_t v) { (void)b; (void)o; (void)v; }
void oa_fence_mfence(void) {}
void oa_fence_sfence(void) {}
void oa_fence_lfence(void) {}
void oa_cpu_pause(void) {}
uint64_t oa_rdtsc(void) { return 1; }

/* ---- Documented NVIDIA R610 C11 Reference Struct Layouts + _Static_assert Checks ---- */

#define REF_MCTP_HEADER        0xC0000001U
#define REF_NVDM_HEADER        0x2510DE7EU
#define REF_RPC_VERSION        0x03000000U
#define REF_RPC_SIGNATURE      0x43505256U
#define REF_RPC_SET_PD         54U
#define REF_RPC_CONTINUATION   71U
#define REF_RPC_CONTROL        76U
#define REF_RPC_ALLOC          103U
#define REF_EV_HS_BINARY       0x1027U
#define REF_PERF_BOOST_2X      0x20800A9AU
#define REF_WPR_MAGIC          0xDC3AAE21371A60B3ULL
#define REF_WPR_REVISION       1ULL
#define REF_FRTS_CMD_ID        0x15U
#define REF_FRTS_VBIOS_FLAGS   2U
#define REF_FRTS_PAGES_1M      0x100U
#define REF_FRTS_MEDIA_FB      2U

typedef struct {
  uint64_t magic;
  uint64_t revision;
  uint64_t sysmemAddrOfRadix3Elf;
  uint64_t sizeOfRadix3Elf;
  uint64_t sysmemAddrOfBootloader;
  uint64_t sizeOfBootloader;
  uint64_t bootloaderCodeOffset;
  uint64_t bootloaderDataOffset;
  uint64_t bootloaderManifestOffset;
  uint64_t sysmemAddrOfSignature;
  uint64_t sizeOfSignature;
  uint64_t gspFwRsvdStart;
  uint64_t nonWprHeapOffset;
  uint64_t nonWprHeapSize;
  uint64_t gspFwWprStart;
  uint64_t gspFwHeapOffset;
  uint64_t gspFwHeapSize;
  uint64_t gspFwOffset;
  uint64_t bootBinOffset;
  uint64_t frtsOffset;
  uint64_t frtsSize;
  uint64_t gspFwWprEnd;
  uint64_t fbSize;
  uint64_t vgaWorkspaceOffset;
  uint64_t vgaWorkspaceSize;
  uint64_t bootCount;
  uint8_t  bootUnion[32];
  uint8_t  gspFwHeapVfPartitionCount;
  uint8_t  flags;
  uint16_t pad;
  uint32_t pmuReservedSize;
  uint64_t verified;
} RefGspFwWprMeta;
_Static_assert(sizeof(RefGspFwWprMeta) == 256, "GspFwWprMeta size");
_Static_assert(offsetof(RefGspFwWprMeta, flags) == 241, "GspFwWprMeta.flags");
_Static_assert(offsetof(RefGspFwWprMeta, verified) == 248, "GspFwWprMeta.verified");

typedef struct {
  uint64_t id8;
  uint64_t pa;
  uint64_t size;
  uint8_t  kind;
  uint8_t  loc;
  uint8_t  pad[6];
} RefLibosRegion;
_Static_assert(sizeof(RefLibosRegion) == 32, "LibosMemoryRegionInitArgument size");
_Static_assert(offsetof(RefLibosRegion, kind) == 24 && offsetof(RefLibosRegion, loc) == 25, "Libos kind/loc");

typedef struct {
  uint64_t sharedMemPhysAddr;
  uint32_t pageTableEntryCount;
  uint32_t pad0;
  uint64_t cmdQueueOffset;
  uint64_t statQueueOffset;
  uint64_t queueElementHdrSize;
  uint64_t queueElementSizeMin;
  uint64_t queueElementSizeMax;
  uint32_t queueHeaderAlign;
  uint32_t queueElementAlign;
  uint8_t  middleZero[24];
  uint8_t  optPairs[64];
} RefGspArgumentsCached;
_Static_assert(sizeof(RefGspArgumentsCached) == 152, "GSP_ARGUMENTS_CACHED size");
_Static_assert(offsetof(RefGspArgumentsCached, cmdQueueOffset) == 16, "cmdQueueOffset");
_Static_assert(offsetof(RefGspArgumentsCached, statQueueOffset) == 24, "statQueueOffset");
_Static_assert(offsetof(RefGspArgumentsCached, queueHeaderAlign) == 56, "queueHeaderAlign");
_Static_assert(offsetof(RefGspArgumentsCached, optPairs) == 88, "optPairs");

typedef struct {
  uint32_t hClient;
  uint32_t hDevice;
  uint32_t pasid;
  uint32_t pad0;
  uint64_t physAddress;
  uint32_t numEntries;
  uint32_t flags;
  uint32_t hVASpace;
  uint32_t chId;
  uint32_t subDeviceId;
  uint32_t paramsPasid;
} RefSetPageDirectory;
_Static_assert(sizeof(RefSetPageDirectory) == 48, "rpc_set_page_directory_v size");
_Static_assert(offsetof(RefSetPageDirectory, physAddress) == 16, "physAddress");
_Static_assert(offsetof(RefSetPageDirectory, flags) == 28, "flags");
_Static_assert(offsetof(RefSetPageDirectory, paramsPasid) == 44, "paramsPasid");

typedef struct {
  uint32_t hClient;
  uint32_t hParent;
  uint32_t hObject;
  uint32_t hClass;
  uint32_t status;
  uint32_t paramsSize;
  uint32_t flags;
  uint32_t reserved;
} RefRpcRmAlloc;
_Static_assert(sizeof(RefRpcRmAlloc) == 32, "rpc_gsp_rm_alloc_v size");

typedef struct {
  uint32_t hClient;
  uint32_t hObject;
  uint32_t cmd;
  uint32_t status;
  uint32_t paramsSize;
  uint32_t rmapiRpcFlags;
  uint32_t rmctrlFlags;
  uint32_t rmctrlAccessRight;
  uint64_t reserved0;
} RefRpcRmControl;
_Static_assert(sizeof(RefRpcRmControl) == 40, "rpc_gsp_rm_control_v size");

typedef struct {
  uint8_t  flags;
  uint8_t  pad[3];
  uint32_t duration;
} RefPerfBoost2X;
_Static_assert(sizeof(RefPerfBoost2X) == 8, "NV2080_CTRL_INTERNAL_PERF_BOOST_SET_PARAMS_2X size");

typedef struct {
  uint32_t mctpHeader;
  uint32_t nvdmHeader;
  uint32_t checkSum;
  uint32_t seqNum;
} RefGspMsgQueueElement;
_Static_assert(sizeof(RefGspMsgQueueElement) == 16, "GSP_MSG_QUEUE_ELEMENT size");

typedef struct {
  uint32_t header_version;
  uint32_t signature;
  uint32_t length;
  uint32_t function;
  uint32_t rpc_result;
  uint32_t rpc_result_private;
  uint32_t sequence;
  uint32_t gfid;
} RefRpcMessageHeader;
_Static_assert(sizeof(RefRpcMessageHeader) == 32, "rpc_message_header_v size");

typedef struct {
  uint32_t version;
  uint32_t size;
  uint32_t msgSize;
  uint32_t msgCount;
  uint32_t writePtr;
  uint32_t flags;
  uint32_t rxHdrOff;
  uint32_t entryOff;
} RefMsgqTxHeader;
_Static_assert(sizeof(RefMsgqTxHeader) == 32, "msgqTxHeader size");

typedef struct {
  uint32_t version;
  uint32_t size;
  uint64_t gfwImageOffset;
  uint32_t gfwImageSize;
  uint32_t flags;
} RefFwsecReadVbiosDesc;
_Static_assert(sizeof(RefFwsecReadVbiosDesc) == 24, "FWSECLIC_READ_VBIOS_DESC size");

typedef struct {
  uint32_t version;
  uint32_t size;
  uint32_t frtsRegionOffset4K;
  uint32_t frtsRegionSize;
  uint32_t frtsRegionMediaType;
  uint32_t pad;
} RefFwsecFrtsRegionDesc;
_Static_assert(sizeof(RefFwsecFrtsRegionDesc) == 24, "FWSECLIC_FRTS_REGION_DESC padded size");

typedef struct {
  RefFwsecReadVbiosDesc  readVbiosDesc;
  RefFwsecFrtsRegionDesc frtsRegionDesc;
} RefFwsecFrtsCmd;
_Static_assert(sizeof(RefFwsecFrtsCmd) == 48, "FWSECLIC_FRTS_CMD size");

/* ---- Deterministic PRNG & Byte-for-Byte Canary Verifier ---- */

static uint64_t g_rng = 6104302ULL;
static uint64_t g_total_bytes_compared = 0;
static uint64_t g_byte_mismatches = 0;
static uint64_t g_checks_passed = 0;

static uint64_t rng_next(void) {
  uint64_t x = g_rng;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  g_rng = x;
  return x;
}

static void fill_rand(uint8_t *buf, size_t n) {
  for (size_t i = 0; i < n; i++) {
    buf[i] = (uint8_t)(rng_next() & 0xFFU);
  }
}

static void wr16(uint8_t *p, size_t off, uint16_t v) {
  p[off] = (uint8_t)(v & 0xFFU);
  p[off + 1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void wr32(uint8_t *p, size_t off, uint32_t v) {
  p[off] = (uint8_t)(v & 0xFFU);
  p[off + 1] = (uint8_t)((v >> 8) & 0xFFU);
  p[off + 2] = (uint8_t)((v >> 16) & 0xFFU);
  p[off + 3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void wr64(uint8_t *p, size_t off, uint64_t v) {
  wr32(p, off, (uint32_t)(v & 0xFFFFFFFFULL));
  wr32(p, off + 4, (uint32_t)(v >> 32));
}

static uint32_t rd32(const uint8_t *p, size_t off) {
  return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
         ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

static void check_true(bool cond, const char *label) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", label);
    exit(1);
  }
  g_checks_passed++;
}

static void compare_bytes(const char *label, const uint8_t *got, const uint8_t *exp, size_t n) {
  size_t bad = 0;
  for (size_t i = 0; i < n; i++) {
    if (got[i] != exp[i]) {
      if (bad < 8) {
        fprintf(stderr, "MISMATCH %s @ byte %zu: got=0x%02x exp=0x%02x\n", label, i, got[i], exp[i]);
      }
      bad++;
    }
  }
  g_total_bytes_compared += n;
  g_byte_mismatches += bad;
  if (bad != 0) {
    fprintf(stderr, "FAIL %s: %zu/%zu byte mismatches\n", label, bad, n);
    exit(1);
  }
  g_checks_passed++;
}

static void check_canaries(const char *label, const uint8_t *buf, size_t payload_len) {
  for (size_t i = 0; i < 16; i++) {
    if (buf[i] != 0xA5U || buf[16 + payload_len + i] != 0xA5U) {
      fprintf(stderr, "CANARY CORRUPT %s at index %zu\n", label, i);
      exit(1);
    }
  }
  g_total_bytes_compared += 32;
}

/* ---- Reference XOR Checksum & Wire Builder ---- */

static uint32_t ref_xor_checksum(const uint8_t *data, size_t padded_len) {
  uint32_t acc = 0;
  for (size_t i = 0; i < padded_len; i += 4) {
    acc ^= rd32(data, i);
  }
  return acc;
}

static size_t ref_build_wire(
    uint8_t *out,
    const uint8_t *body,
    size_t body_len,
    uint32_t func,
    uint32_t tx_seq,
    uint32_t rpc_seq,
    uint32_t status) {
  size_t raw = 48 + body_len;
  size_t padded = (raw + 7U) & ~((size_t)7U);
  memset(out, 0, padded);

  RefGspMsgQueueElement mq = {REF_MCTP_HEADER, REF_NVDM_HEADER, 0, tx_seq};
  RefRpcMessageHeader rpc = {
      REF_RPC_VERSION,
      REF_RPC_SIGNATURE,
      (uint32_t)(32U + body_len),
      func,
      status,
      status,
      rpc_seq,
      0};
  memcpy(out, &mq, sizeof(mq));
  memcpy(out + 16, &rpc, sizeof(rpc));
  if (body_len > 0) memcpy(out + 48, body, body_len);

  uint32_t csum = ref_xor_checksum(out, padded);
  wr32(out, 8, csum);
  return padded;
}

/* ---- Reference Ampere/Ada GMMU v2 PTE & PDE Encoders (NV_MMU_VER2) ---- */

static uint64_t ref_gmmu_pte(uint64_t pa, uint32_t ap, uint32_t vol) {
  /* VALID[0]=1, APERTURE[2:1]=ap (0=FB,2=SYS_COH), VOL[3]=vol, PA[55:8]=(pa>>12)<<8, KIND[63:56]=6 */
  return 1ULL | ((uint64_t)ap << 1) | ((uint64_t)vol << 3) | ((pa >> 12) << 8) | (6ULL << 56);
}

static uint64_t ref_gmmu_pde(uint64_t child_dma, uint64_t tbl_ap, uint64_t policy, bool is_pd0_small) {
  /* VALID[0]=0, APERTURE[2:1]=tbl_ap (1=FB,2=SYS_COH), PA[55:8]=(child_dma>>12)<<8 */
  uint64_t p = ((child_dma >> 12) << 8) | (tbl_ap << 1);
  if (policy == 1) {
    return p | 8ULL; /* UVM volatile bit 3 */
  }
  if (is_pd0_small) {
    return p; /* NO_ATS flag 32 lives in PD0 lower qword */
  }
  return p | 32ULL; /* raw NO_ATS bit 5 */
}

/* ---- Test Suite 1: R610 ABI Structs (with 0xA5 poison + canaries) ---- */

static void test_r610_abi(void) {
  uint8_t guard[2048];

  /* 1. GspFwWprMeta (256 B) */
  uint8_t wpr_in[185];
  fill_rand(wpr_in, 184);
  wpr_in[184] = 1;
  RefGspFwWprMeta exp_wpr;
  memset(&exp_wpr, 0, sizeof(exp_wpr));
  exp_wpr.magic = REF_WPR_MAGIC;
  exp_wpr.revision = REF_WPR_REVISION;
  memcpy(&exp_wpr.sysmemAddrOfRadix3Elf, wpr_in, 184);
  exp_wpr.flags = 1;

  memset(guard, 0xA5, 256 + 32);
  check_true(oa_wpr_meta((coax_v_u8){guard + 16, 256}, (coax_rv_u8){wpr_in, 185}) == 1, "oa_wpr_meta");
  check_canaries("wpr_meta", guard, 256);
  compare_bytes("GspFwWprMeta", guard + 16, (const uint8_t *)&exp_wpr, 256);

  /* 2. LibosMemoryRegionInitArgument (32 B) */
  const char *tags[2] = {"LOGINIT", "RMARGS"};
  for (int t = 0; t < 2; t++) {
    RefLibosRegion exp_reg;
    memset(&exp_reg, 0, sizeof(exp_reg));
    uint64_t id8 = 0;
    size_t len = strlen(tags[t]);
    for (size_t i = 0; i < len; i++) id8 = (id8 << 8) | (uint8_t)tags[t][i];
    exp_reg.id8 = id8;
    exp_reg.pa = 0x147668000ULL;
    exp_reg.size = 0x2000ULL;
    exp_reg.kind = 1;
    exp_reg.loc = 1;
    memset(guard, 0xA5, 32 + 32);
    check_true(
        oa_libos_region((coax_v_u8){guard + 16, 32}, (coax_rv_u8){(const uint8_t *)tags[t], (int64_t)len + 1},
                        0x147668000ULL, 0x2000ULL) == 1,
        "oa_libos_region");
    check_canaries("libos_region", guard, 32);
    compare_bytes("LibosMemoryRegionInitArgument", guard + 16, (const uint8_t *)&exp_reg, 32);
  }

  /* 3. GSP_ARGUMENTS_CACHED (152 B) */
  uint8_t pairs[64];
  fill_rand(pairs, 64);
  RefGspArgumentsCached exp_args;
  memset(&exp_args, 0, sizeof(exp_args));
  exp_args.sharedMemPhysAddr = 0x81759000ULL;
  exp_args.pageTableEntryCount = 129;
  exp_args.cmdQueueOffset = 0x1000;
  exp_args.statQueueOffset = 0x41000;
  exp_args.queueElementHdrSize = 16;
  exp_args.queueElementSizeMin = 4096;
  exp_args.queueElementSizeMax = 65536;
  exp_args.queueHeaderAlign = 4;
  exp_args.queueElementAlign = 12;
  memcpy(exp_args.optPairs, pairs, 64);
  memset(guard, 0xA5, 152 + 32);
  check_true(oa_cached_args((coax_v_u8){guard + 16, 152}, 0x81759000ULL, (coax_rv_u8){pairs, 64}) == 1,
             "oa_cached_args");
  check_canaries("cached_args", guard, 152);
  compare_bytes("GSP_ARGUMENTS_CACHED", guard + 16, (const uint8_t *)&exp_args, 152);

  /* 4. GspSystemInfo (952 B) */
  uint8_t sys_in[116];
  fill_rand(sys_in, sizeof(sys_in));
  uint8_t exp_sys[952];
  memset(exp_sys, 0, sizeof(exp_sys));
  memcpy(exp_sys, sys_in, 100);
  exp_sys[124] = sys_in[100];
  exp_sys[125] = sys_in[101];
  exp_sys[896] = sys_in[102];
  exp_sys[842] = sys_in[103];
  memcpy(exp_sys + 836, sys_in + 104, 4);
  memcpy(exp_sys + 920, sys_in + 108, 8);
  memset(guard, 0xA5, 952 + 32);
  check_true(oa_system_info((coax_v_u8){guard + 16, 952}, (coax_rv_u8){sys_in, 116}) == 1, "oa_system_info");
  check_canaries("system_info", guard, 952);
  compare_bytes("GspSystemInfo", guard + 16, exp_sys, 952);

  /* 5. NV_CHANNEL_ALLOC_PARAMS (376 B) */
  uint8_t ch_in[368];
  fill_rand(ch_in, sizeof(ch_in));
  uint8_t exp_ch[376];
  memset(exp_ch, 0, sizeof(exp_ch));
  memcpy(exp_ch, ch_in, 68);
  memcpy(exp_ch + 72, ch_in + 68, 300);
  memset(guard, 0xA5, 376 + 32);
  check_true(oa_channel_params((coax_v_u8){guard + 16, 376}, (coax_rv_u8){ch_in, 368}) == 1, "oa_channel_params");
  check_canaries("channel_params", guard, 376);
  compare_bytes("NV_CHANNEL_ALLOC_PARAMS", guard + 16, exp_ch, 376);

  /* 6. rpc_set_page_directory_v (48 B) */
  uint8_t pd_in[28];
  wr32(pd_in, 0, 1);
  wr32(pd_in, 4, 2);
  wr32(pd_in, 8, 3);
  wr64(pd_in, 12, 0x123457000ULL);
  wr32(pd_in, 20, 2);
  wr32(pd_in, 24, 6);
  RefSetPageDirectory exp_pd;
  memset(&exp_pd, 0, sizeof(exp_pd));
  exp_pd.hClient = 1;
  exp_pd.hDevice = 2;
  exp_pd.pasid = 3;
  exp_pd.physAddress = 0x123457000ULL;
  exp_pd.numEntries = 2;
  exp_pd.flags = 8;
  exp_pd.hVASpace = 6;
  exp_pd.subDeviceId = 1;
  exp_pd.paramsPasid = 0xFFFFFFFFU;
  memset(guard, 0xA5, 48 + 32);
  check_true(oa_set_page_directory((coax_v_u8){guard + 16, 48}, (coax_rv_u8){pd_in, 28}) == 1,
             "oa_set_page_directory");
  check_canaries("set_page_directory", guard, 48);
  compare_bytes("rpc_set_page_directory_v", guard + 16, (const uint8_t *)&exp_pd, 48);

  /* 7. rpc_gsp_rm_alloc_v (32 B + 57 B inline) & rpc_gsp_rm_control_v (40 B + 57 B inline) */
  uint8_t inline_p[57];
  fill_rand(inline_p, sizeof(inline_p));

  uint8_t alloc_in[20 + 57];
  wr32(alloc_in, 0, 0xC1000001U);
  wr32(alloc_in, 4, 0xC1000002U);
  wr32(alloc_in, 8, 0xC1000007U);
  wr32(alloc_in, 12, 0x0000C9C0U);
  wr32(alloc_in, 16, 0x00000005U);
  memcpy(alloc_in + 20, inline_p, 57);
  uint8_t exp_alloc[32 + 57];
  RefRpcRmAlloc alloc_hdr = {0xC1000001U, 0xC1000002U, 0xC1000007U, 0x0000C9C0U, 0, 57, 5, 0};
  memcpy(exp_alloc, &alloc_hdr, 32);
  memcpy(exp_alloc + 32, inline_p, 57);
  memset(guard, 0xA5, sizeof(exp_alloc) + 32);
  check_true(oa_rm_alloc((coax_v_u8){guard + 16, (int64_t)sizeof(exp_alloc)},
                         (coax_rv_u8){alloc_in, (int64_t)sizeof(alloc_in)}, 57) == sizeof(exp_alloc),
             "oa_rm_alloc");
  check_canaries("rm_alloc", guard, sizeof(exp_alloc));
  compare_bytes("rpc_gsp_rm_alloc_v", guard + 16, exp_alloc, sizeof(exp_alloc));

  uint8_t ctrl_in[24 + 57];
  wr32(ctrl_in, 0, 0xC1000001U);
  wr32(ctrl_in, 4, 0xC1000003U);
  wr32(ctrl_in, 8, 0x20800A32U);
  wr32(ctrl_in, 12, 1);
  wr32(ctrl_in, 16, 2);
  wr32(ctrl_in, 20, 3);
  memcpy(ctrl_in + 24, inline_p, 57);
  uint8_t exp_ctrl[40 + 57];
  RefRpcRmControl ctrl_hdr = {0xC1000001U, 0xC1000003U, 0x20800A32U, 0, 57, 1, 2, 3, 0};
  memcpy(exp_ctrl, &ctrl_hdr, 40);
  memcpy(exp_ctrl + 40, inline_p, 57);
  memset(guard, 0xA5, sizeof(exp_ctrl) + 32);
  check_true(oa_rm_control((coax_v_u8){guard + 16, (int64_t)sizeof(exp_ctrl)},
                           (coax_rv_u8){ctrl_in, (int64_t)sizeof(ctrl_in)}, 57) == sizeof(exp_ctrl),
             "oa_rm_control");
  check_canaries("rm_control", guard, sizeof(exp_ctrl));
  compare_bytes("rpc_gsp_rm_control_v", guard + 16, exp_ctrl, sizeof(exp_ctrl));

  /* 8. PERF_BOOST_2X (48 B) */
  uint8_t exp_boost[48];
  RefRpcRmControl boost_hdr = {3, 9, REF_PERF_BOOST_2X, 0, 8, 0, 0, 0, 0};
  RefPerfBoost2X boost_body = {1, {0, 0, 0}, 550};
  memcpy(exp_boost, &boost_hdr, 40);
  memcpy(exp_boost + 40, &boost_body, 8);
  memset(guard, 0xA5, 48 + 32);
  check_true(oa_perf_boost((coax_v_u8){guard + 16, 48}, 3, 9, 1, 550) == 1, "oa_perf_boost");
  check_canaries("perf_boost", guard, 48);
  compare_bytes("PERF_BOOST_2X", guard + 16, exp_boost, 48);

  /* 9. HS binary event (112 B -> 80 B) */
  uint8_t hs_msg[112];
  RefRpcMessageHeader hs_hdr = {REF_RPC_VERSION, REF_RPC_SIGNATURE, 112, REF_EV_HS_BINARY, 0, 0, 0, 0};
  memcpy(hs_msg, &hs_hdr, 32);
  fill_rand(hs_msg + 32, 80);
  memset(guard, 0xA5, 80 + 32);
  check_true(oa_hs_binary_event((coax_rv_u8){hs_msg, 112}, (coax_v_u8){guard + 16, 80}) == 1, "oa_hs_binary_event");
  check_canaries("hs_binary_event", guard, 80);
  compare_bytes("GspLoadExecHsBinaryParams", guard + 16, hs_msg + 32, 80);
  check_true(oa_hs_binary_event((coax_rv_u8){hs_msg, 111}, (coax_v_u8){guard + 16, 80}) == 0,
             "hs_binary_event truncated reject");

  /* 10. GspStaticConfigInfo (1600 B, all 16 regions + summary) */
  uint8_t static_buf[1600];
  memset(static_buf, 0, sizeof(static_buf));
  wr32(static_buf, 320, 16);
  for (uint32_t i = 0; i < 16; i++) {
    size_t roff = 328 + (size_t)i * 56;
    wr64(static_buf, roff + 0, (uint64_t)i * 8192ULL);
    wr64(static_buf, roff + 8, (uint64_t)i * 8192ULL + 8191ULL);
    wr64(static_buf, roff + 16, (uint64_t)i);
  }
  wr64(static_buf, 1344, 24ULL << 30);
  wr64(static_buf, 1504, 0x1000ULL);
  wr64(static_buf, 1512, 0x3000ULL);
  wr32(static_buf, 1544, 1);
  wr32(static_buf, 1548, 2);
  wr32(static_buf, 1552, 3);
  wr64(static_buf, 1576, 0x5100000ULL);
  wr64(static_buf, 1584, 0x6000000ULL);

  uint64_t sum[8] = {0};
  check_true(oa_static_summary((coax_rv_u8){static_buf, 1600}, (coax_v_u64){sum, 8}) == 1, "oa_static_summary");
  check_true(sum[0] == (24ULL << 30) && sum[1] == 0x1000ULL && sum[2] == 0x3000ULL &&
             sum[3] == 1 && sum[4] == 2 && sum[5] == 3 &&
             sum[6] == 0x5100000ULL && sum[7] == 0x6000000ULL,
             "static_summary exact values");
  for (uint32_t i = 0; i < 16; i++) {
    check_true(oa_static_region_offset((coax_rv_u8){static_buf, 1600}, i) == (int64_t)(328 + i * 56),
               "static_region_offset");
  }
  check_true(oa_static_region_offset((coax_rv_u8){static_buf, 1600}, 16) == -1, "static_region OOB");
  static_buf[320] = 17;
  check_true(oa_static_summary((coax_rv_u8){static_buf, 1600}, (coax_v_u64){sum, 8}) == 0, "static_summary >16 reject");

  printf("PASS [1/6] R610 ABI layouts (10 structs, zero padding + 0xA5 canaries exact)\n");
}

/* ---- Test Suite 2: Wire, XOR Fold, 63-Slot SPSC Queue, Fragmentation & Reply Check ---- */

static void test_r610_queue_and_wire(void) {
  static uint8_t scratch[65536];
  static uint8_t expected[65536];
  static uint8_t body[65536];
  static uint8_t tx[0x40000];
  static uint8_t peer[0x40000];
  static uint8_t out[65536];

  const size_t lens[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 4047, 4048, 4049, 65487, 65488};
  for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
    size_t len = lens[li];
    fill_rand(body, len);
    size_t exp_n = ref_build_wire(expected, body, len, REF_RPC_ALLOC, 0x10, 0x20, 0xFFFFFFFFU);
    uint64_t got_n = oa_rpc_wire((coax_v_u8){scratch, 65536}, (coax_rv_u8){body, (int64_t)len},
                                 REF_RPC_ALLOC, 0x10, 0x20);
    check_true(got_n == exp_n, "rpc_wire length");
    compare_bytes("rpc_wire", scratch, expected, exp_n);
    check_true(oa_rpc_validate((coax_rv_u8){scratch, (int64_t)got_n}, 0x10, REF_RPC_ALLOC, 0x20) == 1,
               "rpc_validate ok");
    scratch[8] ^= 1;
    check_true(oa_rpc_validate((coax_rv_u8){scratch, (int64_t)got_n}, 0x10, REF_RPC_ALLOC, 0x20) == 0,
               "rpc_validate bitflip reject");
    check_true(oa_rpc_validate((coax_rv_u8){expected, (int64_t)exp_n - 1}, 0x10, REF_RPC_ALLOC, 0x20) == 0,
               "rpc_validate truncated reject");
  }

  /* queue_init exact 4096 bytes */
  uint8_t exp_qhdr[4096];
  memset(exp_qhdr, 0, sizeof(exp_qhdr));
  RefMsgqTxHeader qh = {0, 0x40000, 4096, 63, 0, 1, 32, 4096};
  memcpy(exp_qhdr, &qh, sizeof(qh));
  memset(tx, 0xA5, 4096);
  check_true(oa_queue_init((coax_v_u8){tx, 0x40000}) == 1, "oa_queue_init tx");
  compare_bytes("msgqTxHeader+zero_page", tx, exp_qhdr, 4096);
  check_true(oa_queue_init((coax_v_u8){peer, 0x40000}) == 1, "oa_queue_init peer");

  /* Early TX (has_peer=0) succeeds; pop without linked peer rejected via invalid peer slice. */
  size_t init_n = ref_build_wire(expected, body, 0, 72, 0, 0, 0xFFFFFFFFU);
  check_true(oa_queue_push((coax_v_u8){tx, 0x40000}, (coax_rv_u8){NULL, 0}, 0,
                           (coax_rv_u8){expected, (int64_t)init_n}) == 1,
             "early null-peer push");
  check_true(oa_queue_pop((coax_rv_u8){tx, 0x40000}, (coax_v_u8){NULL, 0}, (coax_v_u8){out, 65536}) == 0,
             "null-peer pop reject");

  /* Re-init tx, set peer RX header offset to 64, start at slot 62, send 4-fragment (3*65488 + 9) payload! */
  check_true(oa_queue_init((coax_v_u8){tx, 0x40000}) == 1, "re-init tx");
  wr32(peer, 24, 64);
  check_true(oa_queue_header_valid((coax_rv_u8){peer, 0x40000}) == 1, "peer rx_off=64 valid");
  wr32(tx, 16, 62);
  wr32(peer, 64, 62);

  size_t big_len = 3U * 65488U + 9U;
  uint8_t *big = (uint8_t *)malloc(big_len);
  check_true(big != NULL, "malloc big payload");
  fill_rand(big, big_len);
  uint64_t cursor[6] = {0, big_len, REF_RPC_CONTROL, 0xFFFFFFFEULL, 25, 0};

  uint64_t last_n = 0;
  for (uint32_t i = 0; i < 4; i++) {
    uint64_t n = oa_rpc_fragment((coax_v_u8){scratch, 65536}, (coax_rv_u8){big, (int64_t)big_len},
                                 (coax_v_u64){cursor, 6});
    size_t off = (size_t)i * 65488U;
    size_t chunk = (big_len - off > 65488U) ? 65488U : (big_len - off);
    uint32_t exp_fn = (i == 0) ? REF_RPC_CONTROL : REF_RPC_CONTINUATION;
    uint32_t exp_tx = (uint32_t)(0xFFFFFFFEU + i);
    size_t exp_n = ref_build_wire(expected, big + off, chunk, exp_fn, exp_tx, 25U + i, 0xFFFFFFFFU);
    check_true(n == exp_n, "fragment length");
    compare_bytes("rpc_fragment", scratch, expected, exp_n);

    uint32_t exp_slots = (uint32_t)((n + 4095U) / 4096U);
    check_true(oa_queue_push((coax_v_u8){tx, 0x40000}, (coax_rv_u8){peer, 0x40000}, 1,
                             (coax_rv_u8){scratch, (int64_t)n}) == exp_slots,
               "queue_push fragment");
    check_true(oa_queue_pop((coax_rv_u8){tx, 0x40000}, (coax_v_u8){peer, 0x40000},
                            (coax_v_u8){out, (int64_t)n - 1}) == 0,
               "queue_pop short buffer reject");
    check_true(oa_queue_pop((coax_rv_u8){tx, 0x40000}, (coax_v_u8){peer, 0x40000},
                            (coax_v_u8){out, (int64_t)n}) == n,
               "queue_pop fragment");
    compare_bytes("queue_pop payload", out, expected, exp_n);
    last_n = n;
  }
  check_true(oa_rpc_fragment((coax_v_u8){scratch, 65536}, (coax_rv_u8){big, (int64_t)big_len},
                             (coax_v_u64){cursor, 6}) == 0,
             "fragment exhausted");
  free(big);

  /* Fill all 62 usable slots, verify 63rd rejects, drain 62, verify empty rejects. */
  for (int i = 0; i < 62; i++) {
    check_true(oa_queue_push((coax_v_u8){tx, 0x40000}, (coax_rv_u8){peer, 0x40000}, 1,
                             (coax_rv_u8){scratch, (int64_t)last_n}) == 1,
               "fill 62 slots");
  }
  check_true(oa_queue_push((coax_v_u8){tx, 0x40000}, (coax_rv_u8){peer, 0x40000}, 1,
                           (coax_rv_u8){scratch, (int64_t)last_n}) == 0,
             "63rd slot full reject");
  for (int i = 0; i < 62; i++) {
    check_true(oa_queue_pop((coax_rv_u8){tx, 0x40000}, (coax_v_u8){peer, 0x40000},
                            (coax_v_u8){out, 65536}) == last_n,
               "drain 62 slots");
  }
  check_true(oa_queue_pop((coax_rv_u8){tx, 0x40000}, (coax_v_u8){peer, 0x40000},
                          (coax_v_u8){out, 65536}) == 0,
             "empty pop reject");
  check_true(rd32(peer, 32) == 0, "default rx slot untouched when rxHdrOff=64");

  /* rpc_reply_ok for fn 76 (status @ +12) and fn 103 (status @ +16) */
  const uint32_t fns[2] = {REF_RPC_CONTROL, REF_RPC_ALLOC};
  const size_t flens[2] = {40, 32};
  const size_t fst_off[2] = {12, 16};
  for (int k = 0; k < 2; k++) {
    memset(body, 0, flens[k]);
    size_t n = ref_build_wire(expected, body, flens[k], fns[k], 9, 11, 0);
    check_true(oa_rpc_reply_ok((coax_rv_u8){expected, (int64_t)n}, 9, fns[k], 11) == 1, "reply_ok pass");
    check_true(oa_rpc_reply_ok((coax_rv_u8){expected, (int64_t)n}, 10, fns[k], 11) == 0, "reply_ok bad tx_seq");
    check_true(oa_rpc_reply_ok((coax_rv_u8){expected, (int64_t)n}, 9, fns[k] + 1, 11) == 0, "reply_ok bad fn");
    check_true(oa_rpc_reply_ok((coax_rv_u8){expected, (int64_t)n}, 9, fns[k], 12) == 0, "reply_ok bad rpc_seq");
    body[fst_off[k]] = 8;
    n = ref_build_wire(expected, body, flens[k], fns[k], 9, 11, 0);
    check_true(oa_rpc_reply_ok((coax_rv_u8){expected, (int64_t)n}, 9, fns[k], 11) == 0,
               "reply_ok nonzero inline RM status reject");
  }

  printf("PASS [2/6] R610 wire, XOR fold, 63-slot SPSC wraparound, fn-71 frag, and reply checks\n");
}

/* ---- Test Suite 3: Multi-Image VBIOS, FWSEC-FRTS DMEM Patching, and Downward WPR2 Layout ---- */

static void test_vbios_and_wpr2(void) {
  uint8_t rom[4096];
  memset(rom, 0, sizeof(rom));

  const uint32_t imgs[3][4] = {{0, 1, 0, 0}, {512, 1, 3, 0}, {1024, 6, 0xE0, 0x80}};
  for (int i = 0; i < 3; i++) {
    size_t off = imgs[i][0];
    wr16(rom, off, 0xAA55);
    wr16(rom, off + 24, 32);
    size_t pcir = off + 32;
    memcpy(rom + pcir, "PCIR", 4);
    wr16(rom, pcir + 10, 24);
    wr16(rom, pcir + 16, (uint16_t)imgs[i][1]);
    rom[pcir + 20] = (uint8_t)imgs[i][2];
    rom[pcir + 21] = (uint8_t)imgs[i][3];
  }
  memcpy(rom + 64, "NPDE", 4);
  wr16(rom, 68, 0x101);
  wr16(rom, 70, 12);
  wr16(rom, 72, 1);

  size_t bit = 96;
  wr16(rom, bit, 0xB8FF);
  memcpy(rom + bit + 2, "BIT\0", 4);
  wr16(rom, bit + 6, 0x0100);
  rom[bit + 8] = 12;
  rom[bit + 9] = 8;
  rom[bit + 10] = 1;
  uint8_t s = 0;
  for (size_t i = 0; i < 11; i++) s = (uint8_t)(s + rom[bit + i]);
  rom[bit + 11] = (uint8_t)(-s);
  rom[bit + 12] = 0x70;
  rom[bit + 13] = 2;
  wr16(rom, bit + 14, 4);
  wr32(rom, bit + 16, 160);
  wr32(rom, 160, 608); /* +512 ext_bias -> 1120 */
  rom[1120] = 1; rom[1121] = 6; rom[1122] = 6; rom[1123] = 2; rom[1124] = 3; rom[1125] = 44;
  rom[1126] = 0x45; rom[1127] = 1; wr32(rom, 1128, 0);
  rom[1132] = 0x85; rom[1133] = 1; wr32(rom, 1134, 768); /* +512 -> 1280 */

  size_t desc = 1280;
  uint32_t ds = 44 + 384;
  wr32(rom, desc + 0, (ds << 16) | 0x0301U);
  wr32(rom, desc + 4, 1024);
  wr32(rom, desc + 8, 64);
  wr32(rom, desc + 12, 128);
  wr32(rom, desc + 20, 256);
  wr32(rom, desc + 32, 768);
  rom[desc + 39] = 1;

  size_t dmem = desc + ds + 256;
  rom[dmem + 128] = 1; rom[dmem + 129] = 4; rom[dmem + 130] = 8; rom[dmem + 131] = 2;
  wr32(rom, dmem + 132, 2); wr32(rom, dmem + 136, 0);
  wr32(rom, dmem + 140, 4); wr32(rom, dmem + 144, 160);
  wr32(rom, dmem + 160, 0); wr16(rom, dmem + 164, 3); wr16(rom, dmem + 166, 64);
  wr32(rom, dmem + 168, 256); wr32(rom, dmem + 172, 48);

  uint64_t out5[5] = {0};
  check_true(oa_vbios_fwsec((coax_rv_u8){rom, 4096}, (coax_v_u64){out5, 5}) == 1, "oa_vbios_fwsec");
  check_true(out5[0] == 96 && out5[1] == 1280 && out5[2] == 1708 && out5[3] == dmem && out5[4] == 128,
             "vbios_fwsec offsets exact");

  /* Patch DMEM copy and compare every single byte of all 768 bytes against RefFwsecFrtsCmd. */
  uint8_t dmem_got[768], dmem_exp[768];
  memcpy(dmem_got, rom + dmem, 768);
  memcpy(dmem_exp, rom + dmem, 768);
  check_true(oa_fwsec_frts((coax_v_u8){dmem_got, 768}, 128, 0x5FFE00000ULL) == 1, "oa_fwsec_frts");

  wr32(dmem_exp, 160 + 44, REF_FRTS_CMD_ID);
  RefFwsecFrtsCmd exp_cmd = {
      {1, 24, 0, 0, REF_FRTS_VBIOS_FLAGS},
      {1, 20, 0x5FFE00U, REF_FRTS_PAGES_1M, REF_FRTS_MEDIA_FB, 0}};
  memcpy(dmem_exp + 256, &exp_cmd, sizeof(exp_cmd));
  compare_bytes("FWSEC-FRTS DMEM 768B", dmem_got, dmem_exp, 768);

  /* Corrupt cmd_in_buffer_offset -> reject AND leave DMEM untouched. */
  uint8_t dmem_bad[768], dmem_snap[768];
  memcpy(dmem_bad, rom + dmem, 768);
  wr32(dmem_bad, 168, 755);
  memcpy(dmem_snap, dmem_bad, 768);
  check_true(oa_fwsec_frts((coax_v_u8){dmem_bad, 768}, 128, 0x5FFE00000ULL) == 0, "fwsec_frts OOB reject");
  compare_bytes("fwsec_frts atomic untouched", dmem_bad, dmem_snap, 768);

  /* Corrupt ROM fields -> reject */
  const size_t bad_offs[6] = {0, 32, bit + 11, 1132, desc + 1, desc + 39};
  const uint8_t bad_vals[6] = {0, 0, (uint8_t)(rom[bit + 11] ^ 0xFF), 0x45, 2, 7};
  for (int i = 0; i < 6; i++) {
    uint8_t var[4096];
    memcpy(var, rom, 4096);
    var[bad_offs[i]] = bad_vals[i];
    check_true(oa_vbios_fwsec((coax_rv_u8){var, 4096}, (coax_v_u64){out5, 5}) == 0, "corrupt vbios reject");
  }
  check_true(oa_vbios_fwsec((coax_rv_u8){rom, 4095}, (coax_v_u64){out5, 5}) == 0, "truncated vbios reject");

  /* WPR2 downward layout golden RTX 3090 24 GiB check */
  const uint64_t wpr_in[8] = {24ULL << 30, 0, 0, 0, 24576, 0x5053000ULL, 129ULL << 20, 1ULL << 20};
  const uint64_t wpr_exp[8] = {
      0x5FFF00000ULL, 0x5FFF00000ULL, 0x5FFE00000ULL, 0x5FFDFA000ULL,
      0x5FADA0000ULL, 0x5F2C00000ULL, 0x5F2B00000ULL, 0x5F2A00000ULL};
  uint64_t wpr_got[8] = {0};
  check_true(oa_wpr_layout((coax_v_u64){wpr_got, 8}, (coax_rv_u64){wpr_in, 8}) == 1, "oa_wpr_layout");
  compare_bytes("WPR2 downward layout", (const uint8_t *)wpr_got, (const uint8_t *)wpr_exp, sizeof(wpr_exp));

  printf("PASS [3/6] VBIOS PCIR/NPDE/BIT/Falcon v3, FWSEC-FRTS DMEM 768B, and WPR2 layout\n");
}

/* ---- Test Suite 4: RISC-V ELF & 3-Level Radix3 Tree ---- */

static void test_elf_and_radix3(void) {
  /* Build synthetic minimal valid R610 RISC-V ELF (512 B) */
  uint8_t elf[512];
  memset(elf, 0, sizeof(elf));
  wr64(elf, 0, 0x00010102464C457FULL);
  wr32(elf, 16, 0x00F30001U);
  wr32(elf, 20, 1);
  wr64(elf, 40, 192);
  wr16(elf, 52, 64);
  wr16(elf, 58, 64);
  wr16(elf, 60, 5);
  wr16(elf, 62, 1);
  static const char shstr[] = "\0.shstrtab\0.fwimage\0.fwversion\0.fwsignature_ga10x";
  memcpy(elf + 64, shstr, sizeof(shstr));
  memcpy(elf + 160, "610.43.02", 10);
  wr32(elf, 256, 1); wr32(elf, 260, 3); wr64(elf, 280, 64); wr64(elf, 288, sizeof(shstr));
  wr32(elf, 320, 11); wr32(elf, 324, 1); wr64(elf, 344, 128); wr64(elf, 352, 32);
  wr32(elf, 384, 20); wr32(elf, 388, 1); wr64(elf, 408, 160); wr64(elf, 416, 10);
  wr32(elf, 448, 31); wr32(elf, 452, 1); wr64(elf, 472, 176); wr64(elf, 480, 16);

  uint64_t sec[6] = {0};
  check_true(oa_fw_sections((coax_rv_u8){elf, 512}, (coax_v_u64){sec, 6}) == 1, "oa_fw_sections");
  check_true(sec[0] == 128 && sec[1] == 32 && sec[2] == 160 && sec[3] == 10 && sec[4] == 176 && sec[5] == 16,
             "fw_sections exact");
  check_true(oa_fw_sections_arch((coax_rv_u8){elf, 512}, 1, (coax_v_u64){sec, 6}) == 1 && sec[4] == 176,
             "fw_sections_arch GA10x");
  check_true(oa_fw_sections_arch((coax_rv_u8){elf, 512}, 2, (coax_v_u64){sec, 6}) == 0,
             "fw_sections_arch rejects GA10x-only ELF for AD10x");
  /* Switch signature section name to .fwsignature_ad10x and verify AD10x selection */
  uint8_t elf_ad[512];
  memcpy(elf_ad, elf, 512);
  memcpy(elf_ad + 64 + 31, ".fwsignature_ad10x", 18);
  check_true(oa_fw_sections_arch((coax_rv_u8){elf_ad, 512}, 2, (coax_v_u64){sec, 6}) == 1 &&
             sec[4] == 176 && sec[5] == 16,
             "fw_sections_arch AD10x");
  check_true(oa_fw_sections_arch((coax_rv_u8){elf_ad, 512}, 1, (coax_v_u64){sec, 6}) == 0,
             "fw_sections_arch rejects AD10x-only ELF for GA10x");
  check_true(oa_fw_sections((coax_rv_u8){elf, 511}, (coax_v_u64){sec, 6}) == 0, "fw_sections truncated");
  elf[160] = 'X';
  check_true(oa_fw_sections((coax_rv_u8){elf, 512}, (coax_v_u64){sec, 6}) == 0, "fw_sections wrong version");

  /* Radix3 byte-for-byte across 1, 512, 513, and 20563 (~84 MB real gsp_ga10x.bin frame count!) */
  const size_t counts[4] = {1, 512, 513, 20563};
  for (int ci = 0; ci < 4; ci++) {
    size_t count = counts[ci];
    size_t leaves = (count + 511U) / 512U;
    size_t mids = (leaves + 511U) / 512U;
    size_t size = (1U + mids + leaves) * 4096U;
    uint64_t base = 0x801234000ULL;

    uint64_t *frames = (uint64_t *)malloc(count * sizeof(uint64_t));
    uint8_t *got = (uint8_t *)malloc(size);
    uint8_t *exp = (uint8_t *)calloc(1, size);
    check_true(frames && got && exp, "radix3 alloc");
    memset(got, 0xA5, size);
    for (size_t i = 0; i < count; i++) {
      frames[i] = 0x123400000ULL + (uint64_t)(i * 7U) * 4096ULL;
    }
    for (size_t i = 0; i < mids; i++) wr64(exp, i * 8U, base + (uint64_t)(1U + i) * 4096ULL);
    for (size_t i = 0; i < leaves; i++) wr64(exp, 4096U + i * 8U, base + (uint64_t)(1U + mids + i) * 4096ULL);
    size_t leaf_start = (1U + mids) * 4096U;
    for (size_t i = 0; i < count; i++) wr64(exp, leaf_start + i * 8U, frames[i]);

    check_true(oa_radix3_build((coax_v_u8){got, (int64_t)size}, base, (coax_rv_u64){frames, (int64_t)count}) == size,
               "oa_radix3_build");
    compare_bytes("radix3 tree", got, exp, size);

    /* Walk start, mid, and end indices */
    const size_t probe_idx[3] = {0, count / 2, count - 1};
    for (int pi = 0; pi < 3; pi++) {
      uint64_t walked = 0;
      check_true(oa_radix3_walk((coax_rv_u8){got, (int64_t)size}, base, probe_idx[pi],
                                (coax_v_u64){&walked, 1}) == 1,
                 "oa_radix3_walk");
      check_true(walked == frames[probe_idx[pi]], "radix3_walk exact DMA");
    }
    check_true(oa_radix3_build((coax_v_u8){got, (int64_t)size - 1}, base, (coax_rv_u64){frames, (int64_t)count}) == 0,
               "radix3 short arena reject");
    frames[count - 1] += 1;
    check_true(oa_radix3_build((coax_v_u8){got, (int64_t)size}, base, (coax_rv_u64){frames, (int64_t)count}) == 0,
               "radix3 unaligned frame reject");

    free(frames);
    free(got);
    free(exp);
  }

  printf("PASS [4/6] RISC-V ELF section extraction and 3-level Radix3 (1..20,563 frames exact)\n");
}

/* ---- Test Suite 5: Ampere/Ada GMMU v2 (4K + 2M, Policies 0 & 1, Apertures FB & Sysmem) ---- */

static void test_gmmu_v2(void) {
  static uint8_t tables[16 * 4096];
  static uint8_t expected[16 * 4096];
  static uint8_t snap[16 * 4096];
  const uint64_t dma = 0x123400000ULL;
  const uint64_t va_base = 0x89ABCD000000ULL;

  const struct {
    uint32_t shift;
    uint64_t pa;
    uint32_t ap;
    uint32_t vol;
  } cases[4] = {
      {12, 0x112345000ULL, 0, 1},
      {12, 0x1689ABCDEF000ULL, 2, 0},
      {21, 0x8600000ULL, 0, 0},
      {21, 0x12340000000ULL, 2, 1},
  };

  for (uint64_t tbl_ap = 1; tbl_ap <= 2; tbl_ap++) {
    for (uint64_t policy = 0; policy <= 1; policy++) {
      memset(tables, 0xA5, sizeof(tables));
      memset(expected, 0, sizeof(expected));
      uint64_t ctx[5] = {dma, 16, 0, tbl_ap, policy};
      check_true(oa_gmmu_init((coax_v_u64){ctx, 5}, (coax_v_u8){tables, sizeof(tables)}) == 1, "oa_gmmu_init");
      check_true(ctx[2] == 1, "gmmu used_pages == 1");
      /* Zero unallocated pages of `tables` ONLY after init? No — gmmu_init only zeros page 0; pages 1..4 are zeroed as allocated! */
      /* Verify exact bytes for allocated pages (0..used_pages-1) after each mapping! */

      for (int j = 0; j < 4; j++) {
        uint64_t va = va_base + ((j < 2) ? ((uint64_t)j * 4096ULL) : ((uint64_t)j << 21));
        check_true(oa_gmmu_map((coax_v_u64){ctx, 5}, (coax_v_u8){tables, sizeof(tables)},
                               va, cases[j].pa, cases[j].shift, cases[j].ap, cases[j].vol) == 1,
                   "oa_gmmu_map");

        const uint32_t dir_shifts[3] = {47, 38, 29};
        for (int depth = 0; depth < 3; depth++) {
          uint64_t ptr = ref_gmmu_pde(dma + (uint64_t)(depth + 1) * 4096ULL, tbl_ap, policy, false);
          wr64(expected, (size_t)depth * 4096U + (size_t)((va >> dir_shifts[depth]) & 511U) * 8U, ptr);
        }
        size_t dual = 3U * 4096U + (size_t)((va >> 21) & 255U) * 16U;
        uint64_t leaf = ref_gmmu_pte(cases[j].pa, cases[j].ap, cases[j].vol);
        if (cases[j].shift == 12) {
          uint64_t ptr = ref_gmmu_pde(dma + 4U * 4096ULL, tbl_ap, policy, true);
          wr64(expected, dual, policy ? 0ULL : 32ULL);
          wr64(expected, dual + 8, ptr);
          wr64(expected, 4U * 4096U + (size_t)((va >> 12) & 511U) * 8U, leaf);
        } else {
          wr64(expected, dual, leaf);
          wr64(expected, dual + 8, 0ULL);
        }
        compare_bytes("GMMU v2 allocated pages", tables, expected, (size_t)ctx[2] * 4096U);

        const uint64_t deltas[4] = {0, 1, 0xABC, (1ULL << cases[j].shift) - 1ULL};
        for (int di = 0; di < 4; di++) {
          uint64_t out3[3] = {0};
          check_true(oa_gmmu_walk((coax_rv_u64){ctx, 5}, (coax_rv_u8){tables, sizeof(tables)},
                                  va + deltas[di], (coax_v_u64){out3, 3}) == 1,
                     "oa_gmmu_walk");
          check_true(out3[0] == cases[j].pa + deltas[di] &&
                     out3[1] == cases[j].ap &&
                     out3[2] == (1ULL << cases[j].shift),
                     "gmmu_walk exact PA/aperture/leaf");
        }
      }

      /* Reject conflicts, out-of-range VA/PA, unmapped walk, and OOM without mutating tables. */
      memcpy(snap, tables, sizeof(tables));
      check_true(oa_gmmu_map((coax_v_u64){ctx, 5}, (coax_v_u8){tables, sizeof(tables)},
                             va_base, 0, 21, 0, 0) == 0,
                 "reject 2M over 4K");
      check_true(oa_gmmu_map((coax_v_u64){ctx, 5}, (coax_v_u8){tables, sizeof(tables)},
                             va_base + (2ULL << 21), 0, 12, 0, 0) == 0,
                 "reject 4K over 2M");
      check_true(oa_gmmu_map((coax_v_u64){ctx, 5}, (coax_v_u8){tables, sizeof(tables)},
                             1ULL << 48, 0, 12, 0, 0) == 0,
                 "reject VA>=2^48");
      check_true(oa_gmmu_map((coax_v_u64){ctx, 5}, (coax_v_u8){tables, sizeof(tables)},
                             0, 1ULL << 37, 12, 0, 0) == 0,
                 "reject FB PA>=2^37");
      uint64_t out3[3] = {0};
      check_true(oa_gmmu_walk((coax_rv_u64){ctx, 5}, (coax_rv_u8){tables, sizeof(tables)},
                              0, (coax_v_u64){out3, 3}) == 0,
                 "reject unmapped walk");
      ctx[1] = ctx[2]; /* cap = used -> OOM */
      check_true(oa_gmmu_map((coax_v_u64){ctx, 5}, (coax_v_u8){tables, sizeof(tables)},
                             0x3000, 0, 12, 2, 0) == 0,
                 "reject OOM");
      compare_bytes("GMMU v2 unchanged on reject", tables, snap, sizeof(tables));
    }
  }

  printf("PASS [5/6] GMMU v2 (4K+2M, FB+Sysmem, policy 0+1, conflicts & OOM transactional)\n");
}

/* ---- Test Suite 6: GA10x vs AD10x SKU Classes, Pushbuffers, and QMD v03_00 (0x86 / 0x89) ---- */

static void test_ga10x_ad10x_and_qmd(void) {
  uint32_t cls[6] = {0};

  /* RTX 3090 (10de:2204) -> Ampere SM86: 0xC56F / 0xC7B5 / 0xC7C0 / SASS 0x86 / QMD v3 */
  check_true(oa_gpu_probe_classes(0x10DE, 0x2204, (coax_v_u32){cls, 6}) == 1, "probe 10de:2204");
  check_true(cls[0] == 1 && cls[1] == 0xC56F && cls[2] == 0xC7B5 &&
             cls[3] == 0xC7C0 && cls[4] == 0x86 && cls[5] == 3,
             "GA102 classes exact");

  /* RTX 4080 (10de:2704), 4080 Super (2702), L40S (26b9), 6000 Ada (26b1) -> Ada SM89: 0xC9C0 / SASS 0x89 */
  const uint16_t ada_ids[4] = {0x2704, 0x2702, 0x26B9, 0x26B1};
  for (int i = 0; i < 4; i++) {
    check_true(oa_gpu_probe_classes(0x10DE, ada_ids[i], (coax_v_u32){cls, 6}) == 1, "probe Ada SKU");
    check_true(cls[0] == 2 && cls[1] == 0xC56F && cls[2] == 0xC7B5 &&
               cls[3] == 0xC9C0 && cls[4] == 0x89 && cls[5] == 3,
               "AD10x classes exact");
  }
  check_true(oa_gpu_probe_classes(0x8086, 0x2704, (coax_v_u32){cls, 6}) == 0, "reject non-NVIDIA");

  /* Exact 256-byte QMD v03_00 comparison for BOTH Ampere SM86 (0x86) and Ada SM89 (0x89) */
  for (uint32_t arch = 1; arch <= 2; arch++) {
    uint8_t qmd_guard[256 + 32];
    uint8_t cbuf0[768];
    uint8_t exp_qmd[256];
    uint8_t exp_cbuf0[768];
    memset(qmd_guard, 0xA5, sizeof(qmd_guard));
    memset(cbuf0, 0, sizeof(cbuf0));
    memset(exp_qmd, 0, sizeof(exp_qmd));
    memset(exp_cbuf0, 0, sizeof(exp_cbuf0));

    uint64_t prog_va = 0x0000001000040000ULL;
    uint64_t prog_sz = 512ULL;
    uint64_t cbuf0_va = 0x0000001000030100ULL;
    uint64_t rel_va = 0x0000001000032000ULL;
    uint64_t rel_val = 0xCAFEBABE12345678ULL;
    uint32_t sass = (arch == 1) ? 0x86U : 0x89U;

    check_true(oa_gpu_fill_qmd(arch, prog_va, prog_sz, cbuf0_va, 16, 0x400, 1, 256,
                               rel_va, rel_val, 1,
                               (coax_v_u8){qmd_guard + 16, 256}, (coax_v_u8){cbuf0, 768}) == 1,
               "oa_gpu_fill_qmd");
    check_canaries("qmd_v03_00", qmd_guard, 256);

    wr32(exp_qmd, 4 * 4, 0x0000007FU);
    wr32(exp_qmd, 5 * 4, 0x20000000U);
    wr32(exp_qmd, 8 * 4, (uint32_t)((prog_va >> 8) & 0xFFFFFFFFULL));
    wr32(exp_qmd, 11 * 4, 0x44030000U);
    wr32(exp_qmd, 12 * 4, 1);
    wr32(exp_qmd, 13 * 4, 1);
    wr32(exp_qmd, 14 * 4, 1);
    wr32(exp_qmd, 17 * 4, 0x400U | (9U << 18) | (0x1AU << 25));
    wr32(exp_qmd, 18 * 4, (256U << 16) | 0x0030U);
    wr32(exp_qmd, 19 * 4, 0x00010001U);
    wr32(exp_qmd, 20 * 4, (16U << 8) | 1U | (9U << 17));
    wr32(exp_qmd, 23 * 4, 1U << 27);
    wr32(exp_qmd, 24 * 4, (uint32_t)(rel_va & 0xFFFFFFFFULL));
    wr32(exp_qmd, 25 * 4, (uint32_t)((rel_va >> 32) & 0xFFU) | 0xA0880000U);
    wr32(exp_qmd, 26 * 4, (uint32_t)(rel_val & 0xFFFFFFFFULL));
    wr32(exp_qmd, 27 * 4, (uint32_t)(rel_val >> 32));
    wr32(exp_qmd, 32 * 4, (uint32_t)(cbuf0_va & 0xFFFFFFFFULL));
    wr32(exp_qmd, 33 * 4, (uint32_t)((cbuf0_va >> 32) & 0x1FFFFU) | (0x30U << 19));
    wr32(exp_qmd, 48 * 4, (uint32_t)(prog_va & 0xFFFFFFFFULL));
    wr32(exp_qmd, 49 * 4, (uint32_t)((prog_va >> 32) & 0x1FFFFU));
    wr32(exp_qmd, 50 * 4, 0);
    wr32(exp_qmd, 51 * 4, (uint32_t)((prog_va >> 40) & 0x1FFU) | ((uint32_t)(prog_sz >> 8) << 9) | (sass << 24));

    compare_bytes(arch == 1 ? "QMD v03_00 SM86" : "QMD v03_00 SM89", qmd_guard + 16, exp_qmd, 256);

    wr32(exp_cbuf0, 0x00, 256U); /* blockDim.x */
    wr32(exp_cbuf0, 0x04, 1U);   /* blockDim.y */
    wr32(exp_cbuf0, 0x08, 1U);   /* blockDim.z */
    wr32(exp_cbuf0, 0x0C, 1U);   /* gridDim.x */
    wr32(exp_cbuf0, 0x10, 1U);   /* gridDim.y */
    wr32(exp_cbuf0, 0x14, 1U);   /* gridDim.z */
    wr64(exp_cbuf0, 0x18, 0x0000729400000000ULL);
    wr64(exp_cbuf0, 0x20, 0x0000729300000000ULL);
    wr64(exp_cbuf0, 0x28, 0x0000000000FFFDC0ULL);
    compare_bytes("cbuf0 driver windows", cbuf0, exp_cbuf0, 0x30);
  }

  /* Pushbuffer exact dword check: Ada compute init (0xC9C0), DMA copy (0xC7B5), launch PCAS */
  uint32_t pb[32] = {0};
  int64_t nw = oa_pb_build_compute_init((coax_v_u32){pb, 32}, 0xC9C0, 0x1000050000ULL, 0x1000028000ULL, 1);
  check_true(nw == 23 && pb[0] == ((2U << 28) | (1U << 16) | (1U << 13) | 0U) && pb[1] == 0xC9C0U,
             "compute_init Ada 0xC9C0");
  nw = oa_pb_build_dma_copy((coax_v_u32){pb, 32}, 0x1000033000ULL, 0x2000000000ULL, 1024, 0x1000028000ULL, 2);
  check_true(nw == 17 && pb[0] == ((2U << 28) | (4U << 16) | (4U << 13) | (0x0400U >> 2)) && pb[8] == 0x182U,
             "dma_copy 0xC7B5");
  nw = oa_pb_build_compute_launch((coax_v_u32){pb, 32}, 0x1000030000ULL);
  check_true(nw == 6 && pb[1] == 0x1011U && pb[3] == 0x10000300U && pb[5] == 9U, "compute_launch PCAS");

  printf("PASS [6/6] GA10x/AD10x SKU classes, QMD v03_00 (0x86/0x89), and pushbuffers\n");
}

int main(void) {
  test_r610_abi();
  test_r610_queue_and_wire();
  test_vbios_and_wpr2();
  test_elf_and_radix3();
  test_gmmu_v2();
  test_ga10x_ad10x_and_qmd();

  printf("R610_ORACLE_PASS: checks=%llu total_bytes_compared=%llu byte_mismatches=%llu\n",
         (unsigned long long)g_checks_passed,
         (unsigned long long)g_total_bytes_compared,
         (unsigned long long)g_byte_mismatches);
  return (g_byte_mismatches == 0) ? 0 : 1;
}
