/* Firm reason: 2 (freestanding zero-libc public header for bare-metal physical GA10x/AD10x Qwen4-35B-A3B silicon engine shared by BOOTX64_M3.EFI and BOOTX64_M3_OS.EFI) */
#ifndef OA_QWEN4_SILICON_RT_H
#define OA_QWEN4_SILICON_RT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define Q4S_MAX_LAYERS     48
#define Q4S_MAX_BATCH      16
#define Q4S_MAX_CTX        2048
#define Q4S_ATTN_SPLITS    16
#define Q4S_ARGMAX_CHUNKS  256
#define Q4S_MAX_PLE_NGRAM  4
#define Q4S_MAX_PLE_HEADS  32
#define Q4S_KCOUNT         30
#define Q4S_CACHE_SLOTS    512

typedef struct {
  uint64_t       gpu_info[16]; /* Returned by oa_hw_gpu_boot */
  uint64_t       dma_pa;       /* 40 MiB hw_bringup DMA arena PA */
  uint8_t       *dma;
  uint64_t       launch_pa;    /* 64 MiB coherent sysmem launch/staging ring PA */
  uint64_t       launch_size;
  uint64_t       shard0_pa;    /* GGUF Shard 0 (model weights + tokenizer) PA */
  uint64_t       shard0_size;
  uint64_t       shard1_pa;    /* GGUF Shard 1 (zero-VRAM Layer-1 PLE table) PA */
  uint64_t       shard1_size;
  uint64_t       work_pa;      /* 32 MiB freestanding host scratch + tokenizer arena */
  uint64_t       work_size;
  const uint8_t *cgp_ptr;      /* qwen4-sm89.coaxgpu / qwen4-sm86.coaxgpu */
  uint64_t       cgp_size;
  uint64_t       tsc_per_ms;   /* Calibrated RDTSC ticks per millisecond */
} Q4SiliconInit;

typedef struct {
  uint64_t vram_va;       /* Non-zero if resident in Tier-0 GDDR6X VRAM */
  uint64_t host_gpu_va;   /* GPU VA in M3_VA_SHARD0 (for direct 0xC7B5 DMA) */
  const uint8_t *host_ptr;
  uint64_t nbytes;
  int64_t  u16_count;
  uint32_t qtype;
  int64_t  cols;
  int64_t  rows;
  int64_t  depth;
  int64_t  row_bytes;
  uint8_t  present;
  uint8_t  offloaded;
} Q4STensor;

typedef struct {
  uint8_t   is_recurrent;
  uint8_t   is_ple;
  int32_t   recr_slot;
  int32_t   attn_slot;
  int32_t   compress_ratio;
  uint8_t   moe_offloaded;

  /* 1D F32 norms / SSM / conv1d (resident in VRAM f32 arena) */
  uint64_t  hc_attn_norm;
  uint64_t  hc_ffn_norm;
  uint64_t  ssm_conv1d;
  uint64_t  ssm_a;
  uint64_t  ssm_dt_bias;
  uint64_t  ssm_norm;
  uint64_t  attn_q_norm;
  uint64_t  attn_k_norm;
  uint64_t  indexer_q_norm;
  uint64_t  indexer_k_norm;
  uint64_t  ple_norm_key;
  uint64_t  ple_norm_query;
  uint64_t  ple_norm_conv;
  uint64_t  ple_conv1d;

  /* 2D/3D quantized weight matrices */
  Q4STensor hc_attn_down_inject;
  Q4STensor hc_attn_down;
  Q4STensor hc_attn_inject;
  Q4STensor hc_attn_up;
  Q4STensor hc_ffn_down_inject;
  Q4STensor hc_ffn_down;
  Q4STensor hc_ffn_inject;
  Q4STensor hc_ffn_up;

  Q4STensor attn_qkv_gate;
  Q4STensor attn_qkv;
  Q4STensor attn_gate;
  Q4STensor ssm_beta_alpha;
  Q4STensor ssm_beta;
  Q4STensor ssm_alpha;
  Q4STensor ssm_out;

  Q4STensor attn_q;
  Q4STensor attn_k;
  Q4STensor attn_v;
  Q4STensor attn_output;
  Q4STensor indexer_q_proj;
  Q4STensor indexer_k_proj;

  Q4STensor ple_key;
  Q4STensor ple_value;

  Q4STensor ffn_gate_inp;
  Q4STensor ffn_gate_inp_shexp;
  Q4STensor ffn_gate_shexp;
  Q4STensor ffn_up_shexp;
  Q4STensor ffn_down_shexp;
  Q4STensor ffn_gate_exps;
  Q4STensor ffn_up_exps;
  Q4STensor ffn_gate_up_exps;
  Q4STensor ffn_down_exps;
} Q4SLayer;

typedef struct {
  uint64_t hash;
  int32_t  id;
} Q4SHashSlot;

typedef struct {
  uint32_t     vocab_size;
  int32_t      eos_id;
  int32_t      pad_id;
  uint16_t     max_tok_bytes;
  uint16_t     max_special_bytes;
  uint8_t     *arena;
  uint32_t    *tok_off;
  uint16_t    *tok_len;
  uint8_t     *tok_type;
  Q4SHashSlot *bpe_tab;
  Q4SHashSlot *spec_tab;
} Q4STokenizer;

typedef struct {
  uint64_t prog_va;
  uint64_t code_bytes;
  uint32_t regs;
  uint32_t shmem;
  uint32_t cbuf0_param_bytes;
  uint32_t lmem_low;
  uint32_t block_threads; /* 0 = item-kernel (256), >1 = group-kernel */
  uint64_t cbuf2_va;
  uint64_t cbuf4_va;
} Q4SKernel;

typedef struct {
  int32_t  layer;
  int32_t  exp_id;
  uint32_t heat;
  uint32_t valid;
  uint64_t gate_va;
  uint64_t up_va;
  uint64_t down_va;
} Q4SCacheEntry;

typedef struct {
  bool           ready;
  uint32_t       arch;
  uint64_t       bar0;
  uint64_t       vram_va_base;
  uint64_t       vram_usable_bytes;
  uint64_t       vram_total_bytes;
  uint64_t       vram_cursor;
  uint64_t       gpfifo_pa;
  uint64_t       userd_pa;
  uint32_t       work_token;
  uint64_t       gmmu_dma_base;
  uint64_t       gmmu_used_pages;
  uint64_t       comp_put;
  uint64_t       sem_seq;
  uint64_t       rpc_io[3];
  uint64_t       int_ids;
  uint64_t       dma_pa;
  uint8_t       *dma;
  uint64_t       tsc_per_ms;

  /* Coherent sysmem launch ring (64 MiB mapped at launch_va) */
  uint64_t       launch_pa;
  uint64_t       launch_va;
  uint32_t       qmd_slot;
  uint32_t       pb_pos;
  uint32_t       pb_batch_start;
  bool           pb_in_batch;
  uint64_t       pb_va;
  uint32_t      *pb_cpu;
  uint64_t       qmd_va;
  uint8_t       *qmd_cpu;
  uint64_t       sem_va;
  volatile uint64_t *sem_cpu;
  uint64_t       stage_va;
  uint8_t       *stage_cpu;
  uint64_t       stage_bytes;

  /* Tier-1 GGUF shards in host RAM */
  uint64_t       shard0_pa;
  uint64_t       shard0_size;
  uint64_t       shard0_gpu_va;
  const uint8_t *shard0_cpu;
  uint64_t       shard1_pa;
  uint64_t       shard1_size;
  const uint8_t *shard1_cpu;

  /* Host work bump allocator */
  uint8_t       *work_base;
  uint64_t       work_size;
  uint64_t       work_cur;
  float         *ple_host_buf;

  /* 30 audited SM89/SM86 kernels */
  Q4SKernel      kern[Q4S_KCOUNT];
  uint64_t       va_nv_global_init;
  uint64_t       va_cbuf4;
  uint64_t       va_cbuf2_base;
  uint64_t       va_grids;

  /* Model hyperparameters */
  int64_t        n_layer;
  int64_t        n_vocab;
  int64_t        n_embd;
  int64_t        n_head;
  int64_t        n_head_kv;
  int64_t        key_length;
  int64_t        value_length;
  int64_t        rope_dim;
  int64_t        rope_s1;
  int64_t        rope_s2;
  float          rope_freq_base;
  float          rms_eps;
  int64_t        n_expert;
  int64_t        n_expert_used;
  int64_t        n_ff_exp;
  int64_t        n_ff_shexp;
  float          expert_weights_scale;
  int64_t        ssm_conv_kernel;
  int64_t        ssm_state_size;
  int64_t        ssm_group_count;
  int64_t        ssm_dt_rank;
  int64_t        hc_count;
  int64_t        hc_lowrank;
  int64_t        hc_dim;
  int64_t        indexer_head_count;
  int64_t        indexer_key_length;
  int64_t        indexer_top_k;
  int64_t        ple_layer;
  int64_t        ple_ngram_size;
  int64_t        ple_heads_per_ngram;
  int64_t        ple_n_heads;
  int64_t        ple_head_dim;
  int64_t        ple_rows;
  int32_t        ple_eos_token_id;
  int32_t        ple_image_token_id;
  uint64_t       ple_multipliers[Q4S_MAX_PLE_NGRAM];
  uint64_t       ple_head_offsets[Q4S_MAX_PLE_HEADS];
  uint64_t       ple_head_vocab_sizes[Q4S_MAX_PLE_HEADS];
  float          ple_embd_scale;

  /* Global tensors */
  Q4STensor      tok_embd;
  Q4STensor      output;
  Q4STensor      output_hc_down;
  Q4STensor      output_hc_up;
  uint64_t       output_hc_norm;
  Q4STensor      ple_table; /* Tier-1 host RAM zero-VRAM PLE */

  Q4SLayer       layers[Q4S_MAX_LAYERS];
  int32_t        n_recr_trunk;
  int32_t        n_attn_trunk;
  int32_t        tier0_moe_layers;
  int32_t        tier1_moe_layers;

  /* Tier-0 VRAM runtime state & scratch buffers */
  int32_t        max_ctx;
  int32_t        score_stride;
  int32_t        sel_stride;
  int32_t        pos;
  int32_t        mrope_pos;
  int32_t        ple_prev[Q4S_MAX_PLE_NGRAM];

  uint64_t       d_kv_k[16];
  uint64_t       d_kv_v[16];
  uint64_t       d_idx_k_raw[16];
  uint64_t       d_idx_k_pool[16];
  uint64_t       d_cell_pos3d;
  uint64_t       d_gdn_state;
  uint64_t       d_gdn_conv_hist;
  uint64_t       d_ple_conv_hist;
  uint64_t       d_ple_emb;

  /* Scratch activations */
  uint64_t       d_tok_ids;
  uint64_t       d_pos3d;
  uint64_t       d_has_mask;
  uint64_t       d_overrides;
  uint64_t       d_inp_embd;
  uint64_t       d_res_a;
  uint64_t       d_res_b;
  uint64_t       d_hc_xn;
  uint64_t       d_hc_down_buf;
  uint64_t       d_hc_lo;
  uint64_t       d_hc_inject;
  uint64_t       d_hc_gate;
  uint64_t       d_cur;
  uint64_t       d_sub_out;
  uint64_t       d_ple_key_raw;
  uint64_t       d_ple_key_norm;
  uint64_t       d_ple_q_norm;
  uint64_t       d_ple_val;
  uint64_t       d_ple_gated;
  uint64_t       d_ple_conv_in;
  uint64_t       d_qkv_buf;
  uint64_t       d_z_buf;
  uint64_t       d_conv_out;
  uint64_t       d_ba_buf;
  uint64_t       d_alpha_buf;
  uint64_t       d_gdn_out;
  uint64_t       d_attn_k_in;
  uint64_t       d_attn_v_in;
  uint64_t       d_attn_q;
  uint64_t       d_attn_gate;
  uint64_t       d_attn_cur;
  uint64_t       d_idx_k_raw_in;
  uint64_t       d_idx_q_raw;
  uint64_t       d_idx_q_rot;
  uint64_t       d_qsa_scores;
  uint64_t       d_sel_indices;
  uint64_t       d_sel_counts;
  uint64_t       d_sk_max;
  uint64_t       d_sk_sum;
  uint64_t       d_sk_out;
  uint64_t       d_moe_logits;
  uint64_t       d_moe_ids;
  uint64_t       d_moe_wts;
  uint64_t       d_moe_hidden;
  uint64_t       d_shexp_gate;
  uint64_t       d_shexp_up;
  uint64_t       d_shexp_mid;
  uint64_t       d_shexp_out;
  uint64_t       d_shexp_inpg;
  uint64_t       d_logits;
  uint64_t       d_argmax_vals;
  uint64_t       d_argmax_ids;
  uint64_t       d_argmax_out;

  /* Hybrid Tier-1 MoE staging + Ch. 96 decayed-heat VRAM expert cache */
  uint64_t       d_exp_stage_gu;
  uint64_t       d_exp_stage_up;
  uint64_t       d_exp_stage_down;
  uint64_t       d_exp_remap_ids;
  uint64_t       exp_stage_stride;
  uint32_t       cache_cap;
  uint32_t       cache_hits;
  uint32_t       cache_misses;
  uint32_t       cache_step;
  Q4SCacheEntry  cache[Q4S_CACHE_SLOTS];

  /* Stats & Tokenizer */
  uint64_t       tier0_bytes;
  uint64_t       tier1_bytes;
  uint64_t       kernels_launched;
  uint64_t       dma_bytes_moved;
  Q4STokenizer   tok;
} Q4SiliconCtx;

/* Initialize full bare-metal Qwen4 silicon runtime on physical RTX 4080/3090. Returns 0 on success. */
int q4_silicon_init(Q4SiliconCtx *ctx, const Q4SiliconInit *init);

/* Reset KV/GDN/PLE recurrent states to pos=0 for a fresh prompt. */
int q4_silicon_reset(Q4SiliconCtx *ctx);

/* Exact Qwen4 PAT_STR + tiktoken BPE tokenization from GGUF metadata in RAM. */
int q4_silicon_tokenize(const Q4SiliconCtx *ctx, const char *text, size_t len,
                        int allow_special, int32_t *out_ids, int max_ids);

/* Decode single token ID to raw UTF-8 bytes. Returns byte count (>= 0). */
int q4_silicon_decode_token(const Q4SiliconCtx *ctx, int32_t id, char *out_buf, int cap);

/* Prefill n_tokens (chunked cleanly up to Q4S_MAX_BATCH). Returns 0 on success. */
int q4_silicon_prefill(Q4SiliconCtx *ctx, const int32_t *tokens, int n_tokens, int compute_logits);

/* Single-token decode step. Returns 0 on success. */
int q4_silicon_step(Q4SiliconCtx *ctx, int32_t token_id, int compute_logits);

/* GPU-side greedy argmax over 248,320 vocab logits (downloads 4 bytes). Returns token ID or < 0. */
int32_t q4_silicon_argmax(Q4SiliconCtx *ctx);

/* Download full vocab logits and return exact top-3 (token_id, IEEE-754 f32 hex bits). */
int q4_silicon_top3_logits(Q4SiliconCtx *ctx, int32_t out_ids[3], uint32_t out_hex[3]);

/* Query live physical GPU die temperature, P-state, and VRAM usage. */
void q4_silicon_telemetry(Q4SiliconCtx *ctx, uint32_t *out_temp_c, uint32_t *out_pstate,
                          uint64_t *out_vram_used_mb, uint64_t *out_vram_total_mb);

#endif /* OA_QWEN4_SILICON_RT_H */
