/* Firm reason: 5 (thin POSIX file I/O wrapper invoking Coax-compiled blockio_gguf + residency-policy + m3_rehearsal for GPT rehearsal disk generation and read-only multi-GiB GGUF inspection) */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "m3_rehearsal.h"

/* Host stubs for freestanding #foreign symbols unused by mkdisk / inspect-gguf. */
void coax_os_trap(const char *file, int32_t line, const char *what) {
  fprintf(stderr, "COAX_TRAP %s:%d: %s\n", file ? file : "?", line, what ? what : "?");
  exit(99);
}
void com1_putc(uint8_t ch) { putchar((int)ch); }
uint32_t oa_efi_block_info(uint32_t d, coax_v_u32 s, coax_v_u64 l) { (void)d; (void)s; (void)l; return 0; }
uint32_t oa_efi_block_read(uint32_t d, uint64_t lba, uint32_t n, coax_v_u8 dst) { (void)d; (void)lba; (void)n; (void)dst; return 0; }
uint32_t oa_mmio_rd32(uint64_t a) { (void)a; return 0; }
void oa_mmio_wr32(uint64_t a, uint32_t v) { (void)a; (void)v; }
uint64_t oa_mmio_rd64(uint64_t a) { (void)a; return 0; }
void oa_mmio_wr64(uint64_t a, uint64_t v) { (void)a; (void)v; }
uint32_t oa_dma_rd32(uint64_t a) { (void)a; return 0; }
void oa_dma_wr32(uint64_t a, uint32_t v) { (void)a; (void)v; }
uint64_t oa_dma_rd64(uint64_t a) { (void)a; return 0; }
void oa_dma_wr64(uint64_t a, uint64_t v) { (void)a; (void)v; }
uint32_t oa_pci_ecam_rd32(uint64_t b, uint32_t o) { (void)b; (void)o; return 0xFFFFFFFFU; }
void oa_pci_ecam_wr16(uint64_t b, uint32_t o, uint16_t v) { (void)b; (void)o; (void)v; }
void oa_fence_mfence(void) {}
void oa_fence_sfence(void) {}
void oa_fence_lfence(void) {}
void oa_cpu_pause(void) {}
uint64_t oa_rdtsc(void) { return 0; }

static int write_all_at(int fd, off_t off, const uint8_t *buf, size_t n) {
  size_t done = 0;
  while (done < n) {
    ssize_t w = pwrite(fd, buf + done, n - done, off + (off_t)done);
    if (w <= 0) return -1;
    done += (size_t)w;
  }
  return 0;
}

static int cmd_mkdisk(const char *out_path) {
  const uint64_t total_sectors = 8192; /* 4 MiB raw GPT disk */
  const uint64_t part_first_lba = 64;
  const uint64_t part_last_lba = 8000;

  uint8_t mbr[512];
  uint8_t lba1[512];
  uint8_t entries[16384];
  uint8_t oamd[512];
  uint8_t cxg[16384];
  uint8_t gguf[8192];
  uint64_t lens[4] = {0, 0, 0, 0};

  memset(mbr, 0, sizeof(mbr));
  /* Protective MBR (type 0xEE covering LBA 1..total_sectors-1) */
  mbr[446 + 4] = 0xEE;
  mbr[446 + 8] = 1;
  uint32_t mbr_secs = (uint32_t)(total_sectors - 1);
  mbr[446 + 12] = (uint8_t)(mbr_secs & 0xFF);
  mbr[446 + 13] = (uint8_t)((mbr_secs >> 8) & 0xFF);
  mbr[446 + 14] = (uint8_t)((mbr_secs >> 16) & 0xFF);
  mbr[446 + 15] = (uint8_t)((mbr_secs >> 24) & 0xFF);
  mbr[510] = 0x55;
  mbr[511] = 0xAA;

  if (!oa_m3_build_rehearsal_disk_parts(
          total_sectors,
          part_first_lba,
          part_last_lba,
          (coax_v_u8){lba1, (int64_t)sizeof(lba1)},
          (coax_v_u8){entries, (int64_t)sizeof(entries)},
          (coax_v_u8){oamd, (int64_t)sizeof(oamd)},
          (coax_v_u8){cxg, (int64_t)sizeof(cxg)},
          (coax_v_u8){gguf, (int64_t)sizeof(gguf)},
          (coax_v_u64){lens, 4})) {
    fprintf(stderr, "mkdisk: oa_m3_build_rehearsal_disk_parts failed\n");
    return 1;
  }

  int fd = open(out_path, O_CREAT | O_TRUNC | O_RDWR, 0644);
  if (fd < 0) {
    perror("mkdisk: open");
    return 1;
  }
  if (ftruncate(fd, (off_t)(total_sectors * 512ULL)) != 0) {
    perror("mkdisk: ftruncate");
    close(fd);
    return 1;
  }
  off_t part_off = (off_t)(part_first_lba * 512ULL);
  if (write_all_at(fd, 0, mbr, sizeof(mbr)) != 0 ||
      write_all_at(fd, 512, lba1, sizeof(lba1)) != 0 ||
      write_all_at(fd, 1024, entries, sizeof(entries)) != 0 ||
      write_all_at(fd, part_off, oamd, sizeof(oamd)) != 0 ||
      write_all_at(fd, part_off + (off_t)lens[0], cxg, (size_t)lens[1]) != 0 ||
      write_all_at(fd, part_off + (off_t)lens[2], gguf, (size_t)lens[3]) != 0) {
    fprintf(stderr, "mkdisk: write failed\n");
    close(fd);
    return 1;
  }
  close(fd);
  printf("MKDISK_OK path=%s sectors=%" PRIu64 " part_lba=%" PRIu64 "..%" PRIu64
         " coaxgpu=%" PRIu64 "B gguf=%" PRIu64 "B\n",
         out_path, total_sectors, part_first_lba, part_last_lba, lens[1], lens[3]);
  return 0;
}

static const char *mode_str(uint64_t m) {
  if (m == 1) return "full_vram";
  if (m == 2) return "hybrid_vram_ram";
  if (m == 3) return "tiered_vram_ram_nvme";
  return "refused";
}

static int cmd_inspect_gguf(int nfiles, char **files) {
  if (nfiles < 1) {
    fprintf(stderr, "usage: m3_host_tools inspect-gguf <file1.gguf> [file2.gguf ...]\n");
    return 2;
  }
  const size_t max_hdr = 32ULL * 1024ULL * 1024ULL; /* 32 MiB header window (handles 248K vocab KV!) */
  uint8_t *buf = (uint8_t *)malloc(max_hdr);
  if (!buf) {
    fprintf(stderr, "inspect-gguf: malloc failed\n");
    return 1;
  }

  uint64_t sum_tensors = 0, sum_dense = 0, sum_routed = 0, sum_ple = 0, sum_mtp = 0, sum_files = 0;
  uint64_t n_trunk = 0, n_nextn = 0, n_embd = 0, n_vocab = 0, n_exp = 0, n_used = 0;

  for (int i = 0; i < nfiles; i++) {
    struct stat st;
    if (stat(files[i], &st) != 0) {
      perror(files[i]);
      free(buf);
      return 1;
    }
    uint64_t fbytes = (uint64_t)st.st_size;
    size_t to_read = (fbytes < max_hdr) ? (size_t)fbytes : max_hdr;
    int fd = open(files[i], O_RDONLY);
    if (fd < 0) {
      perror(files[i]);
      free(buf);
      return 1;
    }
    size_t got = 0;
    while (got < to_read) {
      ssize_t r = pread(fd, buf + got, to_read - got, (off_t)got);
      if (r <= 0) break;
      got += (size_t)r;
    }
    close(fd);

    static coax_t_GgufQwen4Meta g_meta_scratch[1];
    uint64_t out16[16];
    memset(out16, 0, sizeof(out16));
    uint32_t parsed = oa_blockio_inspect_gguf_shard(
        (coax_rv_u8){buf, (int64_t)got},
        fbytes,
        0, /* verify full 64-bit tensor extents against actual file size! */
        (coax_v_t_GgufQwen4Meta){g_meta_scratch, 1},
        (coax_v_u64){out16, 16});

    printf("GGUF_SHARD[%d]: parsed=%u status=%" PRIu64 " valid=%" PRIu64
           " ver=%" PRIu64 " file_bytes=%" PRIu64 " tensors=%" PRIu64 " kv=%" PRIu64
           " data_off=%" PRIu64 " layers=%" PRIu64 "+%" PRIu64 " embd=%" PRIu64
           " vocab=%" PRIu64 " experts=%" PRIu64 "/%" PRIu64
           " dense=%" PRIu64 " routed=%" PRIu64 " ple=%" PRIu64 " mtp=%" PRIu64 "\n",
           i, parsed, out16[0], out16[1], out16[2], fbytes, out16[3], out16[4], out16[5],
           out16[6], out16[7], out16[8], out16[9], out16[11], out16[10],
           out16[12], out16[13], out16[14], out16[15]);
    if (!parsed) {
      free(buf);
      return 1;
    }
    if (i == 0) {
      n_trunk = out16[6];
      n_nextn = out16[7];
      n_embd = out16[8];
      n_vocab = out16[9];
      n_exp = out16[10];
      n_used = out16[11];
    }
    sum_tensors += out16[3];
    sum_dense += out16[12];
    sum_routed += out16[13];
    sum_ple += out16[14];
    sum_mtp += out16[15];
    sum_files += fbytes;
  }
  free(buf);

  if (n_trunk == 0) n_trunk = 40;
  if (n_exp == 0) n_exp = 256;
  if (n_used == 0) n_used = 8;
  uint64_t n_full = n_trunk / 4;

  /* Plan residency via #authority residency-policy.coax for:
       1) 16 GB RTX 4080 (16,376 MiB VRAM + 125 GiB RAM + 512 GiB NVMe)
       2) 24 GiB GPU (24 GiB VRAM + 64 GiB RAM + 512 GiB NVMe) */
  uint64_t vram_targets[2] = {17171480576ULL, 24ULL * 1073741824ULL};
  const char *vram_labels[2] = {"rtx4080_16gb", "gpu_24gb"};
  uint64_t ram_targets[2] = {125ULL * 1073741824ULL, 64ULL * 1073741824ULL};

  for (int t = 0; t < 2; t++) {
    uint64_t in10[10] = {
        n_trunk, n_full, n_exp, n_used,
        sum_dense + sum_mtp, sum_routed, sum_ple,
        2560ULL, 66158592ULL, vram_targets[t]};
    uint64_t host4[4] = {
        ram_targets[t], 8ULL * 1073741824ULL, 512ULL * 1073741824ULL, 32768ULL};
    uint64_t out10[10];
    memset(out10, 0, sizeof(out10));
    uint32_t ok = oa_m3_plan_from_gguf_stats(
        (coax_rv_u64){in10, 10}, (coax_rv_u64){host4, 4}, (coax_v_u64){out10, 10});
    printf("REAL_GGUF_PLAN[%s]: ok=%u status=%" PRIu64 " mode=%s ctx=%" PRIu64
           " experts_vram=%" PRIu64 "/%" PRIu64 " experts_ram=%" PRIu64 " experts_nvme=%" PRIu64
           " vram_used=%" PRIu64 " ram_used=%" PRIu64 " nvme_used=%" PRIu64 "\n",
           vram_labels[t], ok, out10[0], mode_str(out10[1]), out10[2],
           out10[4], out10[3], out10[5], out10[6], out10[7], out10[8], out10[9]);
  }
  printf("REAL_GGUF_SUMMARY: shards=%d total_tensors=%" PRIu64 " layers=%" PRIu64 "+%" PRIu64
         " embd=%" PRIu64 " vocab=%" PRIu64
         " total_bytes=%" PRIu64 " dense=%" PRIu64 " routed=%" PRIu64 " ple=%" PRIu64 " mtp=%" PRIu64 "\n",
         nfiles, sum_tensors, n_trunk, n_nextn, n_embd, n_vocab,
         sum_files, sum_dense, sum_routed, sum_ple, sum_mtp);
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage:\n  %s mkdisk <out.img>\n  %s inspect-gguf <shard1.gguf> [shard2.gguf ...]\n",
            argv[0], argv[0]);
    return 2;
  }
  if (strcmp(argv[1], "mkdisk") == 0) {
    return cmd_mkdisk(argv[2]);
  }
  if (strcmp(argv[1], "inspect-gguf") == 0) {
    return cmd_inspect_gguf(argc - 2, argv + 2);
  }
  fprintf(stderr, "unknown subcommand: %s\n", argv[1]);
  return 2;
}
