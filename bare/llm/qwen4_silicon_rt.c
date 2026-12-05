/* Firm reason: 2 (freestanding zero-libc bare-metal physical GA10x/AD10x Qwen4-35B-A3B silicon inference engine: QMD v03_00 + cbuf2/cbuf4/LMEM + 0xC7B5 DMA Copy, GGUF v3 parser, freestanding BPE tokenizer, zero-VRAM Layer-1 PLE gather, and 3-tier Ch. 96 decayed-heat MoE expert cache; zero Linux, zero CUDA, zero libc) */
#include "qwen4_silicon_rt.h"
#include "qwen4_grids.h"

/* ---- External Narrow Boundaries (provided by mmio_boundary.c + hw_bringup.coax + EFI entry) ---- */

extern void com1_putc(uint8_t ch);
extern uint32_t oa_mmio_rd32(uint64_t addr);
extern void oa_mmio_wr32(uint64_t addr, uint32_t val);
extern void oa_dma_wr32(uint64_t phys_addr, uint32_t val);
extern void oa_dma_wr64(uint64_t phys_addr, uint64_t val);
extern void oa_fence_mfence(void);
extern void oa_fence_sfence(void);
extern void oa_fence_lfence(void);
extern void oa_cpu_pause(void);
extern uint64_t oa_rdtsc(void);

typedef struct { const uint8_t *data; int64_t count; } Q4CRvU8;
typedef struct { uint8_t *data; int64_t count; } Q4CVU8;
typedef struct { uint64_t *data; int64_t count; } Q4CVU64;

extern int32_t oa_hw_audit_coaxgpu(Q4CRvU8 bundle, uint32_t want_arch, Q4CVU8 audit_scr);
extern uint32_t oa_hw_gmmu_map_2m(Q4CVU8 dma, uint64_t dma_pa, Q4CVU64 used_pages_io,
                                  uint64_t va_start, uint64_t pa_start, uint64_t num_2m,
                                  uint32_t aperture, uint32_t is_vol);
extern uint32_t oa_hw_tlb_inv(uint64_t bar0, uint64_t gmmu_dma_base);
extern uint32_t oa_hw_query_telemetry(uint64_t bar0, Q4CVU8 dma, uint64_t dma_pa,
                                      Q4CVU64 rpc_io, uint64_t int_ids, Q4CVU64 out_tel);

/* ---- Zero-Libc Memory, String & Serial Helpers ---- */

static void s_zero(void *dst, size_t n) {
  uint8_t *p = (uint8_t *)dst;
  while (n >= 8 && (((uintptr_t)p) & 7U) == 0) {
    *(uint64_t *)p = 0;
    p += 8;
    n -= 8;
    __asm__ volatile("" ::: "memory");
  }
  while (n > 0) {
    *p++ = 0;
    n--;
    __asm__ volatile("" ::: "memory");
  }
}

static void s_copy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  while (n >= 8 && (((uintptr_t)d | (uintptr_t)s) & 7U) == 0) {
    *(uint64_t *)d = *(const uint64_t *)s;
    d += 8;
    s += 8;
    n -= 8;
    __asm__ volatile("" ::: "memory");
  }
  while (n > 0) {
    *d++ = *s++;
    n--;
    __asm__ volatile("" ::: "memory");
  }
}

static int s_memeq(const void *a, const void *b, size_t n) {
  const uint8_t *pa = (const uint8_t *)a;
  const uint8_t *pb = (const uint8_t *)b;
  for (size_t i = 0; i < n; i++) {
    if (pa[i] != pb[i]) return 0;
  }
  return 1;
}

static size_t s_strlen(const char *s) {
  size_t n = 0;
  while (s[n]) n++;
  return n;
}

static int s_streq_n(const char *a, size_t alen, const char *lit) {
  size_t blen = s_strlen(lit);
  if (alen != blen) return 0;
  return s_memeq(a, lit, alen);
}

static int s_streq(const char *a, const char *b) {
  while (*a && *b) {
    if (*a != *b) return 0;
    a++; b++;
  }
  return (*a == 0 && *b == 0);
}

static int s_starts_with(const char *a, size_t alen, const char *pfx) {
  size_t plen = s_strlen(pfx);
  if (alen < plen) return 0;
  return s_memeq(a, pfx, plen);
}

static void rt_puts(const char *s) {
  while (*s) com1_putc((uint8_t)*s++);
}

static void rt_put_dec(uint64_t v) {
  char buf[24];
  int n = 0;
  if (v == 0) { com1_putc('0'); return; }
  while (v > 0 && n < 23) { buf[n++] = (char)('0' + (v % 10)); v /= 10; }
  while (n > 0) com1_putc((uint8_t)buf[--n]);
}

static void rt_put_hex(uint64_t v, int nibs) {
  static const char hx[] = "0123456789abcdef";
  for (int i = nibs - 1; i >= 0; i--) {
    com1_putc((uint8_t)hx[(v >> (i * 4)) & 0xFU]);
  }
}

static inline uint16_t rd16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd64(const uint8_t *p) {
  return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static inline void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
  p[2] = (uint8_t)((v >> 16) & 0xFFU);
  p[3] = (uint8_t)((v >> 24) & 0xFFU);
}
static inline void wr64(uint8_t *p, uint64_t v) {
  wr32(p, (uint32_t)(v & 0xFFFFFFFFULL));
  wr32(p + 4, (uint32_t)(v >> 32));
}
static inline uint32_t f32_to_u32(float f) {
  union { float f; uint32_t u; } u; u.f = f; return u.u;
}
static inline float u32_to_f32(uint32_t x) {
  union { float f; uint32_t u; } u; u.u = x; return u.f;
}

static void *work_alloc(Q4SiliconCtx *ctx, size_t nbytes, size_t align) {
  if (align < 8) align = 8;
  uint64_t cur = (ctx->work_cur + (align - 1ULL)) & ~(uint64_t)(align - 1ULL);
  if (cur + nbytes > ctx->work_size) return NULL;
  void *ptr = ctx->work_base + cur;
  ctx->work_cur = cur + nbytes;
  return ptr;
}

/* ---- GPU Hardware Constants (GA10x / AD10x 0xC56F / 0xC7C0|0xC9C0 / 0xC7B5) ---- */

#define M3_VA_LAUNCH_BASE          0x0000003000000000ULL
#define M3_VA_SHARD0_BASE          0x0000004000000000ULL

#define NV_BAR0_DOORBELL           0xBB0090ULL
#define NV_USERD_GPPUT             140ULL
#define NV_GPFIFO_MASK             4095ULL

#define NV_GPU_LOCAL_MEM_WINDOW    0x0000729300000000ULL
#define NV_GPU_SHARED_MEM_WINDOW   0x0000729400000000ULL
#define NV_CBUF0_STACK_LIMIT       0x0000000000FFFDC0ULL

#define NVC56F_NON_STALL_INTR      0x0020U
#define NVC56F_SEM_ADDR_LO         0x005CU
#define NVC56F_SEM_EXEC_REL64_WFI  0x01100001U

#define NVC7C0_WAIT_FOR_IDLE       0x0110U
#define NVC7C0_INV_CACHES_WFI      0x021CU
#define NVC7C0_SEND_PCAS_A         0x02B4U
#define NVC7C0_SEND_PCAS2_B        0x02C0U
#define NVC7C0_PCAS_PREFETCH_SCHED 0x00000009U
#define NVC7C0_INV_CACHES_NO_WFI   0x1698U
#define NVC7C0_INV_ALL_CACHES      0x00001011U
#define NVC7C0_INV_DATA_CONST_FL   0x00001014U

#define NVC7B5_LAUNCH_DMA          0x0300U
#define NVC7B5_OFFSET_IN_UPPER     0x0400U
#define NVC7B5_LINE_LENGTH_IN      0x0418U
#define NVC7B5_DMA_COPY_PITCH_FL   0x00000186U /* pitch in/out + non_pipelined + flush_enable */

#define QMD_DW4_FLAGS              0x0000007FU
#define QMD_DW5_INVALIDATE         0x20000000U
#define QMD_DW11_FLAGS             0x44030000U

/* Launch Ring layout inside 64 MiB launch_pa:
   [0x000000 .. 0x200000] 2 MiB: 2048 QMD+cbuf0 slots (1024 B each: 256B QMD + 768B cbuf0)
   [0x200000 .. 0x400000] 2 MiB: 524,288 pushbuffer dwords
   [0x400000 .. 0x500000] 1 MiB: semaphore @ +0, readback @ +0x1000, ple_stage @ +0x10000
   [0x500000 .. 0x3F00000] 58 MiB: general DMA upload/download staging buffer */
#define LR_OFF_QMD                 0x000000ULL
#define LR_QMD_SLOTS               2048U
#define LR_QMD_STRIDE              1024ULL
#define LR_OFF_PB                  0x200000ULL
#define LR_PB_DWORDS               524288U
#define LR_OFF_SEM                 0x400000ULL
#define LR_OFF_STAGE               0x500000ULL
#define LR_STAGE_BYTES             0x03800000ULL /* 56 MiB */

static inline uint32_t nv_mthd(uint32_t subc, uint32_t mthd, uint32_t cnt) {
  return (2U << 28) | (cnt << 16) | (subc << 13) | (mthd >> 2);
}

/* ---- Kernel Inventory (exact 30 kernels in qwen4-sm89.coaxgpu) ---- */

enum {
  QK_DEQUANT_ROW = 0,
  QK_EMBED_HC_INIT,
  QK_MMVQ,
  QK_MMVQ_1R,
  QK_MMVQ_NB8,
  QK_HC_NORM,
  QK_HC_SILU_SPLIT,
  QK_HC_MIX_GATE,
  QK_HC_COMBINE,
  QK_PLE_GATE,
  QK_PLE_CONV_RESIDUAL,
  QK_GDN_CONV_SILU,
  QK_GDN_L2NORM,
  QK_GDN_RECURRENCE,
  QK_ATTN_PREP_QKV,
  QK_QSA_STORE_K,
  QK_QSA_POOL_BLOCKS,
  QK_QSA_PREP_Q,
  QK_QSA_SCORE_BLOCKS,
  QK_QSA_SELECT_TOPK,
  QK_ATTN_GQA_SK,
  QK_ATTN_SK_REDUCE,
  QK_MOE_ROUTER,
  QK_MOE_UP_GATE,
  QK_MOE_DOWN_ACCUM,
  QK_SWIGLU_MUL,
  QK_MTP_CONCAT_EH,
  QK_COPY_F32,
  QK_ARGMAX_S1,
  QK_ARGMAX_S2
};

static const char *const k_q4_names[Q4S_KCOUNT] = {
  "q4_dequant_row",
  "q4_embed_hc_init",
  "q4_mmvq",
  "q4_mmvq_1r",
  "q4_mmvq_nb8",
  "q4_hc_norm",
  "q4_hc_silu_split",
  "q4_hc_mix_gate",
  "q4_hc_combine",
  "q4_ple_gate",
  "q4_ple_conv_residual",
  "q4_gdn_conv_silu",
  "q4_gdn_l2norm",
  "q4_gdn_recurrence",
  "q4_attn_prep_qkv",
  "q4_qsa_store_k",
  "q4_qsa_pool_blocks",
  "q4_qsa_prep_q",
  "q4_qsa_score_blocks",
  "q4_qsa_select_topk",
  "q4_attn_gqa_sk",
  "q4_attn_sk_reduce",
  "q4_moe_router",
  "q4_moe_up_gate",
  "q4_moe_down_accum",
  "q4_swiglu_mul",
  "q4_mtp_concat_eh",
  "q4_copy_f32",
  "q4_argmax_s1",
  "q4_argmax_s2"
};

static const uint32_t k_q4_threads[Q4S_KCOUNT] = {
  0,   /* q4_dequant_row */
  0,   /* q4_embed_hc_init */
  128, /* q4_mmvq */
  128, /* q4_mmvq_1r */
  128, /* q4_mmvq_nb8 */
  256, /* q4_hc_norm */
  0,   /* q4_hc_silu_split */
  0,   /* q4_hc_mix_gate */
  0,   /* q4_hc_combine */
  256, /* q4_ple_gate */
  0,   /* q4_ple_conv_residual */
  0,   /* q4_gdn_conv_silu */
  128, /* q4_gdn_l2norm */
  128, /* q4_gdn_recurrence */
  256, /* q4_attn_prep_qkv */
  0,   /* q4_qsa_store_k */
  128, /* q4_qsa_pool_blocks */
  128, /* q4_qsa_prep_q */
  128, /* q4_qsa_score_blocks */
  256, /* q4_qsa_select_topk */
  32,  /* q4_attn_gqa_sk */
  256, /* q4_attn_sk_reduce */
  256, /* q4_moe_router */
  128, /* q4_moe_up_gate */
  128, /* q4_moe_down_accum */
  0,   /* q4_swiglu_mul */
  0,   /* q4_mtp_concat_eh */
  0,   /* q4_copy_f32 */
  256, /* q4_argmax_s1 */
  256  /* q4_argmax_s2 */
};

/* Exact SM89 `.nv.global.init` (24B `__cudart_i2opi_f` Payne-Hanek trig constant) */
static const uint8_t k_nv_global_init_24[24] = {
  0x41,0x90,0x43,0x3c, 0x99,0x95,0x62,0xdb, 0xc0,0xdd,0x34,0xf5,
  0xd1,0x57,0x27,0xfc, 0x29,0x15,0x44,0x4e, 0x6e,0x83,0xf9,0xa2
};

/* Exact SM89 `.nv.constant2.*` blobs (verified 30/30 SHA-256 against qwen4-sm89.coaxgpu) */
static const uint64_t k_cbuf2_attn_sk_reduce[3] = { 3ULL, 2ULL, 1ULL };
static const uint64_t k_cbuf2_trig_2pi[1]       = { 0x3BF921FB54442D19ULL };
static const uint64_t k_cbuf2_stride_256[3]     = { 0x300ULL, 0x200ULL, 0x100ULL };
static const uint64_t k_cbuf2_embed_hc[7]       = { 7ULL, 6ULL, 5ULL, 4ULL, 3ULL, 2ULL, 1ULL };

/* ---- Pipelined Pushbuffer + QMD v03_00 Submission Engine ---- */

static int gpu_flush_wait(Q4SiliconCtx *ctx) {
  if (!ctx->pb_in_batch || ctx->pb_pos == ctx->pb_batch_start) {
    ctx->pb_in_batch = false;
    return 0;
  }
  ctx->sem_seq += 1ULL;
  uint64_t target = ctx->sem_seq;

  uint32_t p = ctx->pb_pos;
  uint32_t *pb = ctx->pb_cpu;
  pb[p++] = nv_mthd(0, NVC56F_SEM_ADDR_LO, 5);
  pb[p++] = (uint32_t)(ctx->sem_va & 0xFFFFFFFFULL);
  pb[p++] = (uint32_t)(ctx->sem_va >> 32);
  pb[p++] = (uint32_t)(target & 0xFFFFFFFFULL);
  pb[p++] = (uint32_t)(target >> 32);
  pb[p++] = NVC56F_SEM_EXEC_REL64_WFI;
  pb[p++] = nv_mthd(0, NVC56F_NON_STALL_INTR, 1);
  pb[p++] = 0;

  uint32_t nwords = p - ctx->pb_batch_start;
  uint64_t entry_pb_va = ctx->pb_va + (uint64_t)ctx->pb_batch_start * 4ULL;
  uint64_t gpfifo_ent = ((uint64_t)nwords << 42) | (1ULL << 41) | entry_pb_va;

  oa_fence_sfence();
  uint64_t slot = ctx->comp_put & NV_GPFIFO_MASK;
  oa_dma_wr64(ctx->gpfifo_pa + slot * 8ULL, gpfifo_ent);
  ctx->comp_put = (ctx->comp_put + 1ULL) & NV_GPFIFO_MASK;
  oa_fence_sfence();
  oa_dma_wr32(ctx->userd_pa + NV_USERD_GPPUT, (uint32_t)ctx->comp_put);
  oa_fence_sfence();
  oa_mmio_wr32(ctx->bar0 + NV_BAR0_DOORBELL, ctx->work_token);

  uint64_t t0 = oa_rdtsc();
  uint64_t timeout_ticks = (ctx->tsc_per_ms > 0) ? (ctx->tsc_per_ms * 15000ULL) : 45000000000ULL;
  for (;;) {
    oa_fence_lfence();
    if (*ctx->sem_cpu >= target) break;
    oa_cpu_pause();
    uint64_t now = oa_rdtsc();
    if (now >= t0 && (now - t0) >= timeout_ticks) {
      rt_puts("QWEN4_GPU_TIMEOUT target="); rt_put_dec(target);
      rt_puts(" got="); rt_put_dec(*ctx->sem_cpu);
      rt_puts(" put="); rt_put_dec(ctx->comp_put);
      rt_puts(" kernels="); rt_put_dec(ctx->kernels_launched);
      rt_puts(" pgraph_intr=0x"); rt_put_hex(oa_mmio_rd32(ctx->bar0 + 0x400100ULL), 8);
      rt_puts(" pgraph_exc=0x"); rt_put_hex(oa_mmio_rd32(ctx->bar0 + 0x400108ULL), 8);
      rt_puts(" trap_addr=0x"); rt_put_hex(oa_mmio_rd32(ctx->bar0 + 0x400704ULL), 8);
      rt_puts(" trap_data=0x"); rt_put_hex(oa_mmio_rd32(ctx->bar0 + 0x400708ULL), 8);
      rt_puts(" mmu_flt_lo=0x"); rt_put_hex(oa_mmio_rd32(ctx->bar0 + 0x100E60ULL), 8);
      rt_puts(" mmu_flt_hi=0x"); rt_put_hex(oa_mmio_rd32(ctx->bar0 + 0x100E64ULL), 8);
      rt_puts(" mmu_flt_st=0x"); rt_put_hex(oa_mmio_rd32(ctx->bar0 + 0x100E68ULL), 8);
      rt_puts("\r\n");
      return 1;
    }
  }

  /* Reset linear ring cursors cleanly once GPU has drained to target! */
  ctx->pb_pos = 0;
  ctx->pb_batch_start = 0;
  ctx->qmd_slot = 0;
  ctx->pb_in_batch = false;
  return 0;
}

static int gpu_ensure_room(Q4SiliconCtx *ctx, uint32_t need_dw, uint32_t need_qmd) {
  if (!ctx->pb_in_batch) {
    ctx->pb_pos = 0;
    ctx->pb_batch_start = 0;
    ctx->qmd_slot = 0;
    ctx->pb_in_batch = true;
    return 0;
  }
  if (ctx->pb_pos + need_dw + 32U >= LR_PB_DWORDS || ctx->qmd_slot + need_qmd >= LR_QMD_SLOTS) {
    if (gpu_flush_wait(ctx) != 0) return 1;
    ctx->pb_in_batch = true;
  }
  return 0;
}

static int gpu_cmd_dma_copy(Q4SiliconCtx *ctx, uint64_t dst_va, uint64_t src_va, uint64_t nbytes) {
  if (nbytes == 0) return 0;
  const uint64_t max_chunk = 16ULL * 1024ULL * 1024ULL;
  uint64_t off = 0;
  while (off < nbytes) {
    uint64_t take = nbytes - off;
    if (take > max_chunk) take = max_chunk;
    if (gpu_ensure_room(ctx, 16, 0) != 0) return 1;
    uint32_t *pb = ctx->pb_cpu;
    uint32_t p = ctx->pb_pos;
    uint64_t s_va = src_va + off;
    uint64_t d_va = dst_va + off;
    pb[p++] = nv_mthd(4, NVC7B5_OFFSET_IN_UPPER, 4);
    pb[p++] = (uint32_t)(s_va >> 32);
    pb[p++] = (uint32_t)(s_va & 0xFFFFFFFFULL);
    pb[p++] = (uint32_t)(d_va >> 32);
    pb[p++] = (uint32_t)(d_va & 0xFFFFFFFFULL);
    pb[p++] = nv_mthd(4, NVC7B5_LINE_LENGTH_IN, 1);
    pb[p++] = (uint32_t)take;
    pb[p++] = nv_mthd(4, NVC7B5_LAUNCH_DMA, 1);
    pb[p++] = NVC7B5_DMA_COPY_PITCH_FL;
    ctx->pb_pos = p;
    off += take;
  }
  /* Flush & invalidate SM shader data/constant caches so subsequent compute sees fresh DMA! */
  if (gpu_ensure_room(ctx, 4, 0) != 0) return 1;
  ctx->pb_cpu[ctx->pb_pos++] = nv_mthd(1, NVC7C0_INV_CACHES_WFI, 1);
  ctx->pb_cpu[ctx->pb_pos++] = NVC7C0_INV_DATA_CONST_FL;
  ctx->dma_bytes_moved += nbytes;
  return 0;
}

static int gpu_upload_cpu(Q4SiliconCtx *ctx, uint64_t dst_vram_va, const void *src, uint64_t nbytes) {
  if (nbytes == 0) return 0;
  const uint8_t *sp = (const uint8_t *)src;
  uint64_t off = 0;
  while (off < nbytes) {
    uint64_t take = nbytes - off;
    if (take > ctx->stage_bytes) take = ctx->stage_bytes;
    if (gpu_flush_wait(ctx) != 0) return 1;
    s_copy(ctx->stage_cpu, sp + off, (size_t)take);
    oa_fence_sfence();
    if (gpu_cmd_dma_copy(ctx, dst_vram_va + off, ctx->stage_va, take) != 0) return 1;
    if (gpu_flush_wait(ctx) != 0) return 1;
    off += take;
  }
  return 0;
}

static int gpu_download_cpu(Q4SiliconCtx *ctx, void *dst, uint64_t src_vram_va, uint64_t nbytes) {
  if (nbytes == 0) return 0;
  uint8_t *dp = (uint8_t *)dst;
  uint64_t off = 0;
  while (off < nbytes) {
    uint64_t take = nbytes - off;
    if (take > ctx->stage_bytes) take = ctx->stage_bytes;
    if (gpu_cmd_dma_copy(ctx, ctx->stage_va, src_vram_va + off, take) != 0) return 1;
    if (gpu_flush_wait(ctx) != 0) return 1;
    oa_fence_lfence();
    s_copy(dp + off, ctx->stage_cpu, (size_t)take);
    off += take;
  }
  return 0;
}

static int gpu_zero_vram(Q4SiliconCtx *ctx, uint64_t vram_va, uint64_t nbytes) {
  if (nbytes == 0) return 0;
  uint64_t zchunk = (nbytes < (4ULL << 20)) ? nbytes : (4ULL << 20);
  if (gpu_flush_wait(ctx) != 0) return 1;
  s_zero(ctx->stage_cpu, (size_t)zchunk);
  oa_fence_sfence();
  uint64_t off = 0;
  while (off < nbytes) {
    uint64_t take = nbytes - off;
    if (take > zchunk) take = zchunk;
    if (gpu_cmd_dma_copy(ctx, vram_va + off, ctx->stage_va, take) != 0) return 1;
    off += take;
  }
  return gpu_flush_wait(ctx);
}

/* ---- Cbuf0 Argument Packer & QMD v03_00 Kernel Launcher ---- */

typedef struct {
  uint8_t *cbuf0;
  uint32_t off;
} CbufPack;

static inline void cp_i64(CbufPack *p, int64_t v) {
  p->off = (p->off + 7U) & ~7U;
  wr64(p->cbuf0 + p->off, (uint64_t)v);
  p->off += 8U;
}

static inline void cp_f32(CbufPack *p, float v) {
  p->off = (p->off + 3U) & ~3U;
  wr32(p->cbuf0 + p->off, f32_to_u32(v));
  p->off += 4U;
}

static inline void cp_view(CbufPack *p, uint64_t va, int64_t count) {
  p->off = (p->off + 7U) & ~7U;
  wr64(p->cbuf0 + p->off, va);
  wr64(p->cbuf0 + p->off + 8U, (uint64_t)count);
  p->off += 16U;
}

static int gpu_begin_kernel(Q4SiliconCtx *ctx, int kid, int64_t items, CbufPack *out_pack, uint64_t *out_qmd_va) {
  if (items <= 0) return 0;
  if (gpu_ensure_room(ctx, 12, 1) != 0) return 1;

  const Q4SKernel *K = &ctx->kern[kid];
  uint32_t slot = ctx->qmd_slot++;
  uint8_t *qmd = ctx->qmd_cpu + (uint64_t)slot * LR_QMD_STRIDE;
  uint8_t *cb0 = qmd + 0x100;
  uint64_t qmd_va = ctx->qmd_va + (uint64_t)slot * LR_QMD_STRIDE;
  uint64_t cb0_va = qmd_va + 0x100ULL;

  s_zero(qmd, 256);
  s_zero(cb0, 0x300);

  uint32_t bx, gx;
  if (K->block_threads > 1U) {
    bx = K->block_threads;
    gx = (uint32_t)items;
  } else {
    bx = 256U;
    gx = (uint32_t)((items + 255) / 256);
  }
  if (gx == 0) gx = 1;

  uint32_t shmem = (K->shmem < 0x400U) ? 0x400U : ((K->shmem + 0x3FFU) & ~0x3FFU);
  uint32_t carveout = 9U; /* 32 KiB SMEM / 96 KiB L1 */
  uint32_t regs = (K->regs < 16U) ? 16U : K->regs;

  uint32_t cb_valid = 1U;
  if (K->cbuf2_va != 0) cb_valid |= (1U << 2);
  if (K->cbuf4_va != 0) cb_valid |= (1U << 4);

  wr32(qmd + 4 * 4, QMD_DW4_FLAGS);
  wr32(qmd + 5 * 4, QMD_DW5_INVALIDATE);
  wr32(qmd + 11 * 4, QMD_DW11_FLAGS);
  wr32(qmd + 12 * 4, gx);
  wr32(qmd + 13 * 4, 1U);
  wr32(qmd + 14 * 4, 1U);

  wr32(qmd + 17 * 4, (shmem & 0x3FFFFU) | (carveout << 18) | (0x1AU << 25));
  wr32(qmd + 18 * 4, ((bx & 0xFFFFU) << 16) | 0x0030U);
  wr32(qmd + 19 * 4, (1U << 16) | 1U);
  wr32(qmd + 20 * 4, ((regs & 0x1FFU) << 8) | cb_valid | (carveout << 17));
  wr32(qmd + 23 * 4, (1U << 27) | (K->lmem_low & 0xFFFFFFU));

  /* cbuf0 (768 B = 0x30 * 16) */
  wr32(qmd + 32 * 4, (uint32_t)(cb0_va & 0xFFFFFFFFULL));
  wr32(qmd + 33 * 4, (uint32_t)((cb0_va >> 32) & 0x1FFFFULL) | (0x30U << 19));

  /* cbuf2 (256 B = 0x10 * 16) */
  if (K->cbuf2_va != 0) {
    wr32(qmd + 36 * 4, (uint32_t)(K->cbuf2_va & 0xFFFFFFFFULL));
    wr32(qmd + 37 * 4, (uint32_t)((K->cbuf2_va >> 32) & 0x1FFFFULL) | (0x10U << 19));
  }
  /* cbuf4 (256 B = 0x10 * 16) */
  if (K->cbuf4_va != 0) {
    wr32(qmd + 40 * 4, (uint32_t)(K->cbuf4_va & 0xFFFFFFFFULL));
    wr32(qmd + 41 * 4, (uint32_t)((K->cbuf4_va >> 32) & 0x1FFFFULL) | (0x10U << 19));
  }

  /* Program address + prefetch + SASS version */
  wr32(qmd + 48 * 4, (uint32_t)(K->prog_va & 0xFFFFFFFFULL));
  wr32(qmd + 49 * 4, (uint32_t)((K->prog_va >> 32) & 0x1FFFFULL));
  wr32(qmd + 50 * 4, 0U);
  uint64_t pf_addr = K->prog_va >> 8;
  wr32(qmd + 8 * 4, (uint32_t)(pf_addr & 0xFFFFFFFFULL));
  uint32_t pf_hi = (uint32_t)((pf_addr >> 32) & 0x1FFULL);
  uint32_t pf_blocks = (uint32_t)(K->code_bytes >> 8);
  if (pf_blocks == 0) pf_blocks = 1;
  if (pf_blocks > 0x1FFU) pf_blocks = 0x1FFU;
  wr32(qmd + 51 * 4, pf_hi | (pf_blocks << 9) | ((ctx->arch & 0xFFU) << 24));

  /* Driver-owned cbuf0 header [0x00..0x30] */
  wr32(cb0 + 0x00, bx);
  wr32(cb0 + 0x04, 1U);
  wr32(cb0 + 0x08, 1U);
  wr32(cb0 + 0x0C, gx);
  wr32(cb0 + 0x10, 1U);
  wr32(cb0 + 0x14, 1U);
  wr64(cb0 + 0x18, NV_GPU_SHARED_MEM_WINDOW);
  wr64(cb0 + 0x20, NV_GPU_LOCAL_MEM_WINDOW);
  wr64(cb0 + 0x28, (K->lmem_low > 0U) ? (uint64_t)K->lmem_low : NV_CBUF0_STACK_LIMIT);

  /* Parameter 0 at cbuf0[0x160] is always int64_t coax_items */
  out_pack->cbuf0 = cb0;
  out_pack->off = 0x160U;
  cp_i64(out_pack, items);
  *out_qmd_va = qmd_va;
  return 0;
}

static void gpu_commit_kernel(Q4SiliconCtx *ctx, uint64_t qmd_va) {
  uint32_t *pb = ctx->pb_cpu;
  uint32_t p = ctx->pb_pos;
  pb[p++] = nv_mthd(1, NVC7C0_INV_CACHES_NO_WFI, 1);
  pb[p++] = NVC7C0_INV_ALL_CACHES;
  pb[p++] = nv_mthd(1, NVC7C0_SEND_PCAS_A, 1);
  pb[p++] = (uint32_t)((qmd_va >> 8) & 0xFFFFFFFFULL);
  pb[p++] = nv_mthd(1, NVC7C0_SEND_PCAS2_B, 1);
  pb[p++] = NVC7C0_PCAS_PREFETCH_SCHED;
  pb[p++] = nv_mthd(1, NVC7C0_WAIT_FOR_IDLE, 1);
  pb[p++] = 0U;
  ctx->pb_pos = p;
  ctx->kernels_launched += 1ULL;
}

/* ---- VRAM Bump Allocator ---- */

static uint64_t vram_alloc(Q4SiliconCtx *ctx, uint64_t nbytes, uint64_t align) {
  if (align < 256ULL) align = 256ULL;
  uint64_t cur = (ctx->vram_cursor + (align - 1ULL)) & ~(align - 1ULL);
  if (cur + nbytes > ctx->vram_usable_bytes) return 0;
  ctx->vram_cursor = cur + nbytes;
  return ctx->vram_va_base + cur;
}

/* ---- Exact GGML Type Traits & Host-Side F32 Dequantizer (for 1D Norms & Layer-1 PLE) ---- */

enum {
  GGML_F32     = 0,
  GGML_F16     = 1,
  GGML_Q4_0    = 2,
  GGML_Q4_1    = 3,
  GGML_Q5_0    = 6,
  GGML_Q5_1    = 7,
  GGML_Q8_0    = 8,
  GGML_Q2_K    = 10,
  GGML_Q3_K    = 11,
  GGML_Q4_K    = 12,
  GGML_Q5_K    = 13,
  GGML_Q6_K    = 14,
  GGML_IQ2_XXS = 16,
  GGML_IQ2_XS  = 17,
  GGML_IQ3_XXS = 18,
  GGML_IQ4_NL  = 20,
  GGML_IQ3_S   = 21,
  GGML_IQ2_S   = 22,
  GGML_IQ4_XS  = 23,
  GGML_BF16    = 30
};

static int ggml_block_elems(uint32_t t) {
  switch (t) {
    case GGML_F32: case GGML_F16: case GGML_BF16: return 1;
    case GGML_Q4_0: case GGML_Q4_1: case GGML_Q5_0: case GGML_Q5_1:
    case GGML_Q8_0: case GGML_IQ4_NL: return 32;
    case GGML_Q2_K: case GGML_Q3_K: case GGML_Q4_K: case GGML_Q5_K: case GGML_Q6_K:
    case GGML_IQ2_XXS: case GGML_IQ2_XS: case GGML_IQ3_XXS:
    case GGML_IQ3_S: case GGML_IQ2_S: case GGML_IQ4_XS: return 256;
    default: return 0;
  }
}

static int ggml_block_bytes(uint32_t t) {
  switch (t) {
    case GGML_F32: return 4;
    case GGML_F16: case GGML_BF16: return 2;
    case GGML_Q4_0: case GGML_IQ4_NL: return 18;
    case GGML_Q4_1: return 20;
    case GGML_Q5_0: return 22;
    case GGML_Q5_1: return 24;
    case GGML_Q8_0: return 34;
    case GGML_Q2_K: return 84;
    case GGML_Q3_K: return 110;
    case GGML_Q4_K: return 144;
    case GGML_Q5_K: return 176;
    case GGML_Q6_K: return 210;
    case GGML_IQ2_XXS: return 66;
    case GGML_IQ2_XS: return 74;
    case GGML_IQ3_XXS: return 98;
    case GGML_IQ3_S: return 110;
    case GGML_IQ2_S: return 82;
    case GGML_IQ4_XS: return 136;
    default: return 0;
  }
}

static uint64_t ggml_row_bytes(uint32_t t, uint64_t ne0) {
  int be = ggml_block_elems(t);
  int bb = ggml_block_bytes(t);
  if (be <= 0 || bb <= 0 || ne0 == 0 || (ne0 % (uint64_t)be) != 0) return 0;
  return (ne0 / (uint64_t)be) * (uint64_t)bb;
}

static inline float fp16_to_f32(uint16_t h) {
  uint32_t s = ((uint32_t)(h >> 15)) << 31;
  uint32_t e = (h >> 10) & 0x1FU;
  uint32_t m = h & 0x3FFU;
  if (e == 0U) {
    if (m == 0U) return u32_to_f32(s);
    float v = (float)m * (1.0f / 16777216.0f);
    return s ? -v : v;
  }
  if (e == 31U) {
    return u32_to_f32(s | 0x7F800000U | (m << 13));
  }
  return u32_to_f32(s | ((e + 112U) << 23) | (m << 13));
}

static inline float bf16_to_f32(uint16_t b) {
  return u32_to_f32((uint32_t)b << 16);
}

static int dequant_row_f32(uint32_t t, const uint8_t *src, float *dst, int64_t n) {
  int be = ggml_block_elems(t);
  if (be <= 0 || (n % be) != 0) return 1;
  int64_t nb = n / be;
  switch (t) {
    case GGML_F32:
      for (int64_t i = 0; i < n; i++) dst[i] = u32_to_f32(rd32(src + i * 4));
      return 0;
    case GGML_F16:
      for (int64_t i = 0; i < n; i++) dst[i] = fp16_to_f32(rd16(src + i * 2));
      return 0;
    case GGML_BF16:
      for (int64_t i = 0; i < n; i++) dst[i] = bf16_to_f32(rd16(src + i * 2));
      return 0;
    case GGML_Q8_0:
      for (int64_t i = 0; i < nb; i++) {
        const uint8_t *b = src + i * 34;
        float d = fp16_to_f32(rd16(b));
        float *y = dst + i * 32;
        for (int j = 0; j < 32; j++) y[j] = d * (float)(int8_t)b[2 + j];
      }
      return 0;
    case GGML_IQ4_NL:
      for (int64_t i = 0; i < nb; i++) {
        const uint8_t *b = src + i * 18;
        float d = fp16_to_f32(rd16(b));
        float *y = dst + i * 32;
        for (int j = 0; j < 16; j++) {
          y[j]      = d * (float)g_kvalues_iq4nl[b[2 + j] & 0x0FU];
          y[j + 16] = d * (float)g_kvalues_iq4nl[b[2 + j] >> 4];
        }
      }
      return 0;
    case GGML_IQ4_XS:
      for (int64_t i = 0; i < nb; i++) {
        const uint8_t *b = src + i * 136;
        float d = fp16_to_f32(rd16(b));
        uint16_t sh = rd16(b + 2);
        const uint8_t *sl = b + 4;
        const uint8_t *qs = b + 8;
        float *y = dst + i * 256;
        for (int ib = 0; ib < 8; ib++) {
          int ls = (int)(((sl[ib >> 1] >> (4 * (ib & 1))) & 0x0FU) | (((sh >> (2 * ib)) & 3U) << 4));
          float dl = d * (float)(ls - 32);
          for (int j = 0; j < 16; j++) {
            y[j]      = dl * (float)g_kvalues_iq4nl[qs[j] & 0x0FU];
            y[j + 16] = dl * (float)g_kvalues_iq4nl[qs[j] >> 4];
          }
          y += 32;
          qs += 16;
        }
      }
      return 0;
    default:
      return 1;
  }
}

/* ---- Freestanding Exact Qwen4 BPE Tokenizer (from GGUF KV in RAM) ---- */

#define Q4T_VOCAB_SIZE       248320U
#define Q4T_NUM_BASE_TOKENS  248044U
#define Q4T_FIRST_RESERVED   248077U
#define Q4T_BPE_CAP          524288U
#define Q4T_SPEC_CAP         1024U

static inline uint64_t tok_fnv1a(const uint8_t *b, size_t n) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < n; i++) { h ^= (uint64_t)b[i]; h *= 1099511628211ULL; }
  return h;
}

static void tok_tab_insert(Q4SHashSlot *tab, uint32_t mask, const uint8_t *arena,
                           const uint32_t *offs, const uint16_t *lens, int32_t id) {
  const uint8_t *b = arena + offs[id];
  size_t len = lens[id];
  uint64_t h = tok_fnv1a(b, len);
  uint32_t s = (uint32_t)h & mask;
  while (tab[s].id >= 0) {
    int32_t cur = tab[s].id;
    if (tab[s].hash == h && lens[cur] == len && s_memeq(arena + offs[cur], b, len)) return;
    s = (s + 1U) & mask;
  }
  tab[s].hash = h;
  tab[s].id = id;
}

static int32_t tok_tab_lookup(const Q4SHashSlot *tab, uint32_t mask, const uint8_t *arena,
                              const uint32_t *offs, const uint16_t *lens,
                              const uint8_t *b, size_t len) {
  uint64_t h = tok_fnv1a(b, len);
  uint32_t s = (uint32_t)h & mask;
  for (;;) {
    int32_t id = tab[s].id;
    if (id < 0) return -1;
    if (tab[s].hash == h && lens[id] == len && s_memeq(arena + offs[id], b, len)) return id;
    s = (s + 1U) & mask;
  }
}

static void tok_init_gpt2_dec(int16_t dec[0x144]) {
  for (int i = 0; i < 0x144; i++) dec[i] = -1;
  int n = 0;
  for (int b = 0; b < 256; b++) {
    if ((b >= 0x21 && b <= 0x7E) || (b >= 0xA1 && b <= 0xAC) || (b >= 0xAE && b <= 0xFF)) {
      dec[b] = (int16_t)b;
    } else {
      dec[0x100 + n] = (int16_t)b;
      n++;
    }
  }
}

static int tok_decode_gpt2(const uint8_t *src, size_t slen, const int16_t dec[0x144],
                           uint8_t *dst, size_t dcap, size_t *out_len) {
  size_t si = 0, di = 0;
  while (si < slen) {
    uint8_t b0 = src[si];
    uint32_t cp = 0;
    if (b0 < 0x80U) { cp = b0; si += 1; }
    else if ((b0 & 0xE0U) == 0xC0U && si + 1 < slen && (src[si + 1] & 0xC0U) == 0x80U) {
      cp = ((uint32_t)(b0 & 0x1FU) << 6) | (uint32_t)(src[si + 1] & 0x3FU);
      si += 2;
    } else return -1;
    if (cp >= 0x144U || dec[cp] < 0 || di >= dcap) return -1;
    dst[di++] = (uint8_t)dec[cp];
  }
  *out_len = di;
  return 0;
}

static int tok_ucats_lookup(uint32_t cp) {
  uint32_t lo = 0;
  uint32_t hi = (uint32_t)(sizeof(k_qwen4_ucats) / sizeof(k_qwen4_ucats[0]));
  while (lo + 1U < hi) {
    uint32_t mid = (lo + hi) >> 1;
    uint32_t start = k_qwen4_ucats[mid] & 0x1FFFFFU;
    if (cp >= start) lo = mid; else hi = mid;
  }
  return (int)(k_qwen4_ucats[lo] >> 21);
}

static size_t tok_decode_cp(const uint8_t *s, size_t n, size_t pos, uint32_t *out_cp, int *out_cat) {
  uint8_t b0 = s[pos];
  if (b0 < 0x80U) {
    *out_cp = b0;
    if (b0 == '\n' || b0 == '\r') *out_cat = QWEN4_CAT_CRLF;
    else if (b0 == ' ' || (b0 >= 0x09U && b0 <= 0x0CU)) *out_cat = QWEN4_CAT_WS;
    else if ((b0 >= 'A' && b0 <= 'Z') || (b0 >= 'a' && b0 <= 'z')) *out_cat = QWEN4_CAT_LM;
    else if (b0 >= '0' && b0 <= '9') *out_cat = QWEN4_CAT_N;
    else *out_cat = QWEN4_CAT_OTHER;
    return 1;
  }
  if (b0 >= 0xC2U && b0 <= 0xDFU && pos + 1 < n && (s[pos + 1] & 0xC0U) == 0x80U) {
    uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6) | (uint32_t)(s[pos + 1] & 0x3FU);
    *out_cp = cp; *out_cat = tok_ucats_lookup(cp); return 2;
  }
  if (b0 >= 0xE0U && b0 <= 0xEFU && pos + 2 < n) {
    uint8_t b1 = s[pos + 1], b2 = s[pos + 2];
    int ok1 = (b0 == 0xE0U) ? (b1 >= 0xA0U && b1 <= 0xBFU)
            : (b0 == 0xEDU) ? (b1 >= 0x80U && b1 <= 0x9FU) : ((b1 & 0xC0U) == 0x80U);
    if (ok1 && (b2 & 0xC0U) == 0x80U) {
      uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12) | ((uint32_t)(b1 & 0x3FU) << 6) | (uint32_t)(b2 & 0x3FU);
      *out_cp = cp; *out_cat = tok_ucats_lookup(cp); return 3;
    }
  }
  if (b0 >= 0xF0U && b0 <= 0xF4U && pos + 3 < n) {
    uint8_t b1 = s[pos + 1], b2 = s[pos + 2], b3 = s[pos + 3];
    int ok1 = (b0 == 0xF0U) ? (b1 >= 0x90U && b1 <= 0xBFU)
            : (b0 == 0xF4U) ? (b1 >= 0x80U && b1 <= 0x8FU) : ((b1 & 0xC0U) == 0x80U);
    if (ok1 && (b2 & 0xC0U) == 0x80U && (b3 & 0xC0U) == 0x80U) {
      uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18) | ((uint32_t)(b1 & 0x3FU) << 12)
                  | ((uint32_t)(b2 & 0x3FU) << 6) | (uint32_t)(b3 & 0x3FU);
      *out_cp = cp; *out_cat = tok_ucats_lookup(cp); return 4;
    }
  }
  *out_cp = 0xDC00U | (uint32_t)b0;
  *out_cat = QWEN4_CAT_OTHER;
  return 1;
}

static size_t tok_next_piece(const uint8_t *s, size_t n, size_t pos) {
  uint32_t cp0 = 0; int cat0 = 0;
  size_t len0 = tok_decode_cp(s, n, pos, &cp0, &cat0);
  if (cp0 == '\'' && pos + len0 < n) {
    uint32_t cp1 = 0; int cat1 = 0;
    size_t len1 = tok_decode_cp(s, n, pos + len0, &cp1, &cat1);
    if (cp1=='s'||cp1=='S'||cp1==0x017FU||cp1=='t'||cp1=='T'||cp1=='m'||cp1=='M'||cp1=='d'||cp1=='D')
      return pos + len0 + len1;
    if ((cp1=='r'||cp1=='R'||cp1=='v'||cp1=='V') && pos + len0 + len1 < n) {
      uint32_t cp2 = 0; int cat2 = 0;
      size_t len2 = tok_decode_cp(s, n, pos + len0 + len1, &cp2, &cat2);
      if (cp2 == 'e' || cp2 == 'E') return pos + len0 + len1 + len2;
    } else if ((cp1=='l'||cp1=='L') && pos + len0 + len1 < n) {
      uint32_t cp2 = 0; int cat2 = 0;
      size_t len2 = tok_decode_cp(s, n, pos + len0 + len1, &cp2, &cat2);
      if (cp2 == 'l' || cp2 == 'L') return pos + len0 + len1 + len2;
    }
  }
  if (cat0 == QWEN4_CAT_LM) {
    size_t cur = pos + len0;
    while (cur < n) {
      uint32_t cp = 0; int cat = 0; size_t l = tok_decode_cp(s, n, cur, &cp, &cat);
      if (cat != QWEN4_CAT_LM) break; cur += l;
    }
    return cur;
  }
  if ((cat0 == QWEN4_CAT_OTHER || cat0 == QWEN4_CAT_WS) && pos + len0 < n) {
    uint32_t cp1 = 0; int cat1 = 0;
    size_t len1 = tok_decode_cp(s, n, pos + len0, &cp1, &cat1);
    if (cat1 == QWEN4_CAT_LM) {
      size_t cur = pos + len0 + len1;
      while (cur < n) {
        uint32_t cp = 0; int cat = 0; size_t l = tok_decode_cp(s, n, cur, &cp, &cat);
        if (cat != QWEN4_CAT_LM) break; cur += l;
      }
      return cur;
    }
  }
  if (cat0 == QWEN4_CAT_N) return pos + len0;
  if (cat0 == QWEN4_CAT_OTHER) {
    size_t cur = pos + len0;
    while (cur < n) {
      uint32_t cp = 0; int cat = 0; size_t l = tok_decode_cp(s, n, cur, &cp, &cat);
      if (cat != QWEN4_CAT_OTHER) break; cur += l;
    }
    while (cur < n) {
      uint32_t cp = 0; int cat = 0; size_t l = tok_decode_cp(s, n, cur, &cp, &cat);
      if (cat != QWEN4_CAT_CRLF) break; cur += l;
    }
    return cur;
  }
  if (cp0 == ' ' && pos + len0 < n) {
    uint32_t cp1 = 0; int cat1 = 0;
    size_t len1 = tok_decode_cp(s, n, pos + len0, &cp1, &cat1);
    if (cat1 == QWEN4_CAT_OTHER) {
      size_t cur = pos + len0 + len1;
      while (cur < n) {
        uint32_t cp = 0; int cat = 0; size_t l = tok_decode_cp(s, n, cur, &cp, &cat);
        if (cat != QWEN4_CAT_OTHER) break; cur += l;
      }
      while (cur < n) {
        uint32_t cp = 0; int cat = 0; size_t l = tok_decode_cp(s, n, cur, &cp, &cat);
        if (cat != QWEN4_CAT_CRLF) break; cur += l;
      }
      return cur;
    }
  }
  size_t last_crlf = (cat0 == QWEN4_CAT_CRLF) ? (pos + len0) : 0;
  size_t prev_ws = 0;
  size_t cur = pos + len0;
  while (cur < n) {
    uint32_t cp = 0; int cat = 0; size_t l = tok_decode_cp(s, n, cur, &cp, &cat);
    if (cat != QWEN4_CAT_WS && cat != QWEN4_CAT_CRLF) break;
    prev_ws = cur; cur += l;
    if (cat == QWEN4_CAT_CRLF) last_crlf = cur;
  }
  if (last_crlf > 0) return last_crlf;
  if (cur == n) return cur;
  if (prev_ws > pos) return prev_ws;
  return cur;
}

typedef struct { int32_t rank; int32_t pos; } TokHeapNode;

static inline int th_less(TokHeapNode a, TokHeapNode b) {
  return (a.rank < b.rank) || (a.rank == b.rank && a.pos < b.pos);
}

static void th_push(TokHeapNode *h, size_t *sz, int32_t rank, int32_t pos) {
  size_t i = (*sz)++;
  TokHeapNode nd = { rank, pos };
  while (i > 0) {
    size_t p = (i - 1U) >> 1;
    if (!th_less(nd, h[p])) break;
    h[i] = h[p]; i = p;
  }
  h[i] = nd;
}

static TokHeapNode th_pop(TokHeapNode *h, size_t *sz) {
  TokHeapNode top = h[0];
  size_t n = --(*sz);
  if (n > 0) {
    TokHeapNode last = h[n];
    size_t i = 0;
    for (;;) {
      size_t l = (i << 1) + 1U, r = l + 1U;
      if (l >= n) break;
      size_t best = (r < n && th_less(h[r], h[l])) ? r : l;
      if (!th_less(h[best], last)) break;
      h[i] = h[best]; i = best;
    }
    h[i] = last;
  }
  return top;
}

static int32_t tok_bpe_lookup(const Q4STokenizer *t, const uint8_t *b, size_t n) {
  if (n == 0 || n > t->max_tok_bytes) return -1;
  return tok_tab_lookup(t->bpe_tab, Q4T_BPE_CAP - 1U, t->arena, t->tok_off, t->tok_len, b, n);
}

static int32_t tok_spec_lookup(const Q4STokenizer *t, const uint8_t *b, size_t n) {
  if (n == 0 || n > t->max_special_bytes) return -1;
  return tok_tab_lookup(t->spec_tab, Q4T_SPEC_CAP - 1U, t->arena, t->tok_off, t->tok_len, b, n);
}

static int32_t tok_span_rank(const Q4STokenizer *t, const uint8_t *piece, int32_t L, const int32_t *nxt, int32_t left) {
  int32_t right = nxt[left];
  if (right >= L) return 0x7FFFFFFF;
  int32_t end = nxt[right];
  int32_t id = tok_bpe_lookup(t, piece + left, (size_t)(end - left));
  return (id >= 0) ? id : 0x7FFFFFFF;
}

static void tok_encode_piece(const Q4STokenizer *t, const uint8_t *piece, size_t len,
                             int32_t *out, int max_out, int *io_n) {
  if (len == 0) return;
  int32_t whole = tok_bpe_lookup(t, piece, len);
  if (whole >= 0) {
    if (*io_n < max_out) out[*io_n] = whole;
    (*io_n)++;
    return;
  }
  /* Cap single BPE piece cleanly at 512 bytes (chunk longer spans safely without heap). */
  if (len > 512U) {
    for (size_t off = 0; off < len; off += 256U) {
      size_t sub = (len - off > 256U) ? 256U : (len - off);
      tok_encode_piece(t, piece + off, sub, out, max_out, io_n);
    }
    return;
  }
  int32_t nxt[513], prv[513], rk[513];
  uint8_t dead[513];
  TokHeapNode heap[1536];
  int32_t L = (int32_t)len;
  for (int32_t i = 0; i < L; i++) { nxt[i] = i + 1; prv[i] = i - 1; dead[i] = 0; }
  nxt[L] = L;
  size_t hsz = 0;
  for (int32_t i = 0; i < L - 1; i++) {
    int32_t r = tok_span_rank(t, piece, L, nxt, i);
    rk[i] = r;
    if (r < 0x7FFFFFFF) th_push(heap, &hsz, r, i);
  }
  rk[L - 1] = 0x7FFFFFFF;
  while (hsz > 0) {
    TokHeapNode top = th_pop(heap, &hsz);
    int32_t left = top.pos;
    if (dead[left] || rk[left] != top.rank) continue;
    int32_t right = nxt[left];
    if (right >= L || dead[right]) continue;
    dead[right] = 1;
    int32_t after = nxt[right];
    nxt[left] = after;
    if (after < L) prv[after] = left;
    int32_t nr = tok_span_rank(t, piece, L, nxt, left);
    rk[left] = nr;
    if (nr < 0x7FFFFFFF) th_push(heap, &hsz, nr, left);
    int32_t p = prv[left];
    if (p >= 0) {
      int32_t pr = tok_span_rank(t, piece, L, nxt, p);
      rk[p] = pr;
      if (pr < 0x7FFFFFFF) th_push(heap, &hsz, pr, p);
    }
  }
  int32_t pos = 0;
  while (pos < L) {
    int32_t end = nxt[pos];
    int32_t id = tok_bpe_lookup(t, piece + pos, (size_t)(end - pos));
    if (*io_n < max_out) out[*io_n] = id;
    (*io_n)++;
    pos = end;
  }
}

static void tok_encode_ordinary(const Q4STokenizer *t, const uint8_t *s, size_t n,
                                int32_t *out, int max_out, int *io_n) {
  size_t pos = 0;
  while (pos < n) {
    size_t end = tok_next_piece(s, n, pos);
    tok_encode_piece(t, s + pos, end - pos, out, max_out, io_n);
    pos = end;
  }
}

int q4_silicon_tokenize(const Q4SiliconCtx *ctx, const char *text, size_t len,
                        int allow_special, int32_t *out_ids, int max_ids) {
  if (!ctx || !ctx->ready || !text || !out_ids || max_ids <= 0) return 0;
  const Q4STokenizer *t = &ctx->tok;
  const uint8_t *s = (const uint8_t *)text;
  int n = 0;
  if (!allow_special) {
    tok_encode_ordinary(t, s, len, out_ids, max_ids, &n);
    return (n > max_ids) ? max_ids : n;
  }
  size_t plain_from = 0, scan = 0;
  while (scan < len) {
    size_t j = scan;
    while (j < len && s[j] != '<') j++;
    if (j >= len) break;
    size_t limit = j + t->max_special_bytes;
    if (limit > len) limit = len;
    size_t k = j + 1U;
    int matched = 0;
    while (k < limit) {
      if (s[k] == '<') { scan = k; matched = -1; break; }
      if (s[k] == '>') {
        int32_t sp_id = tok_spec_lookup(t, s + j, k - j + 1U);
        if (sp_id >= 0) {
          if (j > plain_from) tok_encode_ordinary(t, s + plain_from, j - plain_from, out_ids, max_ids, &n);
          if (n < max_ids) out_ids[n] = sp_id;
          n++;
          plain_from = k + 1U;
          scan = k + 1U;
          matched = 1;
        }
        break;
      }
      k++;
    }
    if (matched == 0) scan = j + 1U;
  }
  if (plain_from < len) tok_encode_ordinary(t, s + plain_from, len - plain_from, out_ids, max_ids, &n);
  return (n > max_ids) ? max_ids : n;
}

int q4_silicon_decode_token(const Q4SiliconCtx *ctx, int32_t id, char *out_buf, int cap) {
  if (!ctx || !ctx->ready || id < 0 || (uint32_t)id >= ctx->tok.vocab_size || !out_buf || cap <= 0) return 0;
  uint16_t l = ctx->tok.tok_len[id];
  int cp = ((int)l < cap - 1) ? (int)l : (cap - 1);
  s_copy(out_buf, ctx->tok.arena + ctx->tok.tok_off[id], (size_t)cp);
  out_buf[cp] = '\0';
  return cp;
}

/* ---- GGUF v3 Binary Cursor & Multi-Shard Parser ---- */

typedef struct { const uint8_t *base; uint64_t size; uint64_t pos; } GCur;

static int gc_u32(GCur *c, uint32_t *v) {
  if (c->size - c->pos < 4) return 1;
  *v = rd32(c->base + c->pos); c->pos += 4; return 0;
}
static int gc_u64(GCur *c, uint64_t *v) {
  if (c->size - c->pos < 8) return 1;
  *v = rd64(c->base + c->pos); c->pos += 8; return 0;
}
static int gc_str(GCur *c, const char **p, uint64_t *l) {
  if (gc_u64(c, l)) return 1;
  if (*l > c->size - c->pos) return 1;
  *p = (const char *)(c->base + c->pos);
  c->pos += *l;
  return 0;
}
static uint64_t gc_scalar_sz(uint32_t vt) {
  switch (vt) {
    case 0: case 1: case 7: return 1;
    case 2: case 3: return 2;
    case 4: case 5: case 6: return 4;
    case 10: case 11: case 12: return 8;
    default: return 0;
  }
}
static int gc_skip(GCur *c, uint32_t vt, int depth) {
  if (depth > 4) return 1;
  uint64_t sz = gc_scalar_sz(vt);
  if (sz > 0) { if (c->size - c->pos < sz) return 1; c->pos += sz; return 0; }
  if (vt == 8) { const char *p; uint64_t l; return gc_str(c, &p, &l); }
  if (vt == 9) {
    uint32_t et = 0; uint64_t n = 0;
    if (gc_u32(c, &et) || gc_u64(c, &n)) return 1;
    uint64_t esz = gc_scalar_sz(et);
    if (esz > 0) {
      if (n > (c->size - c->pos) / esz) return 1;
      c->pos += n * esz; return 0;
    }
    for (uint64_t i = 0; i < n; i++) if (gc_skip(c, et, depth + 1)) return 1;
    return 0;
  }
  return 1;
}
static int gc_i64(GCur *c, uint32_t vt, int64_t *out) {
  if (c->size - c->pos < gc_scalar_sz(vt)) return 1;
  const uint8_t *p = c->base + c->pos;
  switch (vt) {
    case 0: *out = (int64_t)p[0]; c->pos += 1; return 0;
    case 1: *out = (int64_t)(int8_t)p[0]; c->pos += 1; return 0;
    case 2: *out = (int64_t)rd16(p); c->pos += 2; return 0;
    case 3: *out = (int64_t)(int16_t)rd16(p); c->pos += 2; return 0;
    case 4: *out = (int64_t)rd32(p); c->pos += 4; return 0;
    case 5: *out = (int64_t)(int32_t)rd32(p); c->pos += 4; return 0;
    case 7: *out = (int64_t)(p[0] != 0); c->pos += 1; return 0;
    case 10: *out = (int64_t)rd64(p); c->pos += 8; return 0;
    case 11: *out = (int64_t)rd64(p); c->pos += 8; return 0;
    default: return 1;
  }
}
static int gc_f32(GCur *c, uint32_t vt, float *out) {
  if (vt == 6) {
    uint32_t u = 0; if (gc_u32(c, &u)) return 1;
    *out = u32_to_f32(u); return 0;
  }
  if (vt == 12) {
    uint64_t u = 0; if (gc_u64(c, &u)) return 1;
    union { uint64_t u; double d; } x; x.u = u;
    *out = (float)x.d; return 0;
  }
  return 1;
}

typedef struct {
  char     name[64];
  uint32_t ndims;
  uint64_t dims[4];
  uint32_t qtype;
  uint64_t rel_off;
  uint64_t nbytes;
} RawTensorInfo;

static int parse_blk_idx(const char *s, int *out_il, const char **out_rest) {
  int v = 0, digs = 0;
  while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; digs++; }
  if (digs == 0 || *s != '.') return 1;
  *out_il = v;
  *out_rest = s + 1;
  return 0;
}

static void bind_raw_tensor(Q4STensor *dst, const RawTensorInfo *rt, const uint8_t *data_base, uint64_t data_gpu_va) {
  s_zero(dst, sizeof(*dst));
  dst->present = 1;
  dst->host_ptr = data_base + rt->rel_off;
  dst->host_gpu_va = (data_gpu_va != 0) ? (data_gpu_va + rt->rel_off) : 0;
  dst->nbytes = rt->nbytes;
  dst->u16_count = (int64_t)(rt->nbytes / 2ULL);
  dst->qtype = rt->qtype;
  dst->cols = (int64_t)rt->dims[0];
  dst->rows = (rt->ndims >= 2) ? (int64_t)rt->dims[1] : 1;
  dst->depth = (rt->ndims >= 3) ? (int64_t)rt->dims[2] : 1;
  dst->row_bytes = (int64_t)ggml_row_bytes(rt->qtype, rt->dims[0]);
}

static int parse_gguf_shards_and_tok(Q4SiliconCtx *ctx) {
  GCur c = { ctx->shard0_cpu, ctx->shard0_size, 0 };
  if (c.size < 24 || !s_memeq(c.base, "GGUF", 4)) return 101;
  c.pos = 4;
  uint32_t ver = 0; uint64_t n_tens = 0, n_kv = 0;
  if (gc_u32(&c, &ver) || gc_u64(&c, &n_tens) || gc_u64(&c, &n_kv) || ver < 2 || ver > 3) return 102;

  /* Defaults matching Qwen4-35B-A3B */
  uint64_t alignment = 32;
  ctx->n_layer = 40;
  ctx->n_vocab = Q4T_VOCAB_SIZE;
  ctx->n_embd = 2048;
  ctx->n_head = 16;
  ctx->n_head_kv = 2;
  ctx->key_length = 256;
  ctx->value_length = 256;
  ctx->rope_dim = 64;
  ctx->rope_s1 = 11;
  ctx->rope_s2 = 10;
  ctx->rope_freq_base = 10000000.0f;
  ctx->rms_eps = 1e-6f;
  ctx->n_expert = 256;
  ctx->n_expert_used = 8;
  ctx->n_ff_exp = 512;
  ctx->n_ff_shexp = 512;
  ctx->expert_weights_scale = 1.0f;
  ctx->ssm_conv_kernel = 4;
  ctx->ssm_state_size = 128;
  ctx->ssm_group_count = 16;
  ctx->ssm_dt_rank = 32;
  ctx->hc_count = 4;
  ctx->hc_lowrank = 256;
  ctx->indexer_head_count = 4;
  ctx->indexer_key_length = 128;
  ctx->indexer_top_k = 2048;
  ctx->ple_layer = 1;
  ctx->ple_ngram_size = 3;
  ctx->ple_heads_per_ngram = 8;
  ctx->ple_head_dim = 128;
  ctx->ple_eos_token_id = 248044;
  ctx->ple_image_token_id = 248056;
  ctx->ple_embd_scale = 1.0f;

  int64_t nextn_layers = 0;
  uint64_t tokens_pos = 0, tokens_cnt = 0;
  uint64_t ttype_pos = 0, ttype_cnt = 0;
  int32_t eos_id = 248046, pad_id = 248044;

  for (uint64_t i = 0; i < n_kv; i++) {
    const char *k = NULL; uint64_t kl = 0; uint32_t vt = 0;
    if (gc_str(&c, &k, &kl) || gc_u32(&c, &vt)) return 103;
    int64_t iv = 0; float fv = 0.0f;

    if (s_streq_n(k, kl, "general.alignment")) {
      if (gc_i64(&c, vt, &iv)) return 104;
      if (iv > 0) alignment = (uint64_t)iv;
    } else if (s_streq_n(k, kl, "qwen4exp.block_count")) {
      if (gc_i64(&c, vt, &iv)) return 104;
      ctx->n_layer = iv;
    } else if (s_streq_n(k, kl, "qwen4exp.nextn_predict_layers")) {
      if (gc_i64(&c, vt, &iv)) return 104;
      nextn_layers = iv;
    } else if (s_streq_n(k, kl, "qwen4exp.embedding_length")) {
      if (gc_i64(&c, vt, &ctx->n_embd)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.head_count")) {
      if (gc_i64(&c, vt, &ctx->n_head)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.head_count_kv")) {
      if (gc_i64(&c, vt, &ctx->n_head_kv)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.key_length")) {
      if (gc_i64(&c, vt, &ctx->key_length)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.value_length")) {
      if (gc_i64(&c, vt, &ctx->value_length)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.rope.dimension_count")) {
      if (gc_i64(&c, vt, &ctx->rope_dim)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.rope.freq_base")) {
      if (gc_f32(&c, vt, &ctx->rope_freq_base)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.layer_norm_rms_epsilon")) {
      if (gc_f32(&c, vt, &ctx->rms_eps)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.expert_count")) {
      if (gc_i64(&c, vt, &ctx->n_expert)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.expert_used_count")) {
      if (gc_i64(&c, vt, &ctx->n_expert_used)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.expert_feed_forward_length")) {
      if (gc_i64(&c, vt, &ctx->n_ff_exp)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.expert_shared_feed_forward_length")) {
      if (gc_i64(&c, vt, &ctx->n_ff_shexp)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.expert_weights_scale")) {
      if (gc_f32(&c, vt, &ctx->expert_weights_scale)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.ssm.conv_kernel")) {
      if (gc_i64(&c, vt, &ctx->ssm_conv_kernel)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.ssm.state_size")) {
      if (gc_i64(&c, vt, &ctx->ssm_state_size)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.ssm.group_count")) {
      if (gc_i64(&c, vt, &ctx->ssm_group_count)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.ssm.time_step_rank")) {
      if (gc_i64(&c, vt, &ctx->ssm_dt_rank)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.hyper_connection.count")) {
      if (gc_i64(&c, vt, &ctx->hc_count)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.hyper_connection.low_rank")) {
      if (gc_i64(&c, vt, &ctx->hc_lowrank)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.indexer.head_count")) {
      if (gc_i64(&c, vt, &ctx->indexer_head_count)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.indexer.key_length")) {
      if (gc_i64(&c, vt, &ctx->indexer_key_length)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.attention.indexer.top_k")) {
      if (gc_i64(&c, vt, &ctx->indexer_top_k)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.ple.ngram_size")) {
      if (gc_i64(&c, vt, &ctx->ple_ngram_size)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.ple.heads_per_ngram")) {
      if (gc_i64(&c, vt, &ctx->ple_heads_per_ngram)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.embedding_length_per_layer_input") ||
               s_streq_n(k, kl, "qwen4exp.embedding_length_per_layer")) {
      if (gc_i64(&c, vt, &ctx->ple_head_dim)) return 104;
    } else if (s_streq_n(k, kl, "qwen4exp.ple.eos_token_id")) {
      if (gc_i64(&c, vt, &iv)) return 104; ctx->ple_eos_token_id = (int32_t)iv;
    } else if (s_streq_n(k, kl, "qwen4exp.ple.image_token_id")) {
      if (gc_i64(&c, vt, &iv)) return 104; ctx->ple_image_token_id = (int32_t)iv;
    } else if (s_streq_n(k, kl, "qwen4exp.rope.dimension_sections") && vt == 9) {
      uint32_t et = 0; uint64_t n = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &n)) return 104;
      for (uint64_t j = 0; j < n; j++) {
        if (gc_i64(&c, et, &iv)) return 104;
        if (j == 1) ctx->rope_s1 = iv;
        if (j == 2) ctx->rope_s2 = iv;
      }
    } else if (s_streq_n(k, kl, "qwen4exp.attention.recurrent_layers") && vt == 9) {
      uint32_t et = 0; uint64_t n = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &n)) return 104;
      for (uint64_t j = 0; j < n; j++) {
        if (gc_i64(&c, et, &iv)) return 104;
        if (j < Q4S_MAX_LAYERS) ctx->layers[j].is_recurrent = (iv != 0) ? 1 : 0;
      }
    } else if (s_streq_n(k, kl, "qwen4exp.attention.compress_ratios") && vt == 9) {
      uint32_t et = 0; uint64_t n = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &n)) return 104;
      for (uint64_t j = 0; j < n; j++) {
        if (gc_i64(&c, et, &iv)) return 104;
        if (j < Q4S_MAX_LAYERS) ctx->layers[j].compress_ratio = (int32_t)iv;
      }
    } else if (s_streq_n(k, kl, "qwen4exp.ple.layers") && vt == 9) {
      uint32_t et = 0; uint64_t n = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &n)) return 104;
      for (uint64_t j = 0; j < n; j++) {
        if (gc_i64(&c, et, &iv)) return 104;
        if (j == 0) ctx->ple_layer = iv;
      }
    } else if (s_streq_n(k, kl, "qwen4exp.ple.layer_multipliers") && vt == 9) {
      uint32_t et = 0; uint64_t n = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &n)) return 104;
      for (uint64_t j = 0; j < n; j++) {
        if (gc_i64(&c, et, &iv)) return 104;
        if (j < Q4S_MAX_PLE_NGRAM) ctx->ple_multipliers[j] = (uint64_t)iv;
      }
    } else if (s_streq_n(k, kl, "qwen4exp.ple.head_offsets") && vt == 9) {
      uint32_t et = 0; uint64_t n = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &n)) return 104;
      ctx->ple_n_heads = (int64_t)n;
      for (uint64_t j = 0; j < n; j++) {
        if (gc_i64(&c, et, &iv)) return 104;
        if (j < Q4S_MAX_PLE_HEADS) ctx->ple_head_offsets[j] = (uint64_t)iv;
      }
    } else if (s_streq_n(k, kl, "qwen4exp.ple.head_vocab_sizes") && vt == 9) {
      uint32_t et = 0; uint64_t n = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &n)) return 104;
      for (uint64_t j = 0; j < n; j++) {
        if (gc_i64(&c, et, &iv)) return 104;
        if (j < Q4S_MAX_PLE_HEADS) ctx->ple_head_vocab_sizes[j] = (uint64_t)iv;
      }
    } else if (s_streq_n(k, kl, "tokenizer.ggml.tokens") && vt == 9) {
      uint32_t et = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &tokens_cnt) || et != 8) return 105;
      tokens_pos = c.pos;
      for (uint64_t j = 0; j < tokens_cnt; j++) {
        const char *sp; uint64_t sl;
        if (gc_str(&c, &sp, &sl)) return 105;
      }
    } else if (s_streq_n(k, kl, "tokenizer.ggml.token_type") && vt == 9) {
      uint32_t et = 0;
      if (gc_u32(&c, &et) || gc_u64(&c, &ttype_cnt) || (et != 4 && et != 5)) return 105;
      ttype_pos = c.pos;
      if (ttype_cnt > (c.size - c.pos) / 4ULL) return 105;
      c.pos += ttype_cnt * 4ULL;
    } else if (s_streq_n(k, kl, "tokenizer.ggml.eos_token_id")) {
      if (gc_i64(&c, vt, &iv)) return 105; eos_id = (int32_t)iv;
    } else if (s_streq_n(k, kl, "tokenizer.ggml.padding_token_id")) {
      if (gc_i64(&c, vt, &iv)) return 105; pad_id = (int32_t)iv;
    } else {
      (void)fv;
      if (gc_skip(&c, vt, 0)) return 106;
    }
  }

  /* Subtract optional NextN MTP layer (blk.40) to get 40 trunk layers! */
  if (nextn_layers > 0 && ctx->n_layer > nextn_layers) {
    ctx->n_layer -= nextn_layers;
  }
  ctx->hc_dim = ctx->n_embd * ctx->hc_count;
  if (ctx->ple_layer >= 0 && ctx->ple_layer < ctx->n_layer) {
    ctx->layers[ctx->ple_layer].is_ple = 1;
  }
  ctx->n_recr_trunk = 0;
  ctx->n_attn_trunk = 0;
  for (int il = 0; il < (int)ctx->n_layer; il++) {
    if (ctx->layers[il].is_recurrent) {
      ctx->layers[il].recr_slot = ctx->n_recr_trunk++;
      ctx->layers[il].attn_slot = -1;
    } else {
      ctx->layers[il].recr_slot = -1;
      ctx->layers[il].attn_slot = ctx->n_attn_trunk++;
    }
  }

  /* Build freestanding BPE tokenizer directly from tokens_pos in Shard 0! */
  if (tokens_pos == 0 || tokens_cnt != Q4T_VOCAB_SIZE) return 107;
  Q4STokenizer *tok = &ctx->tok;
  tok->vocab_size = Q4T_VOCAB_SIZE;
  tok->eos_id = eos_id;
  tok->pad_id = pad_id;
  tok->arena = (uint8_t *)work_alloc(ctx, 6U << 20, 64); /* 6 MiB token byte arena */
  tok->tok_off = (uint32_t *)work_alloc(ctx, Q4T_VOCAB_SIZE * sizeof(uint32_t), 64);
  tok->tok_len = (uint16_t *)work_alloc(ctx, Q4T_VOCAB_SIZE * sizeof(uint16_t), 64);
  tok->tok_type = (uint8_t *)work_alloc(ctx, Q4T_VOCAB_SIZE, 64);
  tok->bpe_tab = (Q4SHashSlot *)work_alloc(ctx, Q4T_BPE_CAP * sizeof(Q4SHashSlot), 64);
  tok->spec_tab = (Q4SHashSlot *)work_alloc(ctx, Q4T_SPEC_CAP * sizeof(Q4SHashSlot), 64);
  if (!tok->arena || !tok->tok_off || !tok->tok_len || !tok->tok_type || !tok->bpe_tab || !tok->spec_tab) {
    return 108;
  }
  for (uint32_t i = 0; i < Q4T_BPE_CAP; i++) { tok->bpe_tab[i].hash = 0; tok->bpe_tab[i].id = -1; }
  for (uint32_t i = 0; i < Q4T_SPEC_CAP; i++) { tok->spec_tab[i].hash = 0; tok->spec_tab[i].id = -1; }

  int16_t byte_dec[0x144];
  tok_init_gpt2_dec(byte_dec);
  GCur tc = { ctx->shard0_cpu, ctx->shard0_size, tokens_pos };
  uint32_t aoff = 0;
  uint8_t decbuf[512];
  for (uint32_t id = 0; id < Q4T_VOCAB_SIZE; id++) {
    const char *sp = NULL; uint64_t sl = 0;
    if (gc_str(&tc, &sp, &sl)) return 109;
    int32_t tt = (id < Q4T_NUM_BASE_TOKENS) ? 1 : (id < Q4T_FIRST_RESERVED ? 3 : 5);
    if (ttype_pos != 0) tt = (int32_t)rd32(ctx->shard0_cpu + ttype_pos + (uint64_t)id * 4ULL);
    tok->tok_type[id] = (uint8_t)tt;
    if (id < Q4T_NUM_BASE_TOKENS) {
      size_t rlen = 0;
      if (tok_decode_gpt2((const uint8_t *)sp, (size_t)sl, byte_dec, decbuf, sizeof(decbuf), &rlen) != 0) return 110;
      if (aoff + rlen > (6U << 20)) return 111;
      tok->tok_off[id] = aoff;
      tok->tok_len[id] = (uint16_t)rlen;
      s_copy(tok->arena + aoff, decbuf, rlen);
      aoff += (uint32_t)rlen;
      if ((uint16_t)rlen > tok->max_tok_bytes) tok->max_tok_bytes = (uint16_t)rlen;
      tok_tab_insert(tok->bpe_tab, Q4T_BPE_CAP - 1U, tok->arena, tok->tok_off, tok->tok_len, (int32_t)id);
    } else {
      size_t rlen = (sl < 128) ? (size_t)sl : 128;
      if (aoff + rlen > (6U << 20)) return 111;
      tok->tok_off[id] = aoff;
      tok->tok_len[id] = (uint16_t)rlen;
      s_copy(tok->arena + aoff, sp, rlen);
      aoff += (uint32_t)rlen;
      if ((uint16_t)rlen > tok->max_special_bytes) tok->max_special_bytes = (uint16_t)rlen;
      tok_tab_insert(tok->spec_tab, Q4T_SPEC_CAP - 1U, tok->arena, tok->tok_off, tok->tok_len, (int32_t)id);
    }
  }

  /* Parse all tensor descriptors in Shard 0 */
  RawTensorInfo *rtab = (RawTensorInfo *)work_alloc(ctx, (size_t)n_tens * sizeof(RawTensorInfo), 64);
  if (!rtab) return 112;
  for (uint64_t i = 0; i < n_tens; i++) {
    const char *nm = NULL; uint64_t nl = 0;
    uint32_t nd = 0, qt = 0; uint64_t roff = 0;
    if (gc_str(&c, &nm, &nl) || gc_u32(&c, &nd) || nd < 1 || nd > 4) return 113;
    RawTensorInfo *r = &rtab[i];
    s_zero(r, sizeof(*r));
    size_t cnl = (nl < 63) ? (size_t)nl : 63;
    s_copy(r->name, nm, cnl);
    r->name[cnl] = '\0';
    r->ndims = nd;
    r->dims[0] = r->dims[1] = r->dims[2] = r->dims[3] = 1;
    for (uint32_t d = 0; d < nd; d++) if (gc_u64(&c, &r->dims[d])) return 114;
    if (gc_u32(&c, &qt) || gc_u64(&c, &roff)) return 115;
    r->qtype = qt;
    r->rel_off = roff;
    uint64_t rb = ggml_row_bytes(qt, r->dims[0]);
    uint64_t nb = rb;
    for (uint32_t d = 1; d < nd; d++) nb *= r->dims[d];
    r->nbytes = nb;
  }

  uint64_t data_off0 = (c.pos + alignment - 1ULL) & ~(alignment - 1ULL);
  const uint8_t *base0 = ctx->shard0_cpu + data_off0;
  uint64_t va0 = ctx->shard0_gpu_va + data_off0;

  /* First pass: collect all 1D/conv1d F32 norms/SSM tensors & count total float elements (in work arena, zero big stack!) */
  const int max_norms = Q4S_MAX_LAYERS * 16 + 8;
  Q4STensor **norm_ptrs = (Q4STensor **)work_alloc(ctx, (size_t)max_norms * sizeof(Q4STensor *), 64);
  uint64_t  **norm_vas  = (uint64_t **)work_alloc(ctx, (size_t)max_norms * sizeof(uint64_t *), 64);
  Q4STensor  *norm_tmp  = (Q4STensor *)work_alloc(ctx, (size_t)max_norms * sizeof(Q4STensor), 64);
  if (!norm_ptrs || !norm_vas || !norm_tmp) return 112;
  int n_norms = 0;
  uint64_t total_norm_elems = 0;

  for (uint64_t i = 0; i < n_tens; i++) {
    const RawTensorInfo *r = &rtab[i];
    const char *nm = r->name;
    if (s_streq(nm, "token_embd.weight")) { bind_raw_tensor(&ctx->tok_embd, r, base0, va0); continue; }
    if (s_streq(nm, "output.weight")) { bind_raw_tensor(&ctx->output, r, base0, va0); continue; }
    if (s_streq(nm, "output_hc_down.weight")) { bind_raw_tensor(&ctx->output_hc_down, r, base0, va0); continue; }
    if (s_streq(nm, "output_hc_up.weight")) { bind_raw_tensor(&ctx->output_hc_up, r, base0, va0); continue; }
    if (s_streq(nm, "per_layer_token_embd.scale")) {
      ctx->ple_embd_scale = u32_to_f32(rd32(base0 + r->rel_off));
      continue;
    }
    if (s_streq(nm, "output_hc_norm.weight")) {
      bind_raw_tensor(&norm_tmp[n_norms], r, base0, va0);
      norm_ptrs[n_norms] = &norm_tmp[n_norms];
      norm_vas[n_norms] = &ctx->output_hc_norm;
      uint64_t ne = r->dims[0] * r->dims[1] * r->dims[2] * r->dims[3];
      total_norm_elems += ((ne + 3ULL) & ~3ULL);
      n_norms++;
      continue;
    }
    if (s_starts_with(nm, s_strlen(nm), "blk.")) {
      int il = -1; const char *s = NULL;
      if (parse_blk_idx(nm + 4, &il, &s) != 0 || il < 0 || il >= (int)ctx->n_layer) continue;
      Q4SLayer *L = &ctx->layers[il];

      /* 1D / small conv1d F32 tensors -> dequantized into VRAM F32 arena */
      uint64_t *n_dst = NULL;
      if (s_streq(s, "hc_attn_norm.weight")) n_dst = &L->hc_attn_norm;
      else if (s_streq(s, "hc_ffn_norm.weight")) n_dst = &L->hc_ffn_norm;
      else if (s_streq(s, "ssm_conv1d.weight")) n_dst = &L->ssm_conv1d;
      else if (s_streq(s, "ssm_a")) n_dst = &L->ssm_a;
      else if (s_streq(s, "ssm_dt.bias")) n_dst = &L->ssm_dt_bias;
      else if (s_streq(s, "ssm_norm.weight")) n_dst = &L->ssm_norm;
      else if (s_streq(s, "attn_q_norm.weight")) n_dst = &L->attn_q_norm;
      else if (s_streq(s, "attn_k_norm.weight")) n_dst = &L->attn_k_norm;
      else if (s_streq(s, "indexer.q_norm.weight")) n_dst = &L->indexer_q_norm;
      else if (s_streq(s, "indexer.k_norm.weight")) n_dst = &L->indexer_k_norm;
      else if (s_streq(s, "ple_norm_key.weight")) n_dst = &L->ple_norm_key;
      else if (s_streq(s, "ple_norm_query.weight")) n_dst = &L->ple_norm_query;
      else if (s_streq(s, "ple_norm_conv.weight")) n_dst = &L->ple_norm_conv;
      else if (s_streq(s, "ple_conv1d.weight")) n_dst = &L->ple_conv1d;
      if (n_dst) {
        bind_raw_tensor(&norm_tmp[n_norms], r, base0, va0);
        norm_ptrs[n_norms] = &norm_tmp[n_norms];
        norm_vas[n_norms] = n_dst;
        uint64_t ne = r->dims[0] * r->dims[1] * r->dims[2] * r->dims[3];
        total_norm_elems += ((ne + 3ULL) & ~3ULL);
        n_norms++;
        continue;
      }

      /* 2D/3D quantized weight matrices */
      if (s_streq(s, "hc_attn_down_inject.weight")) bind_raw_tensor(&L->hc_attn_down_inject, r, base0, va0);
      else if (s_streq(s, "hc_attn_down.weight")) bind_raw_tensor(&L->hc_attn_down, r, base0, va0);
      else if (s_streq(s, "hc_attn_inject.weight")) bind_raw_tensor(&L->hc_attn_inject, r, base0, va0);
      else if (s_streq(s, "hc_attn_up.weight")) bind_raw_tensor(&L->hc_attn_up, r, base0, va0);
      else if (s_streq(s, "hc_ffn_down_inject.weight")) bind_raw_tensor(&L->hc_ffn_down_inject, r, base0, va0);
      else if (s_streq(s, "hc_ffn_down.weight")) bind_raw_tensor(&L->hc_ffn_down, r, base0, va0);
      else if (s_streq(s, "hc_ffn_inject.weight")) bind_raw_tensor(&L->hc_ffn_inject, r, base0, va0);
      else if (s_streq(s, "hc_ffn_up.weight")) bind_raw_tensor(&L->hc_ffn_up, r, base0, va0);
      else if (s_streq(s, "attn_qkv_gate.weight")) bind_raw_tensor(&L->attn_qkv_gate, r, base0, va0);
      else if (s_streq(s, "attn_qkv.weight")) bind_raw_tensor(&L->attn_qkv, r, base0, va0);
      else if (s_streq(s, "attn_gate.weight")) bind_raw_tensor(&L->attn_gate, r, base0, va0);
      else if (s_streq(s, "ssm_beta_alpha.weight")) bind_raw_tensor(&L->ssm_beta_alpha, r, base0, va0);
      else if (s_streq(s, "ssm_beta.weight")) bind_raw_tensor(&L->ssm_beta, r, base0, va0);
      else if (s_streq(s, "ssm_alpha.weight")) bind_raw_tensor(&L->ssm_alpha, r, base0, va0);
      else if (s_streq(s, "ssm_out.weight")) bind_raw_tensor(&L->ssm_out, r, base0, va0);
      else if (s_streq(s, "attn_q.weight")) bind_raw_tensor(&L->attn_q, r, base0, va0);
      else if (s_streq(s, "attn_k.weight")) bind_raw_tensor(&L->attn_k, r, base0, va0);
      else if (s_streq(s, "attn_v.weight")) bind_raw_tensor(&L->attn_v, r, base0, va0);
      else if (s_streq(s, "attn_output.weight")) bind_raw_tensor(&L->attn_output, r, base0, va0);
      else if (s_streq(s, "indexer.q_proj.weight")) bind_raw_tensor(&L->indexer_q_proj, r, base0, va0);
      else if (s_streq(s, "indexer.k_proj.weight")) bind_raw_tensor(&L->indexer_k_proj, r, base0, va0);
      else if (s_streq(s, "ple_key.weight")) bind_raw_tensor(&L->ple_key, r, base0, va0);
      else if (s_streq(s, "ple_value.weight")) bind_raw_tensor(&L->ple_value, r, base0, va0);
      else if (s_streq(s, "ffn_gate_inp.weight")) bind_raw_tensor(&L->ffn_gate_inp, r, base0, va0);
      else if (s_streq(s, "ffn_gate_inp_shexp.weight")) bind_raw_tensor(&L->ffn_gate_inp_shexp, r, base0, va0);
      else if (s_streq(s, "ffn_gate_shexp.weight")) bind_raw_tensor(&L->ffn_gate_shexp, r, base0, va0);
      else if (s_streq(s, "ffn_up_shexp.weight")) bind_raw_tensor(&L->ffn_up_shexp, r, base0, va0);
      else if (s_streq(s, "ffn_down_shexp.weight")) bind_raw_tensor(&L->ffn_down_shexp, r, base0, va0);
      else if (s_streq(s, "ffn_gate_exps.weight")) bind_raw_tensor(&L->ffn_gate_exps, r, base0, va0);
      else if (s_streq(s, "ffn_up_exps.weight")) bind_raw_tensor(&L->ffn_up_exps, r, base0, va0);
      else if (s_streq(s, "ffn_gate_up_exps.weight")) bind_raw_tensor(&L->ffn_gate_up_exps, r, base0, va0);
      else if (s_streq(s, "ffn_down_exps.weight")) bind_raw_tensor(&L->ffn_down_exps, r, base0, va0);
    }
  }

  /* Dequantize all 1D F32 norms/SSM/conv1d into host staging -> single VRAM upload! */
  uint64_t f32_arena_bytes = total_norm_elems * 4ULL;
  uint64_t f32_arena_va = vram_alloc(ctx, f32_arena_bytes, 256);
  if (!f32_arena_va) return 116;
  float *h_f32 = (float *)ctx->stage_cpu;
  if (f32_arena_bytes > ctx->stage_bytes) return 117;
  s_zero(h_f32, (size_t)f32_arena_bytes);
  uint64_t fcur = 0;
  for (int i = 0; i < n_norms; i++) {
    const Q4STensor *t = norm_ptrs[i];
    uint64_t ne = (uint64_t)t->cols * (uint64_t)t->rows * (uint64_t)t->depth;
    uint64_t al = (ne + 3ULL) & ~3ULL;
    int be = ggml_block_elems(t->qtype);
    if (be <= 0) return 118;
    if ((ne % (uint64_t)be) == 0) {
      if (dequant_row_f32(t->qtype, t->host_ptr, h_f32 + fcur, (int64_t)ne) != 0) return 118;
    } else {
      uint64_t rb = ggml_row_bytes(t->qtype, (uint64_t)t->cols);
      uint64_t nrows = ne / (uint64_t)t->cols;
      for (uint64_t r = 0; r < nrows; r++) {
        if (dequant_row_f32(t->qtype, t->host_ptr + r * rb, h_f32 + fcur + r * (uint64_t)t->cols, t->cols) != 0) return 118;
      }
    }
    *norm_vas[i] = f32_arena_va + fcur * 4ULL;
    fcur += al;
  }
  oa_fence_sfence();
  if (gpu_cmd_dma_copy(ctx, f32_arena_va, ctx->stage_va, f32_arena_bytes) != 0) return 119;
  if (gpu_flush_wait(ctx) != 0) return 119;

  /* Parse Shard 1 (zero-VRAM Layer-1 PLE table kept in Tier-1 host RAM) */
  if (ctx->shard1_cpu && ctx->shard1_size >= 24 && s_memeq(ctx->shard1_cpu, "GGUF", 4)) {
    GCur c1 = { ctx->shard1_cpu, ctx->shard1_size, 4 };
    uint32_t v1 = 0; uint64_t nt1 = 0, nkv1 = 0;
    if (gc_u32(&c1, &v1) || gc_u64(&c1, &nt1) || gc_u64(&c1, &nkv1)) return 120;
    uint64_t al1 = 32;
    for (uint64_t i = 0; i < nkv1; i++) {
      const char *k; uint64_t kl; uint32_t vt;
      if (gc_str(&c1, &k, &kl) || gc_u32(&c1, &vt)) return 120;
      if (s_streq_n(k, kl, "general.alignment")) {
        int64_t iv = 32;
        if (gc_i64(&c1, vt, &iv)) return 120;
        if (iv > 0) al1 = (uint64_t)iv;
      } else {
        if (gc_skip(&c1, vt, 0)) return 120;
      }
    }
    RawTensorInfo ple_rt;
    s_zero(&ple_rt, sizeof(ple_rt));
    int found_ple = 0;
    int found_ple_scale = 0;
    uint64_t ple_scale_roff = 0;
    for (uint64_t i = 0; i < nt1; i++) {
      const char *nm; uint64_t nl; uint32_t nd, qt; uint64_t roff;
      if (gc_str(&c1, &nm, &nl) || gc_u32(&c1, &nd) || nd < 1 || nd > 4) return 121;
      uint64_t dm[4] = {1, 1, 1, 1};
      for (uint32_t d = 0; d < nd; d++) if (gc_u64(&c1, &dm[d])) return 121;
      if (gc_u32(&c1, &qt) || gc_u64(&c1, &roff)) return 121;
      if (s_streq_n(nm, nl, "per_layer_token_embd.weight")) {
        ple_rt.ndims = nd;
        for (int d = 0; d < 4; d++) ple_rt.dims[d] = dm[d];
        ple_rt.qtype = qt;
        ple_rt.rel_off = roff;
        ple_rt.nbytes = ggml_row_bytes(qt, dm[0]) * dm[1];
        found_ple = 1;
      } else if (s_streq_n(nm, nl, "per_layer_token_embd.scale")) {
        found_ple_scale = 1;
        ple_scale_roff = roff;
      }
    }
    uint64_t d1 = (c1.pos + al1 - 1ULL) & ~(al1 - 1ULL);
    if (found_ple_scale) {
      ctx->ple_embd_scale = u32_to_f32(rd32(ctx->shard1_cpu + d1 + ple_scale_roff));
    }
    if (found_ple) {
      bind_raw_tensor(&ctx->ple_table, &ple_rt, ctx->shard1_cpu + d1, 0);
      ctx->ple_rows = (int64_t)ple_rt.dims[1];
      ctx->tier1_bytes += ctx->ple_table.nbytes;
    }
  }
  return 0;
}

static int upload_tensor_to_vram(Q4SiliconCtx *ctx, Q4STensor *t) {
  if (!t || !t->present) return 0;
  uint64_t va = vram_alloc(ctx, t->nbytes, 256);
  if (!va) return 1;
  if (gpu_cmd_dma_copy(ctx, va, t->host_gpu_va, t->nbytes) != 0) return 1;
  t->vram_va = va;
  t->offloaded = 0;
  ctx->tier0_bytes += t->nbytes;
  return 0;
}

/* ---- Core Initialization (`q4_silicon_init`) ---- */

int q4_silicon_init(Q4SiliconCtx *ctx, const Q4SiliconInit *init) {
  if (!ctx || !init || !init->dma || !init->cgp_ptr || !init->shard0_pa) return 1;
  s_zero(ctx, sizeof(*ctx));

  ctx->arch = (uint32_t)init->gpu_info[0];
  ctx->bar0 = init->gpu_info[1];
  ctx->vram_va_base = init->gpu_info[2];
  ctx->vram_usable_bytes = init->gpu_info[3];
  ctx->vram_total_bytes = init->gpu_info[4];
  ctx->gpfifo_pa = init->gpu_info[5];
  ctx->userd_pa = init->gpu_info[6];
  ctx->work_token = (uint32_t)init->gpu_info[7];
  ctx->gmmu_dma_base = init->gpu_info[8];
  ctx->gmmu_used_pages = init->gpu_info[9];
  ctx->comp_put = init->gpu_info[10];
  ctx->sem_seq = init->gpu_info[11];
  ctx->rpc_io[0] = init->gpu_info[12];
  ctx->rpc_io[1] = init->gpu_info[13];
  ctx->rpc_io[2] = init->gpu_info[14];
  ctx->int_ids = init->gpu_info[15];
  ctx->dma_pa = init->dma_pa;
  ctx->dma = init->dma;
  ctx->tsc_per_ms = init->tsc_per_ms;

  ctx->work_base = (uint8_t *)(uintptr_t)init->work_pa;
  ctx->work_size = init->work_size;
  ctx->work_cur = 0;
  ctx->ple_host_buf = (float *)work_alloc(ctx, (size_t)Q4S_MAX_BATCH * 2048U * sizeof(float), 64);
  if (!ctx->ple_host_buf) return 2;

  /* 1. Map 64 MiB coherent launch ring + 23.66 GB Tier-1 Shard 0 into 48-bit GMMU v2 (2 MiB leaves!) */
  Q4CVU8 dma_v = { ctx->dma, 0x02800000LL };
  Q4CVU64 used_v = { &ctx->gmmu_used_pages, 1 };

  uint64_t l_base = init->launch_pa & ~0x1FFFFFULL;
  uint64_t l_head = init->launch_pa - l_base;
  uint64_t l_2m = (l_head + init->launch_size + 0x1FFFFFULL) >> 21;
  if (!oa_hw_gmmu_map_2m(dma_v, ctx->dma_pa, used_v, M3_VA_LAUNCH_BASE, l_base, l_2m, 2U, 1U)) {
    rt_puts("QWEN4_INIT_FAIL step=1 (GMMU map launch)\r\n");
    return 10;
  }
  ctx->launch_pa = init->launch_pa;
  ctx->launch_va = M3_VA_LAUNCH_BASE + l_head;
  ctx->qmd_va = ctx->launch_va + LR_OFF_QMD;
  ctx->qmd_cpu = (uint8_t *)(uintptr_t)(ctx->launch_pa + LR_OFF_QMD);
  ctx->pb_va = ctx->launch_va + LR_OFF_PB;
  ctx->pb_cpu = (uint32_t *)(uintptr_t)(ctx->launch_pa + LR_OFF_PB);
  ctx->sem_va = ctx->launch_va + LR_OFF_SEM;
  ctx->sem_cpu = (volatile uint64_t *)(uintptr_t)(ctx->launch_pa + LR_OFF_SEM);
  ctx->stage_va = ctx->launch_va + LR_OFF_STAGE;
  ctx->stage_cpu = (uint8_t *)(uintptr_t)(ctx->launch_pa + LR_OFF_STAGE);
  ctx->stage_bytes = LR_STAGE_BYTES;
  *ctx->sem_cpu = ctx->sem_seq;

  uint64_t s0_base = init->shard0_pa & ~0x1FFFFFULL;
  uint64_t s0_head = init->shard0_pa - s0_base;
  uint64_t s0_2m = (s0_head + init->shard0_size + 0x1FFFFFULL) >> 21;
  if (!oa_hw_gmmu_map_2m(dma_v, ctx->dma_pa, used_v, M3_VA_SHARD0_BASE, s0_base, s0_2m, 2U, 1U)) {
    rt_puts("QWEN4_INIT_FAIL step=2 (GMMU map shard0)\r\n");
    return 11;
  }
  if (!oa_hw_tlb_inv(ctx->bar0, ctx->gmmu_dma_base)) {
    rt_puts("QWEN4_INIT_FAIL step=3 (TLB inv)\r\n");
    return 12;
  }
  ctx->shard0_pa = init->shard0_pa;
  ctx->shard0_size = init->shard0_size;
  ctx->shard0_gpu_va = M3_VA_SHARD0_BASE + s0_head;
  ctx->shard0_cpu = (const uint8_t *)(uintptr_t)init->shard0_pa;
  ctx->shard1_pa = init->shard1_pa;
  ctx->shard1_size = init->shard1_size;
  ctx->shard1_cpu = (const uint8_t *)(uintptr_t)init->shard1_pa;

  rt_puts("GMMU_TIERS: OK shard0_2m="); rt_put_dec(s0_2m);
  rt_puts(" gmmu_pages="); rt_put_dec(ctx->gmmu_used_pages);
  rt_puts("\r\n");

  /* 2. Audit ALL 30 kernels in .coaxgpu (SHA-256 + #authority SASS safety audit!) */
  Q4CRvU8 cgp_v = { init->cgp_ptr, (int64_t)init->cgp_size };
  Q4CVU8 scr_v = { ctx->dma, 0x00100000LL }; /* 1 MiB VBIOS buffer is free post-boot! */
  int32_t kcount = oa_hw_audit_coaxgpu(cgp_v, ctx->arch, scr_v);
  if (kcount < Q4S_KCOUNT) {
    rt_puts("QWEN4_INIT_FAIL step=4 (coaxgpu audit rc="); rt_put_dec((uint64_t)(kcount < 0 ? -kcount : kcount));
    rt_puts(")\r\n");
    return 13;
  }
  rt_puts("COAXGPU_30_AUDIT: PASS kernels="); rt_put_dec((uint64_t)kcount);
  rt_puts(" arch=0x"); rt_put_hex(ctx->arch, 2);
  rt_puts("\r\n");

  /* 3. Upload .nv.global.init + cbuf4 + 7 cbuf2 blobs + 4384 u32 grids + 30 SASS blobs to VRAM! */
  ctx->va_nv_global_init = vram_alloc(ctx, 256, 256);
  ctx->va_cbuf4 = vram_alloc(ctx, 256, 256);
  ctx->va_cbuf2_base = vram_alloc(ctx, 256 * 4ULL, 256);
  ctx->va_grids = vram_alloc(ctx, QWEN4_GRID_TOTAL_U32 * 4ULL, 256);
  if (!ctx->va_nv_global_init || !ctx->va_cbuf4 || !ctx->va_cbuf2_base || !ctx->va_grids) return 14;

  uint8_t cbuf_tmp[256];
  s_zero(cbuf_tmp, 256); s_copy(cbuf_tmp, k_nv_global_init_24, 24);
  if (gpu_upload_cpu(ctx, ctx->va_nv_global_init, cbuf_tmp, 256)) return 15;

  s_zero(cbuf_tmp, 256); wr64(cbuf_tmp, ctx->va_nv_global_init);
  if (gpu_upload_cpu(ctx, ctx->va_cbuf4, cbuf_tmp, 256)) return 15;

  /* 4 distinct cbuf2 patterns @ va_cbuf2_base + slot*256:
     0: attn_sk_reduce (24B), 1: trig_2pi (8B), 2: stride_256 (24B), 3: embed_hc (56B) */
  s_zero(cbuf_tmp, 256); s_copy(cbuf_tmp, k_cbuf2_attn_sk_reduce, 24);
  if (gpu_upload_cpu(ctx, ctx->va_cbuf2_base + 0 * 256ULL, cbuf_tmp, 256)) return 15;
  s_zero(cbuf_tmp, 256); s_copy(cbuf_tmp, k_cbuf2_trig_2pi, 8);
  if (gpu_upload_cpu(ctx, ctx->va_cbuf2_base + 1 * 256ULL, cbuf_tmp, 256)) return 15;
  s_zero(cbuf_tmp, 256); s_copy(cbuf_tmp, k_cbuf2_stride_256, 24);
  if (gpu_upload_cpu(ctx, ctx->va_cbuf2_base + 2 * 256ULL, cbuf_tmp, 256)) return 15;
  s_zero(cbuf_tmp, 256); s_copy(cbuf_tmp, k_cbuf2_embed_hc, 56);
  if (gpu_upload_cpu(ctx, ctx->va_cbuf2_base + 3 * 256ULL, cbuf_tmp, 256)) return 15;

  if (gpu_upload_cpu(ctx, ctx->va_grids, g_ggml_grids, QWEN4_GRID_TOTAL_U32 * 4ULL)) return 15;

  /* Bind & upload all 30 SASS kernels by exact symbol name */
  int bound = 0;
  for (int i = 0; i < kcount; i++) {
    const uint8_t *ent = init->cgp_ptr + 32ULL + (uint64_t)i * 128ULL;
    const char *nm = (const char *)ent;
    int kid = -1;
    for (int k = 0; k < Q4S_KCOUNT; k++) {
      if (s_streq(nm, k_q4_names[k])) { kid = k; break; }
    }
    if (kid < 0) continue;
    uint64_t coff = rd64(ent + 64);
    uint64_t csz = rd64(ent + 72);
    uint32_t regs = rd32(ent + 80);
    uint32_t shm = rd32(ent + 84);
    uint32_t cb0sz = rd32(ent + 88);

    uint64_t kva = vram_alloc(ctx, csz, 256);
    if (!kva) return 16;
    if (gpu_upload_cpu(ctx, kva, init->cgp_ptr + coff, csz)) return 16;

    Q4SKernel *K = &ctx->kern[kid];
    K->prog_va = kva;
    K->code_bytes = csz;
    K->regs = regs;
    K->shmem = shm;
    K->cbuf0_param_bytes = cb0sz;
    K->block_threads = k_q4_threads[kid];
    K->lmem_low = 0;
    K->cbuf2_va = 0;
    K->cbuf4_va = 0;

    if (kid == QK_ATTN_SK_REDUCE) { K->cbuf2_va = ctx->va_cbuf2_base + 0 * 256ULL; }
    else if (kid == QK_QSA_PREP_Q || kid == QK_QSA_POOL_BLOCKS || kid == QK_ATTN_PREP_QKV) {
      K->cbuf2_va = ctx->va_cbuf2_base + 1 * 256ULL;
      K->cbuf4_va = ctx->va_cbuf4;
      K->lmem_low = 32U;
    } else if (kid == QK_PLE_GATE || kid == QK_HC_NORM) {
      K->cbuf2_va = ctx->va_cbuf2_base + 2 * 256ULL;
    } else if (kid == QK_EMBED_HC_INIT) {
      K->cbuf2_va = ctx->va_cbuf2_base + 3 * 256ULL;
    } else if (kid == QK_MMVQ_NB8) {
      K->lmem_low = 64U;
    }
    bound++;
  }
  if (bound != Q4S_KCOUNT) {
    rt_puts("QWEN4_INIT_FAIL step=5 (bound="); rt_put_dec((uint64_t)bound); rt_puts(")\r\n");
    return 17;
  }

  /* 4. Parse GGUF Shard 0 + Shard 1, build freestanding tokenizer, upload 1D F32 norms */
  int grc = parse_gguf_shards_and_tok(ctx);
  if (grc != 0) {
    rt_puts("QWEN4_INIT_FAIL step=6 (gguf rc="); rt_put_dec((uint64_t)grc); rt_puts(")\r\n");
    return grc;
  }

  /* 5. Allocate KV + GDN + PLE + Scratchpad + Hybrid Staging buffers in VRAM FIRST
        so we know exact remaining VRAM budget for Tier-0 static MoE layers + Ch. 96 cache! */
  ctx->max_ctx = Q4S_MAX_CTX;
  ctx->score_stride = ((ctx->max_ctx + Q4S_MAX_BATCH) / 4) + 16;
  ctx->sel_stride = (int32_t)ctx->indexer_top_k + 16;
  if (ctx->sel_stride < 2064) ctx->sel_stride = 2064;

  uint64_t kv_per_layer = (uint64_t)(ctx->max_ctx + Q4S_MAX_BATCH) * (uint64_t)(ctx->n_head_kv * ctx->key_length) * 2ULL;
  uint64_t iraw_per_layer = (uint64_t)(ctx->max_ctx + Q4S_MAX_BATCH) * (uint64_t)ctx->indexer_key_length * 2ULL;
  uint64_t ipool_per_layer = (uint64_t)((ctx->max_ctx + Q4S_MAX_BATCH) / 4 + 4) * (uint64_t)ctx->indexer_key_length * 2ULL;
  for (int a = 0; a < ctx->n_attn_trunk; a++) {
    ctx->d_kv_k[a] = vram_alloc(ctx, kv_per_layer, 256);
    ctx->d_kv_v[a] = vram_alloc(ctx, kv_per_layer, 256);
    ctx->d_idx_k_raw[a] = vram_alloc(ctx, iraw_per_layer, 256);
    ctx->d_idx_k_pool[a] = vram_alloc(ctx, ipool_per_layer, 256);
  }
  ctx->d_cell_pos3d = vram_alloc(ctx, (uint64_t)(ctx->max_ctx + Q4S_MAX_BATCH) * 12ULL, 256);
  ctx->d_gdn_state = vram_alloc(ctx, (uint64_t)ctx->n_recr_trunk * (uint64_t)ctx->ssm_dt_rank * (uint64_t)ctx->ssm_state_size * (uint64_t)ctx->ssm_state_size * 4ULL, 256);
  ctx->d_gdn_conv_hist = vram_alloc(ctx, (uint64_t)ctx->n_recr_trunk * 8192ULL * 3ULL * 4ULL, 256);
  ctx->d_ple_conv_hist = vram_alloc(ctx, (uint64_t)ctx->hc_dim * 9ULL * 4ULL, 256);
  ctx->d_ple_emb = vram_alloc(ctx, (uint64_t)Q4S_MAX_BATCH * (uint64_t)ctx->n_embd * 4ULL, 256);

  uint64_t B = Q4S_MAX_BATCH;
  uint64_t E = (uint64_t)ctx->n_embd;
  uint64_t HCD = (uint64_t)ctx->hc_dim;
  ctx->d_tok_ids       = vram_alloc(ctx, B * 4ULL, 256);
  ctx->d_pos3d         = vram_alloc(ctx, (B * 3ULL + 8ULL) * 4ULL, 256);
  ctx->d_has_mask      = vram_alloc(ctx, B, 256);
  ctx->d_overrides     = vram_alloc(ctx, B * E * 4ULL, 256);
  ctx->d_inp_embd      = vram_alloc(ctx, B * E * 4ULL, 256);
  ctx->d_res_a         = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_res_b         = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_hc_xn         = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_hc_down_buf   = vram_alloc(ctx, B * (uint64_t)(ctx->hc_lowrank + ctx->hc_count) * 4ULL, 256);
  ctx->d_hc_lo         = vram_alloc(ctx, B * (uint64_t)ctx->hc_lowrank * 4ULL, 256);
  ctx->d_hc_inject     = vram_alloc(ctx, B * (uint64_t)ctx->hc_count * 4ULL, 256);
  ctx->d_hc_gate       = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_cur           = vram_alloc(ctx, B * E * 4ULL, 256);
  ctx->d_sub_out       = vram_alloc(ctx, B * E * 4ULL, 256);
  ctx->d_ple_key_raw   = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_ple_key_norm  = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_ple_q_norm    = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_ple_val       = vram_alloc(ctx, B * E * 4ULL, 256);
  ctx->d_ple_gated     = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_ple_conv_in   = vram_alloc(ctx, B * HCD * 4ULL, 256);
  ctx->d_qkv_buf       = vram_alloc(ctx, B * 12288ULL * 4ULL, 256);
  ctx->d_z_buf         = vram_alloc(ctx, B * 4096ULL * 4ULL, 256);
  ctx->d_conv_out      = vram_alloc(ctx, B * 8192ULL * 4ULL, 256);
  ctx->d_ba_buf        = vram_alloc(ctx, B * 64ULL * 4ULL, 256);
  ctx->d_alpha_buf     = vram_alloc(ctx, B * 32ULL * 4ULL, 256);
  ctx->d_gdn_out       = vram_alloc(ctx, B * 4096ULL * 4ULL, 256);
  ctx->d_attn_k_in     = vram_alloc(ctx, B * (uint64_t)(ctx->n_head_kv * ctx->key_length) * 4ULL, 256);
  ctx->d_attn_v_in     = vram_alloc(ctx, B * (uint64_t)(ctx->n_head_kv * ctx->value_length) * 4ULL, 256);
  ctx->d_attn_q        = vram_alloc(ctx, B * (uint64_t)(ctx->n_head * ctx->key_length) * 4ULL, 256);
  ctx->d_attn_gate     = vram_alloc(ctx, B * (uint64_t)(ctx->n_head * ctx->key_length) * 4ULL, 256);
  ctx->d_attn_cur      = vram_alloc(ctx, B * (uint64_t)(ctx->n_head * ctx->value_length) * 4ULL, 256);
  ctx->d_idx_k_raw_in  = vram_alloc(ctx, B * (uint64_t)ctx->indexer_key_length * 4ULL, 256);
  ctx->d_idx_q_raw     = vram_alloc(ctx, B * (uint64_t)(ctx->indexer_head_count * ctx->indexer_key_length) * 4ULL, 256);
  ctx->d_idx_q_rot     = vram_alloc(ctx, B * (uint64_t)(ctx->indexer_head_count * ctx->indexer_key_length) * 4ULL, 256);
  ctx->d_qsa_scores    = vram_alloc(ctx, B * (uint64_t)ctx->score_stride * 4ULL, 256);
  ctx->d_sel_indices   = vram_alloc(ctx, B * (uint64_t)ctx->sel_stride * 4ULL, 256);
  ctx->d_sel_counts    = vram_alloc(ctx, B * 4ULL, 256);
  ctx->d_sk_max        = vram_alloc(ctx, B * (uint64_t)ctx->n_head * Q4S_ATTN_SPLITS * 4ULL, 256);
  ctx->d_sk_sum        = vram_alloc(ctx, B * (uint64_t)ctx->n_head * Q4S_ATTN_SPLITS * 4ULL, 256);
  ctx->d_sk_out        = vram_alloc(ctx, B * (uint64_t)ctx->n_head * Q4S_ATTN_SPLITS * (uint64_t)ctx->value_length * 4ULL, 256);
  ctx->d_moe_logits    = vram_alloc(ctx, B * (uint64_t)ctx->n_expert * 4ULL, 256);
  ctx->d_moe_ids       = vram_alloc(ctx, B * (uint64_t)ctx->n_expert_used * 4ULL, 256);
  ctx->d_moe_wts       = vram_alloc(ctx, B * (uint64_t)ctx->n_expert_used * 4ULL, 256);
  ctx->d_moe_hidden    = vram_alloc(ctx, B * (uint64_t)(ctx->n_expert_used * ctx->n_ff_exp) * 4ULL, 256);
  ctx->d_shexp_gate    = vram_alloc(ctx, B * (uint64_t)ctx->n_ff_shexp * 4ULL, 256);
  ctx->d_shexp_up      = vram_alloc(ctx, B * (uint64_t)ctx->n_ff_shexp * 4ULL, 256);
  ctx->d_shexp_mid     = vram_alloc(ctx, B * (uint64_t)ctx->n_ff_shexp * 4ULL, 256);
  ctx->d_shexp_out     = vram_alloc(ctx, B * E * 4ULL, 256);
  ctx->d_shexp_inpg    = vram_alloc(ctx, B * 4ULL, 256);
  ctx->d_logits        = vram_alloc(ctx, (uint64_t)ctx->n_vocab * 4ULL, 256);
  ctx->d_argmax_vals   = vram_alloc(ctx, Q4S_ARGMAX_CHUNKS * 4ULL, 256);
  ctx->d_argmax_ids    = vram_alloc(ctx, Q4S_ARGMAX_CHUNKS * 4ULL, 256);
  ctx->d_argmax_out    = vram_alloc(ctx, 256ULL, 256);

  /* Active-expert staging slots (max 32 experts for T<=4) */
  uint64_t max_exp_slice = 0;
  for (int il = 0; il < (int)ctx->n_layer; il++) {
    Q4SLayer *L = &ctx->layers[il];
    uint64_t g  = L->ffn_gate_exps.present ? (L->ffn_gate_exps.nbytes / (uint64_t)ctx->n_expert) : 0;
    uint64_t u  = L->ffn_up_exps.present ? (L->ffn_up_exps.nbytes / (uint64_t)ctx->n_expert) : 0;
    uint64_t gu = L->ffn_gate_up_exps.present ? (L->ffn_gate_up_exps.nbytes / (uint64_t)ctx->n_expert) : 0;
    uint64_t d  = L->ffn_down_exps.present ? (L->ffn_down_exps.nbytes / (uint64_t)ctx->n_expert) : 0;
    if (g > max_exp_slice) max_exp_slice = g;
    if (u > max_exp_slice) max_exp_slice = u;
    if (gu > max_exp_slice) max_exp_slice = gu;
    if (d > max_exp_slice) max_exp_slice = d;
  }
  max_exp_slice = (max_exp_slice + 255ULL) & ~255ULL;
  ctx->exp_stage_stride = max_exp_slice;
  ctx->d_exp_stage_gu   = vram_alloc(ctx, 32ULL * max_exp_slice, 256);
  ctx->d_exp_stage_up   = vram_alloc(ctx, 32ULL * max_exp_slice, 256);
  ctx->d_exp_stage_down = vram_alloc(ctx, 32ULL * max_exp_slice, 256);
  ctx->d_exp_remap_ids  = vram_alloc(ctx, 256ULL, 256);
  int32_t remap_init[32];
  for (int i = 0; i < 32; i++) remap_init[i] = i;
  if (gpu_upload_cpu(ctx, ctx->d_exp_remap_ids, remap_init, sizeof(remap_init))) return 18;

  /* 6. Upload 100% of Dense Weights into Tier-0 GDDR6X VRAM via direct zero-copy 0xC7B5 DMA! */
  if (upload_tensor_to_vram(ctx, &ctx->tok_embd) ||
      upload_tensor_to_vram(ctx, &ctx->output) ||
      upload_tensor_to_vram(ctx, &ctx->output_hc_down) ||
      upload_tensor_to_vram(ctx, &ctx->output_hc_up)) {
    return 19;
  }
  if (!ctx->output.present) ctx->output = ctx->tok_embd;
  for (int il = 0; il < (int)ctx->n_layer; il++) {
    Q4SLayer *L = &ctx->layers[il];
    if (upload_tensor_to_vram(ctx, &L->hc_attn_down_inject) ||
        upload_tensor_to_vram(ctx, &L->hc_attn_down) ||
        upload_tensor_to_vram(ctx, &L->hc_attn_inject) ||
        upload_tensor_to_vram(ctx, &L->hc_attn_up) ||
        upload_tensor_to_vram(ctx, &L->hc_ffn_down_inject) ||
        upload_tensor_to_vram(ctx, &L->hc_ffn_down) ||
        upload_tensor_to_vram(ctx, &L->hc_ffn_inject) ||
        upload_tensor_to_vram(ctx, &L->hc_ffn_up) ||
        upload_tensor_to_vram(ctx, &L->attn_qkv_gate) ||
        upload_tensor_to_vram(ctx, &L->attn_qkv) ||
        upload_tensor_to_vram(ctx, &L->attn_gate) ||
        upload_tensor_to_vram(ctx, &L->ssm_beta_alpha) ||
        upload_tensor_to_vram(ctx, &L->ssm_beta) ||
        upload_tensor_to_vram(ctx, &L->ssm_alpha) ||
        upload_tensor_to_vram(ctx, &L->ssm_out) ||
        upload_tensor_to_vram(ctx, &L->attn_q) ||
        upload_tensor_to_vram(ctx, &L->attn_k) ||
        upload_tensor_to_vram(ctx, &L->attn_v) ||
        upload_tensor_to_vram(ctx, &L->attn_output) ||
        upload_tensor_to_vram(ctx, &L->indexer_q_proj) ||
        upload_tensor_to_vram(ctx, &L->indexer_k_proj) ||
        upload_tensor_to_vram(ctx, &L->ple_key) ||
        upload_tensor_to_vram(ctx, &L->ple_value) ||
        upload_tensor_to_vram(ctx, &L->ffn_gate_inp) ||
        upload_tensor_to_vram(ctx, &L->ffn_gate_inp_shexp) ||
        upload_tensor_to_vram(ctx, &L->ffn_gate_shexp) ||
        upload_tensor_to_vram(ctx, &L->ffn_up_shexp) ||
        upload_tensor_to_vram(ctx, &L->ffn_down_shexp)) {
      return 20;
    }
  }
  if (gpu_flush_wait(ctx) != 0) return 21;

  /* 7. Pack Full MoE Layers into Tier-0 GDDR6X VRAM + Reserve Ch. 96 Decayed-Heat Expert Cache! */
  uint64_t safety_margin = 128ULL << 20;
  uint64_t total_moe_bytes = 0;
  for (int il = 0; il < (int)ctx->n_layer; il++) {
    Q4SLayer *L = &ctx->layers[il];
    total_moe_bytes += L->ffn_gate_exps.nbytes + L->ffn_up_exps.nbytes + L->ffn_down_exps.nbytes + L->ffn_gate_up_exps.nbytes;
  }
  uint64_t rem_vram = (ctx->vram_usable_bytes > ctx->vram_cursor + safety_margin)
                      ? (ctx->vram_usable_bytes - ctx->vram_cursor - safety_margin) : 0;
  /* Reserve ~1.0 GiB for dynamic Ch. 96 decayed-heat VRAM cache if not all 40 layers fit statically! */
  uint64_t cache_reserve = (total_moe_bytes > rem_vram && max_exp_slice > 0)
                           ? ((uint64_t)Q4S_CACHE_SLOTS * 3ULL * max_exp_slice) : 0;
  if (cache_reserve > (1024ULL << 20)) cache_reserve = 1024ULL << 20;

  for (int il = 0; il < (int)ctx->n_layer; il++) {
    Q4SLayer *L = &ctx->layers[il];
    uint64_t l_bytes = L->ffn_gate_exps.nbytes + L->ffn_up_exps.nbytes + L->ffn_down_exps.nbytes + L->ffn_gate_up_exps.nbytes + 1024ULL;
    uint64_t cur_free = (ctx->vram_usable_bytes > ctx->vram_cursor + safety_margin + cache_reserve)
                        ? (ctx->vram_usable_bytes - ctx->vram_cursor - safety_margin - cache_reserve) : 0;
    if (l_bytes <= cur_free) {
      if (upload_tensor_to_vram(ctx, &L->ffn_gate_exps) ||
          upload_tensor_to_vram(ctx, &L->ffn_up_exps) ||
          upload_tensor_to_vram(ctx, &L->ffn_gate_up_exps) ||
          upload_tensor_to_vram(ctx, &L->ffn_down_exps)) {
        return 22;
      }
      L->moe_offloaded = 0;
      ctx->tier0_moe_layers++;
    } else {
      L->moe_offloaded = 1;
      L->ffn_gate_exps.offloaded = 1;
      L->ffn_up_exps.offloaded = 1;
      L->ffn_gate_up_exps.offloaded = 1;
      L->ffn_down_exps.offloaded = 1;
      ctx->tier1_bytes += l_bytes;
      ctx->tier1_moe_layers++;
    }
  }
  if (gpu_flush_wait(ctx) != 0) return 23;

  /* Allocate Ch. 96 decayed-heat VRAM cache slots for offloaded layers */
  ctx->cache_cap = 0;
  if (ctx->tier1_moe_layers > 0 && max_exp_slice > 0) {
    for (uint32_t s = 0; s < Q4S_CACHE_SLOTS; s++) {
      if (ctx->vram_cursor + 3ULL * max_exp_slice + safety_margin > ctx->vram_usable_bytes) break;
      ctx->cache[s].gate_va = vram_alloc(ctx, max_exp_slice, 256);
      ctx->cache[s].up_va   = vram_alloc(ctx, max_exp_slice, 256);
      ctx->cache[s].down_va = vram_alloc(ctx, max_exp_slice, 256);
      ctx->cache[s].layer = -1;
      ctx->cache[s].exp_id = -1;
      ctx->cache[s].heat = 0;
      ctx->cache[s].valid = 0;
      ctx->cache_cap++;
    }
  }

  /* 8. Reset stateful caches & mark ready! */
  ctx->ready = true;
  if (q4_silicon_reset(ctx) != 0) return 24;

  rt_puts("QWEN4_SILICON_MODEL: arch=qwen4exp layers="); rt_put_dec((uint64_t)ctx->n_layer);
  rt_puts(" experts="); rt_put_dec((uint64_t)ctx->n_expert);
  rt_puts("/"); rt_put_dec((uint64_t)ctx->n_expert_used);
  rt_puts(" vram_mb="); rt_put_dec(ctx->vram_total_bytes >> 20);
  rt_puts(" tier0_mb="); rt_put_dec(ctx->vram_cursor >> 20);
  rt_puts(" tier1_mb="); rt_put_dec(ctx->tier1_bytes >> 20);
  rt_puts(" moe_vram_layers="); rt_put_dec((uint64_t)ctx->tier0_moe_layers);
  rt_puts(" moe_ram_layers="); rt_put_dec((uint64_t)ctx->tier1_moe_layers);
  rt_puts(" hot_experts="); rt_put_dec((uint64_t)ctx->cache_cap);
  rt_puts("\r\n");
  return 0;
}

int q4_silicon_reset(Q4SiliconCtx *ctx) {
  if (!ctx || !ctx->ready) return 1;
  ctx->pos = 0;
  ctx->mrope_pos = 0;
  for (int i = 0; i < Q4S_MAX_PLE_NGRAM; i++) ctx->ple_prev[i] = -1;
  uint64_t gdn_st_b = (uint64_t)ctx->n_recr_trunk * (uint64_t)ctx->ssm_dt_rank * (uint64_t)ctx->ssm_state_size * (uint64_t)ctx->ssm_state_size * 4ULL;
  uint64_t gdn_ch_b = (uint64_t)ctx->n_recr_trunk * 8192ULL * 3ULL * 4ULL;
  uint64_t ple_ch_b = (uint64_t)ctx->hc_dim * 9ULL * 4ULL;
  if (gpu_zero_vram(ctx, ctx->d_has_mask, 256ULL)) return 1;
  if (gpu_zero_vram(ctx, ctx->d_overrides, (uint64_t)Q4S_MAX_BATCH * (uint64_t)ctx->n_embd * 4ULL)) return 1;
  if (gpu_zero_vram(ctx, ctx->d_gdn_state, gdn_st_b)) return 1;
  if (gpu_zero_vram(ctx, ctx->d_gdn_conv_hist, gdn_ch_b)) return 1;
  if (gpu_zero_vram(ctx, ctx->d_ple_conv_hist, ple_ch_b)) return 1;
  return 0;
}

/* ---- Exact 40-Layer Qwen4 Forward Subroutines (Bit-Exact Parity with qwen4-cuda.c) ---- */

static int run_mm(Q4SiliconCtx *ctx, const Q4STensor *W, uint64_t d_x, uint64_t x_off,
                  uint64_t d_out, uint64_t out_off, int n_tokens, float scale_out, int add_out) {
  if (!W || !W->present || n_tokens <= 0) return 0;
  int64_t rows = W->rows, cols = W->cols;
  CbufPack cp; uint64_t qva = 0;
  if (n_tokens == 1) {
    int kid = (rows <= 512) ? QK_MMVQ_1R : QK_MMVQ;
    int64_t items = (rows <= 512) ? rows : ((rows + 15) / 16);
    if (gpu_begin_kernel(ctx, kid, items, &cp, &qva)) return 1;
    cp_i64(&cp, rows); cp_i64(&cp, cols); cp_i64(&cp, (int64_t)W->qtype); cp_i64(&cp, W->row_bytes);
    cp_f32(&cp, scale_out); cp_i64(&cp, add_out);
    cp_view(&cp, W->vram_va, W->u16_count);
    cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
    cp_view(&cp, d_x + x_off, cols);
    cp_view(&cp, d_out + out_off, rows);
    gpu_commit_kernel(ctx, qva);
    return 0;
  }
  if (rows <= 64) {
    if (gpu_begin_kernel(ctx, QK_MMVQ_1R, (int64_t)n_tokens * rows, &cp, &qva)) return 1;
    cp_i64(&cp, rows); cp_i64(&cp, cols); cp_i64(&cp, (int64_t)W->qtype); cp_i64(&cp, W->row_bytes);
    cp_f32(&cp, scale_out); cp_i64(&cp, add_out);
    cp_view(&cp, W->vram_va, W->u16_count);
    cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
    cp_view(&cp, d_x + x_off, (int64_t)n_tokens * cols);
    cp_view(&cp, d_out + out_off, (int64_t)n_tokens * rows);
    gpu_commit_kernel(ctx, qva);
    return 0;
  }
  int64_t rtiles = (rows + 7) / 8, ttiles = (n_tokens + 7) / 8;
  if (gpu_begin_kernel(ctx, QK_MMVQ_NB8, rtiles * ttiles, &cp, &qva)) return 1;
  cp_i64(&cp, rows); cp_i64(&cp, cols); cp_i64(&cp, n_tokens);
  cp_i64(&cp, (int64_t)W->qtype); cp_i64(&cp, W->row_bytes);
  cp_f32(&cp, scale_out); cp_i64(&cp, add_out);
  cp_view(&cp, W->vram_va, W->u16_count);
  cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
  cp_view(&cp, d_x + x_off, (int64_t)n_tokens * cols);
  cp_view(&cp, d_out + out_off, (int64_t)n_tokens * rows);
  gpu_commit_kernel(ctx, qva);
  return 0;
}

static int run_hc_mix(Q4SiliconCtx *ctx, int n_tokens, uint64_t d_res_in, uint64_t d_w_norm,
                      const Q4STensor *w_di, const Q4STensor *w_down, const Q4STensor *w_inj,
                      const Q4STensor *w_up, int has_inject, uint64_t d_mixed_out, uint64_t d_inj_out) {
  int64_t n_embd = ctx->n_embd, hc = ctx->hc_count, hc_dim = ctx->hc_dim, lr = ctx->hc_lowrank;
  float inv_hc = 1.0f / (float)hc;
  CbufPack cp; uint64_t qva = 0;

  if (gpu_begin_kernel(ctx, QK_HC_NORM, (int64_t)n_tokens * hc, &cp, &qva)) return 1;
  cp_i64(&cp, n_embd); cp_i64(&cp, hc); cp_f32(&cp, ctx->rms_eps);
  cp_view(&cp, d_res_in, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, d_w_norm, hc_dim);
  cp_view(&cp, ctx->d_hc_xn, (int64_t)n_tokens * hc_dim);
  gpu_commit_kernel(ctx, qva);

  if (has_inject && w_di && w_di->present) {
    int64_t stride = lr + hc;
    if (run_mm(ctx, w_di, ctx->d_hc_xn, 0, ctx->d_hc_down_buf, 0, n_tokens, inv_hc, 0)) return 1;
    int64_t tot = (int64_t)n_tokens * stride;
    if (gpu_begin_kernel(ctx, QK_HC_SILU_SPLIT, tot, &cp, &qva)) return 1;
    cp_i64(&cp, tot); cp_i64(&cp, stride); cp_i64(&cp, lr); cp_i64(&cp, hc); cp_i64(&cp, 1);
    cp_view(&cp, ctx->d_hc_down_buf, tot);
    cp_view(&cp, ctx->d_hc_lo, (int64_t)n_tokens * lr);
    cp_view(&cp, d_inj_out, (int64_t)n_tokens * hc);
    gpu_commit_kernel(ctx, qva);
  } else {
    if (run_mm(ctx, w_down, ctx->d_hc_xn, 0, ctx->d_hc_down_buf, 0, n_tokens, inv_hc, 0)) return 1;
    int64_t tot = (int64_t)n_tokens * lr;
    if (gpu_begin_kernel(ctx, QK_HC_SILU_SPLIT, tot, &cp, &qva)) return 1;
    cp_i64(&cp, tot); cp_i64(&cp, lr); cp_i64(&cp, lr); cp_i64(&cp, hc); cp_i64(&cp, 0);
    cp_view(&cp, ctx->d_hc_down_buf, tot);
    cp_view(&cp, ctx->d_hc_lo, tot);
    cp_view(&cp, ctx->d_hc_inject, (int64_t)n_tokens * hc);
    gpu_commit_kernel(ctx, qva);
    if (has_inject && w_inj && w_inj->present) {
      if (run_mm(ctx, w_inj, ctx->d_hc_xn, 0, d_inj_out, 0, n_tokens, inv_hc, 0)) return 1;
    }
  }

  if (run_mm(ctx, w_up, ctx->d_hc_lo, 0, ctx->d_hc_gate, 0, n_tokens, 1.0f, 0)) return 1;

  int64_t mix_tot = (int64_t)n_tokens * n_embd;
  if (gpu_begin_kernel(ctx, QK_HC_MIX_GATE, mix_tot, &cp, &qva)) return 1;
  cp_i64(&cp, mix_tot); cp_i64(&cp, n_embd); cp_i64(&cp, hc);
  cp_view(&cp, ctx->d_hc_xn, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, ctx->d_hc_gate, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, d_mixed_out, mix_tot);
  gpu_commit_kernel(ctx, qva);
  return 0;
}

static int run_hc_combine(Q4SiliconCtx *ctx, int n_tokens, uint64_t d_res_in,
                          uint64_t d_inj, uint64_t d_block_out, uint64_t d_res_out) {
  int64_t n_embd = ctx->n_embd, hc = ctx->hc_count;
  int64_t tot = (int64_t)n_tokens * hc * n_embd;
  CbufPack cp; uint64_t qva = 0;
  if (gpu_begin_kernel(ctx, QK_HC_COMBINE, tot, &cp, &qva)) return 1;
  cp_i64(&cp, tot); cp_i64(&cp, n_embd); cp_i64(&cp, hc);
  cp_view(&cp, d_res_in, tot);
  cp_view(&cp, d_inj, (int64_t)n_tokens * hc);
  cp_view(&cp, d_block_out, (int64_t)n_tokens * n_embd);
  cp_view(&cp, d_res_out, tot);
  gpu_commit_kernel(ctx, qva);
  return 0;
}

static int run_ple_block(Q4SiliconCtx *ctx, const Q4SLayer *L, int n_tokens,
                         uint64_t d_res_in, uint64_t d_res_out) {
  int64_t n_embd = ctx->n_embd, hc = ctx->hc_count, hc_dim = ctx->hc_dim;
  CbufPack cp; uint64_t qva = 0;

  if (run_mm(ctx, &L->ple_key, ctx->d_ple_emb, 0, ctx->d_ple_key_raw, 0, n_tokens, 1.0f, 0)) return 1;
  if (run_mm(ctx, &L->ple_value, ctx->d_ple_emb, 0, ctx->d_ple_val, 0, n_tokens, 1.0f, 0)) return 1;

  if (gpu_begin_kernel(ctx, QK_HC_NORM, (int64_t)n_tokens * hc, &cp, &qva)) return 1;
  cp_i64(&cp, n_embd); cp_i64(&cp, hc); cp_f32(&cp, ctx->rms_eps);
  cp_view(&cp, ctx->d_ple_key_raw, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, L->ple_norm_key, hc_dim);
  cp_view(&cp, ctx->d_ple_key_norm, (int64_t)n_tokens * hc_dim);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_HC_NORM, (int64_t)n_tokens * hc, &cp, &qva)) return 1;
  cp_i64(&cp, n_embd); cp_i64(&cp, hc); cp_f32(&cp, ctx->rms_eps);
  cp_view(&cp, d_res_in, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, L->ple_norm_query, hc_dim);
  cp_view(&cp, ctx->d_ple_q_norm, (int64_t)n_tokens * hc_dim);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_PLE_GATE, (int64_t)n_tokens * hc, &cp, &qva)) return 1;
  cp_i64(&cp, n_embd); cp_i64(&cp, hc);
  cp_view(&cp, ctx->d_ple_key_norm, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, ctx->d_ple_q_norm, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, ctx->d_ple_val, (int64_t)n_tokens * n_embd);
  cp_view(&cp, ctx->d_ple_gated, (int64_t)n_tokens * hc_dim);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_HC_NORM, (int64_t)n_tokens * hc, &cp, &qva)) return 1;
  cp_i64(&cp, n_embd); cp_i64(&cp, hc); cp_f32(&cp, ctx->rms_eps);
  cp_view(&cp, ctx->d_ple_gated, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, L->ple_norm_conv, hc_dim);
  cp_view(&cp, ctx->d_ple_conv_in, (int64_t)n_tokens * hc_dim);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_PLE_CONV_RESIDUAL, hc_dim, &cp, &qva)) return 1;
  cp_i64(&cp, hc_dim); cp_i64(&cp, n_tokens); cp_i64(&cp, 0);
  cp_view(&cp, ctx->d_ple_conv_in, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, L->ple_conv1d, hc_dim * 4);
  cp_view(&cp, ctx->d_ple_conv_hist, hc_dim * 9);
  cp_view(&cp, ctx->d_ple_conv_hist, hc_dim * 9);
  cp_view(&cp, d_res_in, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, ctx->d_ple_gated, (int64_t)n_tokens * hc_dim);
  cp_view(&cp, d_res_out, (int64_t)n_tokens * hc_dim);
  gpu_commit_kernel(ctx, qva);
  return 0;
}

static int run_gdn_layer(Q4SiliconCtx *ctx, const Q4SLayer *L, int n_tokens,
                         uint64_t d_cur_in, uint64_t d_out) {
  int64_t n_kh = ctx->ssm_group_count, n_vh = ctx->ssm_dt_rank, hd = ctx->ssm_state_size;
  int64_t key_dim = n_kh * hd, val_dim = n_vh * hd, conv_dim = 2 * key_dim + val_dim;
  int qkv_merged = L->attn_qkv_gate.present;
  int64_t qkv_stride = qkv_merged ? (conv_dim + val_dim) : conv_dim;
  uint64_t z_buf = qkv_merged ? ctx->d_qkv_buf : ctx->d_z_buf;
  int64_t z_stride = qkv_merged ? (conv_dim + val_dim) : val_dim;
  int64_t z_off = qkv_merged ? conv_dim : 0;

  if (qkv_merged) {
    if (run_mm(ctx, &L->attn_qkv_gate, d_cur_in, 0, ctx->d_qkv_buf, 0, n_tokens, 1.0f, 0)) return 1;
  } else {
    if (run_mm(ctx, &L->attn_qkv, d_cur_in, 0, ctx->d_qkv_buf, 0, n_tokens, 1.0f, 0)) return 1;
    if (run_mm(ctx, &L->attn_gate, d_cur_in, 0, ctx->d_z_buf, 0, n_tokens, 1.0f, 0)) return 1;
  }

  int ba_merged = L->ssm_beta_alpha.present;
  int64_t ba_stride = ba_merged ? (2 * n_vh) : n_vh;
  int64_t alpha_off = ba_merged ? n_vh : 0;
  if (ba_merged) {
    if (run_mm(ctx, &L->ssm_beta_alpha, d_cur_in, 0, ctx->d_ba_buf, 0, n_tokens, 1.0f, 0)) return 1;
  } else {
    if (run_mm(ctx, &L->ssm_beta, d_cur_in, 0, ctx->d_ba_buf, 0, n_tokens, 1.0f, 0)) return 1;
    if (run_mm(ctx, &L->ssm_alpha, d_cur_in, 0, ctx->d_alpha_buf, 0, n_tokens, 1.0f, 0)) return 1;
  }

  int rs = L->recr_slot;
  uint64_t ch_elems = (uint64_t)conv_dim * 3ULL;
  uint64_t st_elems = (uint64_t)n_vh * (uint64_t)hd * (uint64_t)hd;
  uint64_t d_hist = ctx->d_gdn_conv_hist + (uint64_t)rs * ch_elems * 4ULL;
  uint64_t d_state = ctx->d_gdn_state + (uint64_t)rs * st_elems * 4ULL;

  CbufPack cp; uint64_t qva = 0;
  if (gpu_begin_kernel(ctx, QK_GDN_CONV_SILU, conv_dim, &cp, &qva)) return 1;
  cp_i64(&cp, conv_dim); cp_i64(&cp, qkv_stride); cp_i64(&cp, n_tokens); cp_i64(&cp, 0);
  cp_view(&cp, ctx->d_qkv_buf, (int64_t)n_tokens * qkv_stride);
  cp_view(&cp, L->ssm_conv1d, conv_dim * 4);
  cp_view(&cp, d_hist, (int64_t)ch_elems);
  cp_view(&cp, d_hist, (int64_t)ch_elems);
  cp_view(&cp, ctx->d_conv_out, (int64_t)n_tokens * conv_dim);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_GDN_L2NORM, (int64_t)n_tokens * 2 * n_kh, &cp, &qva)) return 1;
  cp_i64(&cp, 2 * n_kh); cp_i64(&cp, hd); cp_i64(&cp, conv_dim); cp_f32(&cp, ctx->rms_eps);
  cp_view(&cp, ctx->d_conv_out, (int64_t)n_tokens * conv_dim);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_GDN_RECURRENCE, n_vh, &cp, &qva)) return 1;
  cp_i64(&cp, n_kh); cp_i64(&cp, n_vh); cp_i64(&cp, hd); cp_i64(&cp, n_tokens);
  cp_i64(&cp, conv_dim); cp_i64(&cp, ba_stride); cp_i64(&cp, alpha_off);
  cp_i64(&cp, z_stride); cp_i64(&cp, z_off); cp_f32(&cp, ctx->rms_eps); cp_i64(&cp, 0);
  cp_view(&cp, ctx->d_conv_out, (int64_t)n_tokens * conv_dim);
  cp_view(&cp, ctx->d_ba_buf, (int64_t)n_tokens * ba_stride);
  cp_view(&cp, ctx->d_alpha_buf, (int64_t)n_tokens * n_vh);
  cp_i64(&cp, ba_merged ? 0 : 1);
  cp_view(&cp, z_buf, (int64_t)n_tokens * z_stride);
  cp_view(&cp, L->ssm_a, n_vh);
  cp_view(&cp, L->ssm_dt_bias, n_vh);
  cp_view(&cp, L->ssm_norm, hd);
  cp_view(&cp, d_state, (int64_t)st_elems);
  cp_view(&cp, d_state, (int64_t)st_elems);
  cp_view(&cp, ctx->d_gdn_out, (int64_t)n_tokens * val_dim);
  gpu_commit_kernel(ctx, qva);

  return run_mm(ctx, &L->ssm_out, ctx->d_gdn_out, 0, d_out, 0, n_tokens, 1.0f, 0);
}

static int run_qsa_layer(Q4SiliconCtx *ctx, const Q4SLayer *L, int n_tokens, int past_len,
                         uint64_t d_cur_in, uint64_t d_out) {
  int64_t n_head = ctx->n_head, n_head_kv = ctx->n_head_kv, hd = ctx->key_length;
  int64_t rope_dim = ctx->rope_dim, s1 = ctx->rope_s1, s2 = ctx->rope_s2;
  int64_t idx_heads = ctx->indexer_head_count, idx_dim = ctx->indexer_key_length;
  int64_t q_gate_dim = n_head * 2 * hd, kv_dim = n_head_kv * hd;
  int qkv_merged = L->attn_qkv.present;
  int64_t q_stride = qkv_merged ? (q_gate_dim + 2 * kv_dim) : q_gate_dim;
  int64_t k_stride = qkv_merged ? q_stride : kv_dim;
  int64_t k_off = qkv_merged ? q_gate_dim : 0;
  int64_t v_stride = qkv_merged ? q_stride : kv_dim;
  int64_t v_off = qkv_merged ? (q_gate_dim + kv_dim) : 0;
  uint64_t k_src = qkv_merged ? ctx->d_qkv_buf : ctx->d_attn_k_in;
  uint64_t v_src = qkv_merged ? ctx->d_qkv_buf : ctx->d_attn_v_in;

  if (qkv_merged) {
    if (run_mm(ctx, &L->attn_qkv, d_cur_in, 0, ctx->d_qkv_buf, 0, n_tokens, 1.0f, 0)) return 1;
  } else {
    if (run_mm(ctx, &L->attn_q, d_cur_in, 0, ctx->d_qkv_buf, 0, n_tokens, 1.0f, 0)) return 1;
    if (run_mm(ctx, &L->attn_k, d_cur_in, 0, ctx->d_attn_k_in, 0, n_tokens, 1.0f, 0)) return 1;
    if (run_mm(ctx, &L->attn_v, d_cur_in, 0, ctx->d_attn_v_in, 0, n_tokens, 1.0f, 0)) return 1;
  }

  int as = L->attn_slot;
  int64_t kv_cap = (int64_t)(ctx->max_ctx + Q4S_MAX_BATCH) * kv_dim;
  int64_t iraw_cap = (int64_t)(ctx->max_ctx + Q4S_MAX_BATCH) * idx_dim;
  int64_t ipool_cap = (int64_t)((ctx->max_ctx + Q4S_MAX_BATCH) / 4 + 4) * idx_dim;
  int64_t cpos_cap = (int64_t)(ctx->max_ctx + Q4S_MAX_BATCH) * 3;
  CbufPack cp; uint64_t qva = 0;

  if (gpu_begin_kernel(ctx, QK_ATTN_PREP_QKV, (int64_t)n_tokens * (n_head + n_head_kv), &cp, &qva)) return 1;
  cp_i64(&cp, n_head); cp_i64(&cp, n_head_kv); cp_i64(&cp, hd); cp_i64(&cp, rope_dim);
  cp_i64(&cp, s1); cp_i64(&cp, s2);
  cp_f32(&cp, ctx->rope_freq_base); cp_f32(&cp, ctx->rms_eps);
  cp_i64(&cp, q_stride); cp_i64(&cp, k_stride); cp_i64(&cp, k_off);
  cp_i64(&cp, v_stride); cp_i64(&cp, v_off); cp_i64(&cp, past_len);
  cp_view(&cp, ctx->d_qkv_buf, (int64_t)n_tokens * q_stride);
  cp_view(&cp, k_src, (int64_t)n_tokens * k_stride);
  cp_view(&cp, v_src, (int64_t)n_tokens * v_stride);
  cp_view(&cp, L->attn_q_norm, hd);
  cp_view(&cp, L->attn_k_norm, hd);
  cp_view(&cp, ctx->d_pos3d, (int64_t)n_tokens * 3 + 4);
  cp_view(&cp, ctx->d_attn_q, (int64_t)n_tokens * n_head * hd);
  cp_view(&cp, ctx->d_attn_gate, (int64_t)n_tokens * n_head * hd);
  cp_view(&cp, ctx->d_kv_k[as], kv_cap);
  cp_view(&cp, ctx->d_kv_v[as], kv_cap);
  gpu_commit_kernel(ctx, qva);

  if (L->indexer_k_proj.present) {
    if (run_mm(ctx, &L->indexer_k_proj, d_cur_in, 0, ctx->d_idx_k_raw_in, 0, n_tokens, 1.0f, 0)) return 1;
    int write_pos = (as == 0) ? 1 : 0;
    int64_t st_tot = (int64_t)n_tokens * idx_dim;
    if (gpu_begin_kernel(ctx, QK_QSA_STORE_K, st_tot, &cp, &qva)) return 1;
    cp_i64(&cp, st_tot); cp_i64(&cp, idx_dim); cp_i64(&cp, past_len); cp_i64(&cp, write_pos);
    cp_view(&cp, ctx->d_idx_k_raw_in, st_tot);
    cp_view(&cp, ctx->d_pos3d, (int64_t)n_tokens * 3 + 4);
    cp_view(&cp, ctx->d_idx_k_raw[as], iraw_cap);
    cp_view(&cp, ctx->d_cell_pos3d, cpos_cap);
    gpu_commit_kernel(ctx, qva);

    int b0 = past_len / 4;
    int b1 = (past_len + n_tokens) / 4;
    int n_new = b1 - b0;
    if (n_new > 0) {
      if (gpu_begin_kernel(ctx, QK_QSA_POOL_BLOCKS, n_new, &cp, &qva)) return 1;
      cp_i64(&cp, b0); cp_i64(&cp, idx_dim); cp_i64(&cp, rope_dim); cp_i64(&cp, s1); cp_i64(&cp, s2);
      cp_f32(&cp, ctx->rope_freq_base); cp_f32(&cp, ctx->rms_eps);
      cp_view(&cp, ctx->d_idx_k_raw[as], iraw_cap);
      cp_view(&cp, L->indexer_k_norm, idx_dim);
      cp_view(&cp, ctx->d_pos3d, (int64_t)n_tokens * 3 + 4);
      cp_view(&cp, ctx->d_cell_pos3d, cpos_cap);
      cp_view(&cp, ctx->d_idx_k_pool[as], ipool_cap);
      gpu_commit_kernel(ctx, qva);
    }
  }

  int max_keep = (int)(ctx->indexer_top_k / 4);
  int max_seq = past_len + n_tokens;
  int force_dense = (L->compress_ratio <= 1) ? 1 : 0;
  int need_sparse = (!force_dense && L->indexer_q_proj.present && ((max_seq / 4) > max_keep));
  if (need_sparse) {
    if (run_mm(ctx, &L->indexer_q_proj, d_cur_in, 0, ctx->d_idx_q_raw, 0, n_tokens, 1.0f, 0)) return 1;
    if (gpu_begin_kernel(ctx, QK_QSA_PREP_Q, (int64_t)n_tokens * idx_heads, &cp, &qva)) return 1;
    cp_i64(&cp, idx_heads); cp_i64(&cp, idx_dim); cp_i64(&cp, rope_dim); cp_i64(&cp, s1); cp_i64(&cp, s2);
    cp_f32(&cp, ctx->rope_freq_base); cp_f32(&cp, ctx->rms_eps);
    cp_view(&cp, ctx->d_idx_q_raw, (int64_t)n_tokens * idx_heads * idx_dim);
    cp_view(&cp, L->indexer_q_norm, idx_dim);
    cp_view(&cp, ctx->d_pos3d, (int64_t)n_tokens * 3 + 4);
    cp_view(&cp, ctx->d_idx_q_rot, (int64_t)n_tokens * idx_heads * idx_dim);
    gpu_commit_kernel(ctx, qva);

    int max_blocks = max_seq / 4;
    int btiles = (max_blocks + 3) / 4;
    if (btiles < 1) btiles = 1;
    if (gpu_begin_kernel(ctx, QK_QSA_SCORE_BLOCKS, (int64_t)n_tokens * btiles, &cp, &qva)) return 1;
    cp_i64(&cp, btiles); cp_i64(&cp, ctx->score_stride); cp_i64(&cp, past_len);
    cp_i64(&cp, idx_heads); cp_i64(&cp, idx_dim);
    cp_view(&cp, ctx->d_idx_q_rot, (int64_t)n_tokens * idx_heads * idx_dim);
    cp_view(&cp, ctx->d_pos3d, (int64_t)n_tokens * 3 + 4);
    cp_view(&cp, ctx->d_idx_k_pool[as], ipool_cap);
    cp_view(&cp, ctx->d_qsa_scores, (int64_t)n_tokens * ctx->score_stride);
    gpu_commit_kernel(ctx, qva);
  }

  if (gpu_begin_kernel(ctx, QK_QSA_SELECT_TOPK, n_tokens, &cp, &qva)) return 1;
  cp_i64(&cp, past_len); cp_i64(&cp, (force_dense || !need_sparse) ? 1 : 0);
  cp_i64(&cp, max_keep); cp_i64(&cp, ctx->score_stride); cp_i64(&cp, ctx->sel_stride);
  cp_view(&cp, ctx->d_pos3d, (int64_t)n_tokens * 3 + 4);
  cp_view(&cp, ctx->d_qsa_scores, (int64_t)n_tokens * ctx->score_stride);
  cp_view(&cp, ctx->d_sel_indices, (int64_t)n_tokens * ctx->sel_stride);
  cp_view(&cp, ctx->d_sel_counts, n_tokens);
  gpu_commit_kernel(ctx, qva);

  int n_splits = (n_tokens == 1) ? Q4S_ATTN_SPLITS : 4;
  if (gpu_begin_kernel(ctx, QK_ATTN_GQA_SK, (int64_t)n_tokens * n_head * n_splits, &cp, &qva)) return 1;
  cp_i64(&cp, n_head); cp_i64(&cp, n_head_kv); cp_i64(&cp, hd);
  cp_i64(&cp, n_splits); cp_i64(&cp, ctx->sel_stride);
  cp_view(&cp, ctx->d_attn_q, (int64_t)n_tokens * n_head * hd);
  cp_view(&cp, ctx->d_kv_k[as], kv_cap);
  cp_view(&cp, ctx->d_kv_v[as], kv_cap);
  cp_view(&cp, ctx->d_sel_indices, (int64_t)n_tokens * ctx->sel_stride);
  cp_view(&cp, ctx->d_sel_counts, n_tokens);
  cp_view(&cp, ctx->d_sk_max, (int64_t)n_tokens * n_head * n_splits);
  cp_view(&cp, ctx->d_sk_sum, (int64_t)n_tokens * n_head * n_splits);
  cp_view(&cp, ctx->d_sk_out, (int64_t)n_tokens * n_head * n_splits * hd);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_ATTN_SK_REDUCE, (int64_t)n_tokens * n_head, &cp, &qva)) return 1;
  cp_i64(&cp, hd); cp_i64(&cp, n_splits);
  cp_view(&cp, ctx->d_sk_max, (int64_t)n_tokens * n_head * n_splits);
  cp_view(&cp, ctx->d_sk_sum, (int64_t)n_tokens * n_head * n_splits);
  cp_view(&cp, ctx->d_sk_out, (int64_t)n_tokens * n_head * n_splits * hd);
  cp_view(&cp, ctx->d_attn_gate, (int64_t)n_tokens * n_head * hd);
  cp_view(&cp, ctx->d_attn_cur, (int64_t)n_tokens * n_head * hd);
  gpu_commit_kernel(ctx, qva);

  return run_mm(ctx, &L->attn_output, ctx->d_attn_cur, 0, d_out, 0, n_tokens, 1.0f, 0);
}

/* Ch. 96 decayed-heat VRAM cache lookup / miss DMA staging for Tier-1 offloaded MoE layers */
static int stage_offloaded_experts(Q4SiliconCtx *ctx, int il, const Q4STensor *g_ten,
                                   const Q4STensor *u_ten, const Q4STensor *d_ten,
                                   int merged_gu, const int32_t *eids, int n_sel,
                                   uint64_t g_exp_b, uint64_t u_exp_b, uint64_t d_exp_b) {
  ctx->cache_step++;
  if ((ctx->cache_step & 31U) == 0 && ctx->cache_cap > 0) {
    for (uint32_t s = 0; s < ctx->cache_cap; s++) ctx->cache[s].heat >>= 1;
  }

  for (int i = 0; i < n_sel; i++) {
    int32_t eid = eids[i];
    if (eid < 0 || eid >= (int32_t)ctx->n_expert) eid = 0;
    uint64_t dst_g = ctx->d_exp_stage_gu   + (uint64_t)i * g_exp_b;
    uint64_t dst_u = ctx->d_exp_stage_up   + (uint64_t)i * u_exp_b;
    uint64_t dst_d = ctx->d_exp_stage_down + (uint64_t)i * d_exp_b;

    int hit = -1;
    for (uint32_t s = 0; s < ctx->cache_cap; s++) {
      if (ctx->cache[s].valid && ctx->cache[s].layer == il && ctx->cache[s].exp_id == eid) {
        hit = (int)s;
        break;
      }
    }
    if (hit >= 0) {
      ctx->cache_hits++;
      if (ctx->cache[hit].heat < 0x7FFFFFFFU) ctx->cache[hit].heat += 8U;
      if (gpu_cmd_dma_copy(ctx, dst_g, ctx->cache[hit].gate_va, g_exp_b)) return 1;
      if (!merged_gu && gpu_cmd_dma_copy(ctx, dst_u, ctx->cache[hit].up_va, u_exp_b)) return 1;
      if (gpu_cmd_dma_copy(ctx, dst_d, ctx->cache[hit].down_va, d_exp_b)) return 1;
    } else {
      ctx->cache_misses++;
      uint64_t src_g = g_ten->host_gpu_va + (uint64_t)eid * g_exp_b;
      uint64_t src_u = (!merged_gu) ? (u_ten->host_gpu_va + (uint64_t)eid * u_exp_b) : 0;
      uint64_t src_d = d_ten->host_gpu_va + (uint64_t)eid * d_exp_b;
      if (ctx->cache_cap > 0) {
        uint32_t vic = 0;
        for (uint32_t s = 0; s < ctx->cache_cap; s++) {
          if (!ctx->cache[s].valid) { vic = s; break; }
          if (ctx->cache[s].heat < ctx->cache[vic].heat) vic = s;
        }
        ctx->cache[vic].valid = 1;
        ctx->cache[vic].layer = il;
        ctx->cache[vic].exp_id = eid;
        ctx->cache[vic].heat = 8U;
        if (gpu_cmd_dma_copy(ctx, ctx->cache[vic].gate_va, src_g, g_exp_b)) return 1;
        if (gpu_cmd_dma_copy(ctx, dst_g, ctx->cache[vic].gate_va, g_exp_b)) return 1;
        if (!merged_gu) {
          if (gpu_cmd_dma_copy(ctx, ctx->cache[vic].up_va, src_u, u_exp_b)) return 1;
          if (gpu_cmd_dma_copy(ctx, dst_u, ctx->cache[vic].up_va, u_exp_b)) return 1;
        }
        if (gpu_cmd_dma_copy(ctx, ctx->cache[vic].down_va, src_d, d_exp_b)) return 1;
        if (gpu_cmd_dma_copy(ctx, dst_d, ctx->cache[vic].down_va, d_exp_b)) return 1;
      } else {
        if (gpu_cmd_dma_copy(ctx, dst_g, src_g, g_exp_b)) return 1;
        if (!merged_gu && gpu_cmd_dma_copy(ctx, dst_u, src_u, u_exp_b)) return 1;
        if (gpu_cmd_dma_copy(ctx, dst_d, src_d, d_exp_b)) return 1;
      }
    }
  }
  return 0;
}

static int run_moe_layer(Q4SiliconCtx *ctx, const Q4SLayer *L, int il, int n_tokens,
                         uint64_t d_cur_in, uint64_t d_out) {
  int64_t n_embd = ctx->n_embd, n_exp = ctx->n_expert, n_used = ctx->n_expert_used, n_ff_ex = ctx->n_ff_exp;
  CbufPack cp; uint64_t qva = 0;

  if (run_mm(ctx, &L->ffn_gate_inp, d_cur_in, 0, ctx->d_moe_logits, 0, n_tokens, 1.0f, 0)) return 1;

  if (gpu_begin_kernel(ctx, QK_MOE_ROUTER, n_tokens, &cp, &qva)) return 1;
  cp_i64(&cp, n_exp); cp_i64(&cp, n_used); cp_f32(&cp, ctx->expert_weights_scale);
  cp_view(&cp, ctx->d_moe_logits, (int64_t)n_tokens * n_exp);
  cp_view(&cp, ctx->d_moe_ids, (int64_t)n_tokens * n_used);
  cp_view(&cp, ctx->d_moe_wts, (int64_t)n_tokens * n_used);
  gpu_commit_kernel(ctx, qva);

  int has_shexp = L->ffn_up_shexp.present ? 1 : 0;
  if (has_shexp) {
    int64_t n_ff_sh = L->ffn_up_shexp.rows;
    if (run_mm(ctx, &L->ffn_gate_shexp, d_cur_in, 0, ctx->d_shexp_gate, 0, n_tokens, 1.0f, 0)) return 1;
    if (run_mm(ctx, &L->ffn_up_shexp, d_cur_in, 0, ctx->d_shexp_up, 0, n_tokens, 1.0f, 0)) return 1;
    int64_t tot_sh = (int64_t)n_tokens * n_ff_sh;
    if (gpu_begin_kernel(ctx, QK_SWIGLU_MUL, tot_sh, &cp, &qva)) return 1;
    cp_i64(&cp, tot_sh);
    cp_view(&cp, ctx->d_shexp_gate, tot_sh);
    cp_view(&cp, ctx->d_shexp_up, tot_sh);
    cp_view(&cp, ctx->d_shexp_mid, tot_sh);
    gpu_commit_kernel(ctx, qva);
    if (run_mm(ctx, &L->ffn_down_shexp, ctx->d_shexp_mid, 0, ctx->d_shexp_out, 0, n_tokens, 1.0f, 0)) return 1;
    if (run_mm(ctx, &L->ffn_gate_inp_shexp, d_cur_in, 0, ctx->d_shexp_inpg, 0, n_tokens, 1.0f, 0)) return 1;
  }

  int merged_gu = L->ffn_gate_up_exps.present ? 1 : 0;
  const Q4STensor *g_ten = merged_gu ? &L->ffn_gate_up_exps : &L->ffn_gate_exps;
  const Q4STensor *u_ten = merged_gu ? &L->ffn_gate_up_exps : &L->ffn_up_exps;
  const Q4STensor *d_ten = &L->ffn_down_exps;

  if (!L->moe_offloaded) {
    /* Tier-0 100% GDDR6X VRAM fast path: ZERO host readback, ZERO staging DMA! */
    int64_t gu_groups = (int64_t)n_tokens * n_used * ((n_ff_ex + 15) / 16);
    if (gpu_begin_kernel(ctx, QK_MOE_UP_GATE, gu_groups, &cp, &qva)) return 1;
    cp_i64(&cp, n_used); cp_i64(&cp, n_embd); cp_i64(&cp, n_ff_ex); cp_i64(&cp, merged_gu);
    cp_i64(&cp, (int64_t)g_ten->qtype); cp_i64(&cp, g_ten->row_bytes);
    cp_i64(&cp, (int64_t)u_ten->qtype); cp_i64(&cp, u_ten->row_bytes);
    cp_view(&cp, g_ten->vram_va, g_ten->u16_count);
    cp_view(&cp, u_ten->vram_va, u_ten->u16_count);
    cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
    cp_view(&cp, ctx->d_moe_ids, (int64_t)n_tokens * n_used);
    cp_view(&cp, d_cur_in, (int64_t)n_tokens * n_embd);
    cp_view(&cp, ctx->d_moe_hidden, (int64_t)n_tokens * n_used * n_ff_ex);
    gpu_commit_kernel(ctx, qva);

    int64_t down_groups = (int64_t)n_tokens * ((n_embd + 15) / 16);
    if (gpu_begin_kernel(ctx, QK_MOE_DOWN_ACCUM, down_groups, &cp, &qva)) return 1;
    cp_i64(&cp, n_used); cp_i64(&cp, n_embd); cp_i64(&cp, n_ff_ex);
    cp_i64(&cp, (int64_t)d_ten->qtype); cp_i64(&cp, d_ten->row_bytes); cp_i64(&cp, has_shexp);
    cp_view(&cp, d_ten->vram_va, d_ten->u16_count);
    cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
    cp_view(&cp, ctx->d_moe_ids, (int64_t)n_tokens * n_used);
    cp_view(&cp, ctx->d_moe_wts, (int64_t)n_tokens * n_used);
    cp_view(&cp, ctx->d_moe_hidden, (int64_t)n_tokens * n_used * n_ff_ex);
    cp_view(&cp, ctx->d_shexp_out, (int64_t)n_tokens * n_embd);
    cp_view(&cp, ctx->d_shexp_inpg, n_tokens);
    cp_view(&cp, d_out, (int64_t)n_tokens * n_embd);
    gpu_commit_kernel(ctx, qva);
    return 0;
  }

  /* Tier-1 Hybrid Streaming + Ch. 96 Decayed-Heat VRAM Cache (chunks of <= 4 tokens!) */
  uint64_t g_exp_b = (uint64_t)(merged_gu ? (2 * n_ff_ex) : n_ff_ex) * (uint64_t)g_ten->row_bytes;
  uint64_t u_exp_b = merged_gu ? 0ULL : ((uint64_t)n_ff_ex * (uint64_t)u_ten->row_bytes);
  uint64_t d_exp_b = (uint64_t)n_embd * (uint64_t)d_ten->row_bytes;

  int32_t all_eids[Q4S_MAX_BATCH * 16];
  if (gpu_download_cpu(ctx, all_eids, ctx->d_moe_ids, (uint64_t)n_tokens * (uint64_t)n_used * 4ULL)) return 1;

  for (int t0 = 0; t0 < n_tokens; t0 += 4) {
    int sub_t = (t0 + 4 <= n_tokens) ? 4 : (n_tokens - t0);
    int n_sel = sub_t * (int)n_used;
    if (stage_offloaded_experts(ctx, il, g_ten, u_ten, d_ten, merged_gu,
                                all_eids + t0 * (int)n_used, n_sel,
                                g_exp_b, u_exp_b, d_exp_b)) return 1;

    uint64_t u_va = merged_gu ? ctx->d_exp_stage_gu : ctx->d_exp_stage_up;
    int64_t u_cnt = (int64_t)(((uint64_t)n_sel * (merged_gu ? g_exp_b : u_exp_b)) / 2ULL);

    if (gpu_begin_kernel(ctx, QK_MOE_UP_GATE, (int64_t)sub_t * n_used * ((n_ff_ex + 15) / 16), &cp, &qva)) return 1;
    cp_i64(&cp, n_used); cp_i64(&cp, n_embd); cp_i64(&cp, n_ff_ex); cp_i64(&cp, merged_gu);
    cp_i64(&cp, (int64_t)g_ten->qtype); cp_i64(&cp, g_ten->row_bytes);
    cp_i64(&cp, (int64_t)u_ten->qtype); cp_i64(&cp, u_ten->row_bytes);
    cp_view(&cp, ctx->d_exp_stage_gu, (int64_t)(((uint64_t)n_sel * g_exp_b) / 2ULL));
    cp_view(&cp, u_va, u_cnt);
    cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
    cp_view(&cp, ctx->d_exp_remap_ids, n_sel);
    cp_view(&cp, d_cur_in + (uint64_t)t0 * (uint64_t)n_embd * 4ULL, (int64_t)sub_t * n_embd);
    cp_view(&cp, ctx->d_moe_hidden + (uint64_t)t0 * (uint64_t)(n_used * n_ff_ex) * 4ULL, (int64_t)sub_t * n_used * n_ff_ex);
    gpu_commit_kernel(ctx, qva);

    if (gpu_begin_kernel(ctx, QK_MOE_DOWN_ACCUM, (int64_t)sub_t * ((n_embd + 15) / 16), &cp, &qva)) return 1;
    cp_i64(&cp, n_used); cp_i64(&cp, n_embd); cp_i64(&cp, n_ff_ex);
    cp_i64(&cp, (int64_t)d_ten->qtype); cp_i64(&cp, d_ten->row_bytes); cp_i64(&cp, has_shexp);
    cp_view(&cp, ctx->d_exp_stage_down, (int64_t)(((uint64_t)n_sel * d_exp_b) / 2ULL));
    cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
    cp_view(&cp, ctx->d_exp_remap_ids, n_sel);
    cp_view(&cp, ctx->d_moe_wts + (uint64_t)t0 * (uint64_t)n_used * 4ULL, (int64_t)sub_t * n_used);
    cp_view(&cp, ctx->d_moe_hidden + (uint64_t)t0 * (uint64_t)(n_used * n_ff_ex) * 4ULL, (int64_t)sub_t * n_used * n_ff_ex);
    cp_view(&cp, ctx->d_shexp_out + (uint64_t)t0 * (uint64_t)n_embd * 4ULL, (int64_t)sub_t * n_embd);
    cp_view(&cp, ctx->d_shexp_inpg + (uint64_t)t0 * 4ULL, sub_t);
    cp_view(&cp, d_out + (uint64_t)t0 * (uint64_t)n_embd * 4ULL, (int64_t)sub_t * n_embd);
    gpu_commit_kernel(ctx, qva);
  }
  return 0;
}

static int run_single_trunk_layer(Q4SiliconCtx *ctx, int il, int n_tokens, int past_len,
                                  uint64_t *io_cur, uint64_t *io_alt) {
  const Q4SLayer *L = &ctx->layers[il];
  uint64_t res_in = *io_cur, res_tmp = *io_alt;

  if (L->is_ple) {
    if (run_ple_block(ctx, L, n_tokens, res_in, res_tmp)) return 1;
    uint64_t sw = res_in; res_in = res_tmp; res_tmp = sw;
  }

  if (run_hc_mix(ctx, n_tokens, res_in, L->hc_attn_norm,
                 &L->hc_attn_down_inject, &L->hc_attn_down, &L->hc_attn_inject,
                 &L->hc_attn_up, 1, ctx->d_cur, ctx->d_hc_inject)) return 1;

  if (L->is_recurrent) {
    if (run_gdn_layer(ctx, L, n_tokens, ctx->d_cur, ctx->d_sub_out)) return 1;
  } else {
    if (run_qsa_layer(ctx, L, n_tokens, past_len, ctx->d_cur, ctx->d_sub_out)) return 1;
  }

  if (run_hc_combine(ctx, n_tokens, res_in, ctx->d_hc_inject, ctx->d_sub_out, res_tmp)) return 1;
  res_in = res_tmp;
  res_tmp = (res_in == ctx->d_res_a) ? ctx->d_res_b : ctx->d_res_a;

  if (run_hc_mix(ctx, n_tokens, res_in, L->hc_ffn_norm,
                 &L->hc_ffn_down_inject, &L->hc_ffn_down, &L->hc_ffn_inject,
                 &L->hc_ffn_up, 1, ctx->d_cur, ctx->d_hc_inject)) return 1;

  if (run_moe_layer(ctx, L, il, n_tokens, ctx->d_cur, ctx->d_sub_out)) return 1;

  if (run_hc_combine(ctx, n_tokens, res_in, ctx->d_hc_inject, ctx->d_sub_out, res_tmp)) return 1;
  *io_cur = res_tmp;
  *io_alt = res_in;
  return 0;
}

static int gather_and_upload_ple(Q4SiliconCtx *ctx, const int32_t *tokens, int n_tokens) {
  if (!ctx->ple_table.present || ctx->ple_layer < 0) return 0;
  int64_t n_gram = ctx->ple_ngram_size;
  int64_t hist_len = n_gram - 1;
  int64_t per_gram = ctx->ple_heads_per_ngram;
  int64_t hdim = ctx->ple_head_dim;
  int32_t eos = ctx->ple_eos_token_id;

  int32_t prev_flat[Q4S_MAX_BATCH * Q4S_MAX_PLE_NGRAM];
  for (int t = 0; t < n_tokens; t++) {
    for (int k = 0; k < hist_len; k++) prev_flat[t * hist_len + k] = ctx->ple_prev[k];
    for (int k = 0; k + 1 < hist_len; k++) ctx->ple_prev[k] = ctx->ple_prev[k + 1];
    if (hist_len > 0) ctx->ple_prev[hist_len - 1] = tokens[t];
  }

  float *ple_host = ctx->ple_host_buf;
  uint64_t rb = (uint64_t)ctx->ple_table.row_bytes;
  for (int t = 0; t < n_tokens; t++) {
    int64_t ctok[Q4S_MAX_PLE_NGRAM];
    ctok[0] = (int64_t)tokens[t];
    int cut = 0;
    for (int64_t s = 1; s < n_gram; s++) {
      int32_t pt = cut ? -1 : prev_flat[t * hist_len + (hist_len - s)];
      if (pt < 0 || pt == eos || pt >= ctx->n_vocab) cut = 1;
      ctok[s] = cut ? (int64_t)eos : (int64_t)pt;
    }
    for (int64_t n = 2; n <= n_gram; n++) {
      uint64_t mixed = (uint64_t)ctok[0] * ctx->ple_multipliers[0];
      for (int64_t j = 1; j < n; j++) mixed ^= (uint64_t)ctok[j] * ctx->ple_multipliers[j];
      int64_t base = (n - 2) * per_gram;
      for (int64_t gh = 0; gh < per_gram; gh++) {
        int64_t hi = base + gh;
        uint64_t row = (mixed % ctx->ple_head_vocab_sizes[hi]) + ctx->ple_head_offsets[hi];
        if ((int64_t)row >= ctx->ple_rows) return 1;
        const uint8_t *src = ctx->ple_table.host_ptr + row * rb;
        float *dst = ple_host + (size_t)t * (size_t)ctx->n_embd + (size_t)hi * (size_t)hdim;
        if (dequant_row_f32(ctx->ple_table.qtype, src, dst, hdim) != 0) return 1;
        if (ctx->ple_embd_scale != 1.0f) {
          for (int64_t d = 0; d < hdim; d++) dst[d] *= ctx->ple_embd_scale;
        }
      }
    }
  }
  return gpu_upload_cpu(ctx, ctx->d_ple_emb, ple_host, (uint64_t)n_tokens * (uint64_t)ctx->n_embd * 4ULL);
}

static int run_trunk_batch(Q4SiliconCtx *ctx, const int32_t *tokens, int n_tokens, int compute_logits) {
  if (!ctx || !ctx->ready || n_tokens <= 0 || n_tokens > Q4S_MAX_BATCH) return 1;
  if (ctx->pos + n_tokens > ctx->max_ctx) return 1;

  int32_t pos_host[Q4S_MAX_BATCH * 3 + 4];
  s_zero(pos_host, sizeof(pos_host));
  for (int i = 0; i < n_tokens; i++) {
    int32_t p = ctx->mrope_pos + i;
    pos_host[i * 3 + 0] = p;
    pos_host[i * 3 + 1] = p;
    pos_host[i * 3 + 2] = p;
  }
  if (n_tokens == 1) pos_host[3] = ctx->pos;

  if (gpu_upload_cpu(ctx, ctx->d_tok_ids, tokens, (uint64_t)n_tokens * 4ULL)) return 1;
  if (gpu_upload_cpu(ctx, ctx->d_pos3d, pos_host, (uint64_t)(n_tokens * 3 + 4) * 4ULL)) return 1;

  /* Step 1: Fused Embedding + 4-stream HC init */
  CbufPack cp; uint64_t qva = 0;
  int64_t emb_items = (int64_t)n_tokens * (ctx->n_embd / 8);
  if (gpu_begin_kernel(ctx, QK_EMBED_HC_INIT, emb_items, &cp, &qva)) return 1;
  cp_i64(&cp, n_tokens); cp_i64(&cp, (int64_t)ctx->tok_embd.qtype);
  cp_i64(&cp, ctx->n_embd); cp_i64(&cp, ctx->hc_count);
  cp_i64(&cp, ctx->tok_embd.row_bytes); cp_i64(&cp, 0);
  cp_view(&cp, ctx->d_tok_ids, n_tokens);
  cp_view(&cp, ctx->d_has_mask, n_tokens);
  cp_view(&cp, ctx->d_overrides, (int64_t)n_tokens * ctx->n_embd);
  cp_view(&cp, ctx->tok_embd.vram_va, ctx->tok_embd.u16_count);
  cp_view(&cp, ctx->va_grids, QWEN4_GRID_TOTAL_U32);
  cp_view(&cp, ctx->d_inp_embd, (int64_t)n_tokens * ctx->n_embd);
  cp_view(&cp, ctx->d_res_a, (int64_t)n_tokens * ctx->hc_dim);
  gpu_commit_kernel(ctx, qva);

  uint64_t res_cur = ctx->d_res_a;
  uint64_t res_alt = ctx->d_res_b;

  /* Layer 0 before PLE gather */
  if (ctx->n_layer > 0 && ctx->ple_layer != 0) {
    if (run_single_trunk_layer(ctx, 0, n_tokens, ctx->pos, &res_cur, &res_alt)) return 1;
  }

  /* Gather zero-VRAM Layer-1 PLE rows in Tier-1 host RAM & upload 8 KiB/token via 0xC7B5 */
  if (gather_and_upload_ple(ctx, tokens, n_tokens)) return 1;

  /* Layers 1..39 */
  int start_il = (ctx->n_layer > 0 && ctx->ple_layer != 0) ? 1 : 0;
  for (int il = start_il; il < (int)ctx->n_layer; il++) {
    if (run_single_trunk_layer(ctx, il, n_tokens, ctx->pos, &res_cur, &res_alt)) return 1;
  }

  if (compute_logits) {
    uint64_t last_hc_off = (uint64_t)(n_tokens - 1) * (uint64_t)ctx->hc_dim * 4ULL;
    if (run_hc_mix(ctx, 1, res_cur + last_hc_off, ctx->output_hc_norm,
                   NULL, &ctx->output_hc_down, NULL, &ctx->output_hc_up,
                   0, ctx->d_cur, ctx->d_hc_inject)) return 1;
    if (run_mm(ctx, &ctx->output, ctx->d_cur, 0, ctx->d_logits, 0, 1, 1.0f, 0)) return 1;
  }

  if (gpu_flush_wait(ctx)) return 1;
  ctx->pos += n_tokens;
  ctx->mrope_pos += n_tokens;
  return 0;
}

int q4_silicon_prefill(Q4SiliconCtx *ctx, const int32_t *tokens, int n_tokens, int compute_logits) {
  if (!ctx || !ctx->ready || !tokens || n_tokens <= 0) return 1;
  int i = 0;
  while (i < n_tokens) {
    int chunk = n_tokens - i;
    if (chunk > Q4S_MAX_BATCH) chunk = Q4S_MAX_BATCH;
    int is_last = (i + chunk == n_tokens) ? 1 : 0;
    if (run_trunk_batch(ctx, tokens + i, chunk, (is_last && compute_logits) ? 1 : 0)) return 1;
    i += chunk;
  }
  return 0;
}

int q4_silicon_step(Q4SiliconCtx *ctx, int32_t token_id, int compute_logits) {
  return run_trunk_batch(ctx, &token_id, 1, compute_logits);
}

int32_t q4_silicon_argmax(Q4SiliconCtx *ctx) {
  if (!ctx || !ctx->ready) return -1;
  CbufPack cp; uint64_t qva = 0;
  if (gpu_begin_kernel(ctx, QK_ARGMAX_S1, Q4S_ARGMAX_CHUNKS, &cp, &qva)) return -1;
  cp_i64(&cp, ctx->n_vocab); cp_i64(&cp, Q4S_ARGMAX_CHUNKS); cp_i64(&cp, 0);
  cp_view(&cp, ctx->d_logits, ctx->n_vocab);
  cp_view(&cp, ctx->d_argmax_vals, Q4S_ARGMAX_CHUNKS);
  cp_view(&cp, ctx->d_argmax_ids, Q4S_ARGMAX_CHUNKS);
  gpu_commit_kernel(ctx, qva);

  if (gpu_begin_kernel(ctx, QK_ARGMAX_S2, 1, &cp, &qva)) return -1;
  cp_i64(&cp, Q4S_ARGMAX_CHUNKS);
  cp_view(&cp, ctx->d_argmax_vals, Q4S_ARGMAX_CHUNKS);
  cp_view(&cp, ctx->d_argmax_ids, Q4S_ARGMAX_CHUNKS);
  cp_view(&cp, ctx->d_argmax_out, 1);
  gpu_commit_kernel(ctx, qva);

  int32_t best = -1;
  if (gpu_download_cpu(ctx, &best, ctx->d_argmax_out, 4)) return -1;
  return best;
}

int q4_silicon_top3_logits(Q4SiliconCtx *ctx, int32_t out_ids[3], uint32_t out_hex[3]) {
  if (!ctx || !ctx->ready) return 1;
  uint64_t lb = (uint64_t)ctx->n_vocab * 4ULL;
  if (gpu_cmd_dma_copy(ctx, ctx->stage_va, ctx->d_logits, lb)) return 1;
  if (gpu_flush_wait(ctx)) return 1;
  oa_fence_lfence();
  const float *lg = (const float *)ctx->stage_cpu;
  float bv[3] = { -1e38f, -1e38f, -1e38f };
  int32_t bi[3] = { -1, -1, -1 };
  for (int32_t v = 0; v < (int32_t)ctx->n_vocab; v++) {
    float x = lg[v];
    if (x > bv[0]) {
      bv[2] = bv[1]; bi[2] = bi[1];
      bv[1] = bv[0]; bi[1] = bi[0];
      bv[0] = x;     bi[0] = v;
    } else if (x > bv[1]) {
      bv[2] = bv[1]; bi[2] = bi[1];
      bv[1] = x;     bi[1] = v;
    } else if (x > bv[2]) {
      bv[2] = x;     bi[2] = v;
    }
  }
  for (int k = 0; k < 3; k++) {
    out_ids[k] = bi[k];
    out_hex[k] = f32_to_u32(bv[k]);
  }
  return 0;
}

void q4_silicon_telemetry(Q4SiliconCtx *ctx, uint32_t *out_temp_c, uint32_t *out_pstate,
                          uint64_t *out_vram_used_mb, uint64_t *out_vram_total_mb) {
  uint64_t tel4[4] = { 0, 8, 0, 0 };
  Q4CVU8 dma_v = { ctx->dma, 0x02800000LL };
  Q4CVU64 rpc_v = { ctx->rpc_io, 3 };
  Q4CVU64 tel_v = { tel4, 4 };
  (void)oa_hw_query_telemetry(ctx->bar0, dma_v, ctx->dma_pa, rpc_v, ctx->int_ids, tel_v);
  if (out_temp_c) *out_temp_c = (uint32_t)tel4[0];
  if (out_pstate) *out_pstate = (uint32_t)tel4[1];
  if (out_vram_used_mb) *out_vram_used_mb = (ctx->vram_cursor + (64ULL << 20)) >> 20;
  if (out_vram_total_mb) *out_vram_total_mb = ctx->vram_total_bytes >> 20;
}
