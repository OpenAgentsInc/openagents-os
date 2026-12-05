/* Firm reason: 1 (freestanding zero-libc dual-mode UEFI PE32+ entry for M3 self-evolving OS: selects native 1280x800 GOP mode, scans ACPI MCFG ECAM for NIC + physical NVIDIA GA10x/AD10x GPU, loads ESP firmware & streams >4 GiB GPT COAX-MODEL-DATA Qwen4-35B-A3B via BlockIO when GPU is present, installs 4-level x86_64 identity page tables covering 64 GiB RAM + GOP FB + NIC MMIO + 64-bit GPU BARs + private GDT/IDT/stack/SSE/PAT, boots RTX 4080 + Qwen4 silicon engine, and bridges live GPU telemetry/prefill/decode into Ring-0 Coax oa_m3_os_main) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "m3_os_silicon_root.h"
#include "nic_boundary.h"
#include "../xhci/xhci_driver.h"
#include "../nvme/nvme_driver.h"
#include "../../llm/qwen4_silicon_rt.h"

int _fltused = 0;

extern uint64_t oa_rdtsc(void);

/* ---- x86_64 Port I/O, MSR & Control Registers ---- */

static inline void outb(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline void outw(uint16_t port, uint16_t val) {
  __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
  uint8_t val;
  __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
  return val;
}
static inline uint64_t read_cr0(void) { uint64_t v; __asm__ volatile("movq %%cr0, %0" : "=r"(v)); return v; }
static inline void write_cr0(uint64_t v) { __asm__ volatile("movq %0, %%cr0" : : "r"(v) : "memory"); }
static inline uint64_t read_cr3(void) { uint64_t v; __asm__ volatile("movq %%cr3, %0" : "=r"(v)); return v; }
static inline void write_cr3(uint64_t v) { __asm__ volatile("movq %0, %%cr3" : : "r"(v) : "memory"); }
static inline uint64_t read_cr4(void) { uint64_t v; __asm__ volatile("movq %%cr4, %0" : "=r"(v)); return v; }
static inline void write_cr4(uint64_t v) { __asm__ volatile("movq %0, %%cr4" : : "r"(v) : "memory"); }
static inline uint64_t rdmsr(uint32_t msr) {
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
}
static inline void wrmsr(uint32_t msr, uint64_t v) {
  uint32_t lo = (uint32_t)(v & 0xFFFFFFFFULL);
  uint32_t hi = (uint32_t)(v >> 32);
  __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

static void zero_bytes_fast(void *ptr, uint64_t n) {
  uint8_t *p = (uint8_t *)ptr;
  while (n >= 8ULL && (((uintptr_t)p) & 7ULL) == 0ULL) {
    *(uint64_t *)p = 0ULL;
    p += 8;
    n -= 8ULL;
    __asm__ volatile("" ::: "memory");
  }
  while (n > 0ULL) {
    *p++ = 0;
    n--;
    __asm__ volatile("" ::: "memory");
  }
}

/* ---- COM1 Serial (0x3F8, 115200 8N1) ---- */

#define COM1_BASE 0x3F8

static void com1_init(void) {
  outb(COM1_BASE + 1, 0x00);
  outb(COM1_BASE + 3, 0x80);
  outb(COM1_BASE + 0, 0x01);
  outb(COM1_BASE + 1, 0x00);
  outb(COM1_BASE + 3, 0x03);
  outb(COM1_BASE + 2, 0xC7);
  outb(COM1_BASE + 4, 0x0B);
}

void com1_putc(uint8_t ch) {
  for (uint32_t spin = 0; spin < 100000; spin++) {
    if (inb(COM1_BASE + 5) & 0x20) break;
  }
  outb(COM1_BASE, ch);
}

static void com1_str(const char *s) {
  if (!s) return;
  while (*s) com1_putc((uint8_t)*s++);
}

static void com1_hex64(uint64_t v) {
  static const char hex[] = "0123456789abcdef";
  com1_str("0x");
  for (int i = 15; i >= 0; i--) com1_putc((uint8_t)hex[(v >> (i * 4)) & 0xFU]);
}

static void com1_dec64(uint64_t v) {
  char buf[24];
  int n = 0;
  if (v == 0) { com1_putc('0'); return; }
  while (v > 0 && n < 23) { buf[n++] = (char)('0' + (v % 10)); v /= 10; }
  while (n > 0) com1_putc((uint8_t)buf[--n]);
}

static void com1_dec32(int32_t v) {
  if (v < 0) { com1_putc('-'); com1_dec64((uint64_t)(-(int64_t)v)); }
  else com1_dec64((uint64_t)v);
}

_Noreturn static void halt_or_poweroff(void) {
  outw(0x604, 0x2000);
  outw(0xB004, 0x2000);
  for (;;) __asm__ volatile("cli; hlt");
}

_Noreturn void coax_os_trap(const char *file, int32_t line, const char *what) {
  com1_str("COAX_OS_TRAP ");
  com1_str(file ? file : "<unknown>");
  com1_putc(':');
  com1_dec32(line);
  com1_str(": ");
  com1_str(what ? what : "<unknown>");
  com1_str("\r\n");
  halt_or_poweroff();
}

/* ---- GOP Framebuffer Present & Readback Boundary ---- */

static uint64_t g_gop_base = 0;
static uint64_t g_gop_size = 0;
static uint32_t g_gop_w = 0;
static uint32_t g_gop_h = 0;
static uint32_t g_gop_stride = 0;
static uint32_t g_gop_fmt = 3;

static inline uint32_t rgb_to_fb(uint32_t rgb, uint32_t fmt) {
  if (fmt == 0) {
    uint32_t r = (rgb >> 16) & 0xFFU;
    uint32_t g = (rgb >> 8) & 0xFFU;
    uint32_t b = rgb & 0xFFU;
    return (b << 16) | (g << 8) | r;
  }
  return rgb & 0x00FFFFFFU;
}

static inline uint32_t fb_to_rgb(uint32_t raw, uint32_t fmt) {
  if (fmt == 0) {
    uint32_t b = (raw >> 16) & 0xFFU;
    uint32_t g = (raw >> 8) & 0xFFU;
    uint32_t r = raw & 0xFFU;
    return (r << 16) | (g << 8) | b;
  }
  return raw & 0x00FFFFFFU;
}

void gop_present_fb(coax_rv_u32 fb, uint32_t w, uint32_t h, uint32_t stride) {
  if (!g_gop_base || g_gop_fmt == 3 || !fb.data) return;
  uint32_t cw = (w < g_gop_w) ? w : g_gop_w;
  uint32_t ch = (h < g_gop_h) ? h : g_gop_h;
  volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)g_gop_base;
  for (uint32_t y = 0; y < ch; y++) {
    uint64_t drow = (uint64_t)y * (uint64_t)g_gop_stride;
    uint64_t srow = (uint64_t)y * (uint64_t)stride;
    if ((drow + cw) * 4ULL > g_gop_size) break;
    if ((int64_t)(srow + cw) > fb.count) break;
    for (uint32_t x = 0; x < cw; x++) {
      dst[drow + x] = rgb_to_fb(fb.data[srow + x], g_gop_fmt);
    }
  }
}

uint32_t gop_get_pixel(uint32_t x, uint32_t y) {
  if (!g_gop_base || x >= g_gop_w || y >= g_gop_h || g_gop_fmt == 3) return 0;
  uint64_t idx = (uint64_t)y * (uint64_t)g_gop_stride + (uint64_t)x;
  if ((idx + 1) * 4ULL > g_gop_size) return 0;
  volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)g_gop_base;
  return fb_to_rgb(fb[idx], g_gop_fmt);
}

/* ---- Coax View Wrappers Around nic_boundary.c ---- */

uint32_t oa_nic_init(uint64_t ecam_base, coax_v_u8 out_mac6) {
  if (!out_mac6.data || out_mac6.count < 6) return 0;
  return nic_hw_init(ecam_base, out_mac6.data);
}

uint32_t oa_nic_rx_poll(coax_v_u8 dst) {
  if (!dst.data || dst.count <= 0) return 0;
  return nic_hw_rx_poll(dst.data, (uint32_t)dst.count);
}

uint32_t oa_nic_tx_send(coax_rv_u8 frame, uint32_t flen) {
  if (!frame.data || flen == 0 || (int64_t)flen > frame.count) return 0;
  return nic_hw_tx_send(frame.data, flen);
}

/* ---- Coax View Wrappers Around xhci_driver.c & nvme_driver.c ---- */

uint32_t oa_xhci_init(uint64_t ecam_base, coax_v_u32 out6) {
  XhciInfo info;
  if (!xhci_hw_init(ecam_base, &info)) return 0;
  if (out6.data && out6.count >= 6) {
    out6.data[0] = info.pci_bdf;
    out6.data[1] = info.vendor_device;
    out6.data[2] = info.max_ports;
    out6.data[3] = info.kbd_slot;
    out6.data[4] = info.mouse_slot;
    out6.data[5] = info.hid_devices;
  }
  return 1;
}

uint32_t oa_xhci_poll(coax_v_u32 out_meta2, coax_v_u8 out_rep8) {
  XhciRawEvent ev;
  uint32_t kind = xhci_hw_poll_event(&ev);
  if (kind == 0) return 0;
  if (out_meta2.data && out_meta2.count >= 2) {
    out_meta2.data[0] = ev.kind;
    out_meta2.data[1] = ev.slot_id;
  }
  if (out_rep8.data && out_rep8.count >= 8) {
    for (uint32_t i = 0; i < 8U; i++) out_rep8.data[i] = ev.report[i];
  }
  return kind;
}

uint32_t oa_nvme_init(uint64_t ecam_base, coax_v_u64 out4, coax_v_u8 out_serial24) {
  NvmeInfo info;
  if (!nvme_hw_init(ecam_base, &info)) return 0;
  if (out4.data && out4.count >= 4) {
    out4.data[0] = (uint64_t)info.pci_bdf;
    out4.data[1] = (uint64_t)info.block_size;
    out4.data[2] = info.nsze_lbas;
    out4.data[3] = (uint64_t)info.version;
  }
  uint32_t slen = 0;
  while (slen < 23U && info.serial[slen] != '\0') {
    if (out_serial24.data && (int64_t)slen < out_serial24.count) {
      out_serial24.data[slen] = (uint8_t)info.serial[slen];
    }
    slen++;
  }
  return (slen > 0U) ? slen : 1U;
}

uint32_t oa_nvme_state_load(coax_v_u64 out_meta5, coax_v_u8 out_theme24,
                            coax_v_u8 out_rpath64, coax_v_u8 out_rbody256) {
  NvmePersistMeta meta;
  if (!nvme_state_load(&meta)) return 0;
  uint32_t tlen = (meta.payload.theme_len <= 24U) ? meta.payload.theme_len : 24U;
  uint32_t rplen = (meta.payload.route_path_len <= 64U) ? meta.payload.route_path_len : 64U;
  uint32_t rblen = (meta.payload.route_body_len <= 256U) ? meta.payload.route_body_len : 256U;
  if (out_meta5.data && out_meta5.count >= 5) {
    out_meta5.data[0] = (uint64_t)meta.active_slot;
    out_meta5.data[1] = meta.generation;
    out_meta5.data[2] = (uint64_t)meta.crc32;
    out_meta5.data[3] = (uint64_t)(uint32_t)meta.payload.app_counter;
    out_meta5.data[4] = ((uint64_t)tlen << 32) | ((uint64_t)rplen << 16) | (uint64_t)rblen;
  }
  if (out_theme24.data && out_theme24.count >= 24) {
    for (uint32_t i = 0; i < tlen; i++) out_theme24.data[i] = meta.payload.theme[i];
  }
  if (out_rpath64.data && out_rpath64.count >= 64) {
    for (uint32_t i = 0; i < rplen; i++) out_rpath64.data[i] = meta.payload.route_path[i];
  }
  if (out_rbody256.data && out_rbody256.count >= 256) {
    for (uint32_t i = 0; i < rblen; i++) out_rbody256.data[i] = meta.payload.route_body[i];
  }
  return 1;
}

uint32_t oa_nvme_state_save(coax_rv_u8 theme, uint32_t theme_len, int32_t app_counter,
                            uint32_t boot_count, uint32_t web_ui_patched,
                            coax_rv_u8 rpath, uint32_t rpath_len,
                            coax_rv_u8 rbody, uint32_t rbody_len,
                            coax_v_u64 out_meta3) {
  NvmePersistPayload pay;
  zero_bytes_fast(&pay, sizeof(pay));
  uint32_t tlen = (theme_len <= 24U) ? theme_len : 24U;
  if (theme.data && (int64_t)tlen <= theme.count) {
    pay.theme_len = tlen;
    for (uint32_t i = 0; i < tlen; i++) pay.theme[i] = theme.data[i];
  }
  pay.app_counter = app_counter;
  pay.boot_count = boot_count;
  pay.web_ui_patched = web_ui_patched;
  uint32_t rplen = (rpath_len <= 64U) ? rpath_len : 64U;
  if (rpath.data && (int64_t)rplen <= rpath.count) {
    pay.route_path_len = rplen;
    for (uint32_t i = 0; i < rplen; i++) pay.route_path[i] = rpath.data[i];
  }
  uint32_t rblen = (rbody_len <= 256U) ? rbody_len : 256U;
  if (rbody.data && (int64_t)rblen <= rbody.count) {
    pay.route_body_len = rblen;
    for (uint32_t i = 0; i < rblen; i++) pay.route_body[i] = rbody.data[i];
  }
  NvmePersistMeta meta;
  if (!nvme_state_save(&pay, &meta)) return 0;
  if (out_meta3.data && out_meta3.count >= 3) {
    out_meta3.data[0] = (uint64_t)meta.active_slot;
    out_meta3.data[1] = meta.generation;
    out_meta3.data[2] = (uint64_t)meta.crc32;
  }
  return 1;
}

/* ---- Live Physical GPU + Qwen4-35B-A3B Silicon Hooks (return 0 in non-VFIO mode) ---- */

static Q4SiliconCtx *g_q4_ctx = NULL;
static int32_t g_live_next_tok = -1;
static uint32_t g_live_last_tps_x10 = 0;

uint32_t oa_live_gpu_tel(coax_v_u64 out5) {
  if (!g_q4_ctx || !g_q4_ctx->ready || !out5.data || out5.count < 5) return 0;
  uint32_t temp_c = 0, pstate = 8;
  uint64_t vram_used_mb = 0, vram_total_mb = 0;
  q4_silicon_telemetry(g_q4_ctx, &temp_c, &pstate, &vram_used_mb, &vram_total_mb);
  out5.data[0] = (uint64_t)temp_c;
  out5.data[1] = (uint64_t)pstate;
  out5.data[2] = vram_used_mb;
  out5.data[3] = vram_total_mb;
  out5.data[4] = (uint64_t)g_live_last_tps_x10;
  return 1;
}

uint32_t oa_live_llm_prefill(coax_rv_u8 prompt, uint32_t plen, coax_v_u32 out_n_toks) {
  if (!g_q4_ctx || !g_q4_ctx->ready || !prompt.data || plen == 0 || (int64_t)plen > prompt.count) return 0;
  if (q4_silicon_reset(g_q4_ctx) != 0) return 0;
  int32_t toks[256];
  int n = q4_silicon_tokenize(g_q4_ctx, (const char *)prompt.data, (size_t)plen, 0, toks, 256);
  if (n <= 0) return 0;
  if (q4_silicon_prefill(g_q4_ctx, toks, n, 1) != 0) return 0;
  g_live_next_tok = q4_silicon_argmax(g_q4_ctx);
  if (out_n_toks.data && out_n_toks.count >= 1) out_n_toks.data[0] = (uint32_t)n;
  return 1;
}

uint32_t oa_live_llm_decode_tok(coax_v_u8 out_utf8, uint32_t cap, coax_v_u32 out_tok_id, coax_v_u32 out_tps_x10) {
  if (!g_q4_ctx || !g_q4_ctx->ready || !out_utf8.data || cap == 0 || g_live_next_tok < 0) return 0;
  int32_t tok = g_live_next_tok;
  if (tok == g_q4_ctx->tok.eos_id) {
    g_live_next_tok = -1;
    return 0;
  }
  int maxc = ((int64_t)cap < out_utf8.count) ? (int)cap : (int)out_utf8.count;
  char tmp[128];
  int dcap = (maxc < 127) ? (maxc + 1) : 128;
  int dl = q4_silicon_decode_token(g_q4_ctx, tok, tmp, dcap);
  if (dl < 0) dl = 0;
  if (dl > maxc) dl = maxc;
  for (int i = 0; i < dl; i++) out_utf8.data[i] = (uint8_t)tmp[i];

  uint64_t t0 = oa_rdtsc();
  int sr = q4_silicon_step(g_q4_ctx, tok, 1);
  int32_t nxt = (sr == 0) ? q4_silicon_argmax(g_q4_ctx) : -1;
  uint64_t t1 = oa_rdtsc();
  g_live_next_tok = nxt;

  uint64_t tpm = (g_q4_ctx->tsc_per_ms > 0) ? g_q4_ctx->tsc_per_ms : 3000000ULL;
  uint64_t dt = (t1 > t0) ? (t1 - t0) : tpm;
  uint32_t tps_x10 = (uint32_t)((10000ULL * tpm) / dt);
  if (tps_x10 > 0) g_live_last_tps_x10 = tps_x10;
  if (out_tok_id.data && out_tok_id.count >= 1) out_tok_id.data[0] = (uint32_t)tok;
  if (out_tps_x10.data && out_tps_x10.count >= 1) out_tps_x10.data[0] = g_live_last_tps_x10;
  return (dl > 0) ? (uint32_t)dl : 1U;
}

/* ---- UEFI 2.10 Minimal Tables + GOP + SimpleFS + BlockIO + PciIo ---- */

#define EFIAPI __attribute__((ms_abi))
#define EFI_ALLOCATE_ANY_PAGES 0U
#define EFI_LOADER_DATA        2U
#define EFI_LOCATE_BY_PROTOCOL 2U
#define EFI_FILE_MODE_READ     1ULL

typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;

typedef struct { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } EFI_GUID;
typedef struct { uint64_t Signature; uint32_t Revision; uint32_t HeaderSize; uint32_t CRC32; uint32_t Reserved; } EFI_TABLE_HEADER;
typedef struct { EFI_GUID VendorGuid; void *VendorTable; } EFI_CONFIGURATION_TABLE;
typedef struct {
  uint32_t Type; uint32_t Pad; uint64_t PhysicalStart; uint64_t VirtualStart;
  uint64_t NumberOfPages; uint64_t Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef EFI_STATUS(EFIAPI *EFI_ALLOCATE_PAGES)(uint32_t, uint32_t, uint64_t, uint64_t *);
typedef EFI_STATUS(EFIAPI *EFI_GET_MEMORY_MAP)(uint64_t *, void *, uint64_t *, uint64_t *, uint32_t *);
typedef EFI_STATUS(EFIAPI *EFI_FREE_POOL)(void *);
typedef EFI_STATUS(EFIAPI *EFI_HANDLE_PROTOCOL)(EFI_HANDLE, const EFI_GUID *, void **);
typedef EFI_STATUS(EFIAPI *EFI_EXIT_BOOT_SERVICES)(EFI_HANDLE, uint64_t);
typedef EFI_STATUS(EFIAPI *EFI_STALL)(uint64_t);
typedef EFI_STATUS(EFIAPI *EFI_SET_WATCHDOG_TIMER)(uint64_t, uint64_t, uint64_t, uint16_t *);
typedef EFI_STATUS(EFIAPI *EFI_LOCATE_HANDLE_BUFFER)(uint32_t, const EFI_GUID *, void *, uint64_t *, EFI_HANDLE **);
typedef EFI_STATUS(EFIAPI *EFI_LOCATE_PROTOCOL)(const EFI_GUID *, void *, void **);

typedef struct {
  EFI_TABLE_HEADER Hdr;
  void *RaiseTPL;
  void *RestoreTPL;
  EFI_ALLOCATE_PAGES AllocatePages;
  void *FreePages;
  EFI_GET_MEMORY_MAP GetMemoryMap;
  void *AllocatePool;
  EFI_FREE_POOL FreePool;
  void *CreateEvent;
  void *SetTimer;
  void *WaitForEvent;
  void *SignalEvent;
  void *CloseEvent;
  void *CheckEvent;
  void *InstallProtocolInterface;
  void *ReinstallProtocolInterface;
  void *UninstallProtocolInterface;
  EFI_HANDLE_PROTOCOL HandleProtocol;
  void *Reserved;
  void *RegisterProtocolNotify;
  void *LocateHandle;
  void *LocateDevicePath;
  void *InstallConfigurationTable;
  void *LoadImage;
  void *StartImage;
  void *Exit;
  void *UnloadImage;
  EFI_EXIT_BOOT_SERVICES ExitBootServices;
  void *GetNextMonotonicCount;
  EFI_STALL Stall;
  EFI_SET_WATCHDOG_TIMER SetWatchdogTimer;
  void *ConnectController;
  void *DisconnectController;
  void *OpenProtocol;
  void *CloseProtocol;
  void *OpenProtocolInformation;
  void *ProtocolsPerHandle;
  EFI_LOCATE_HANDLE_BUFFER LocateHandleBuffer;
  EFI_LOCATE_PROTOCOL LocateProtocol;
} EFI_BOOT_SERVICES;

typedef struct {
  EFI_TABLE_HEADER Hdr;
  uint16_t *FirmwareVendor;
  uint32_t FirmwareRevision;
  EFI_HANDLE ConsoleInHandle;
  void *ConIn;
  EFI_HANDLE ConsoleOutHandle;
  void *ConOut;
  EFI_HANDLE StandardErrorHandle;
  void *StdErr;
  void *RuntimeServices;
  EFI_BOOT_SERVICES *BootServices;
  uint64_t NumberOfTableEntries;
  EFI_CONFIGURATION_TABLE *ConfigurationTable;
} EFI_SYSTEM_TABLE;

typedef struct { uint32_t RedMask, GreenMask, BlueMask, ReservedMask; } EFI_PIXEL_BITMASK;
typedef struct {
  uint32_t Version, HorizontalResolution, VerticalResolution, PixelFormat;
  EFI_PIXEL_BITMASK PixelInformation;
  uint32_t PixelsPerScanLine;
} EFI_GOP_MODE_INFO;
typedef struct {
  uint32_t MaxMode, Mode;
  EFI_GOP_MODE_INFO *Info;
  uint64_t SizeOfInfo, FrameBufferBase, FrameBufferSize;
} EFI_GOP_MODE;
typedef struct EFI_GOP EFI_GOP;
typedef EFI_STATUS(EFIAPI *EFI_GOP_QUERY_MODE)(EFI_GOP *, uint32_t, uint64_t *, EFI_GOP_MODE_INFO **);
typedef EFI_STATUS(EFIAPI *EFI_GOP_SET_MODE)(EFI_GOP *, uint32_t);
struct EFI_GOP { EFI_GOP_QUERY_MODE QueryMode; EFI_GOP_SET_MODE SetMode; void *Blt; EFI_GOP_MODE *Mode; };

typedef struct {
  uint32_t MediaId; uint8_t RemovableMedia, MediaPresent, LogicalPartition, ReadOnly, WriteCaching, _p0[3];
  uint32_t BlockSize, IoAlign, _p1; uint64_t LastBlock;
} EFI_BLOCK_IO_MEDIA;
typedef struct EFI_BLOCK_IO_PROTOCOL EFI_BLOCK_IO_PROTOCOL;
typedef EFI_STATUS(EFIAPI *EFI_BLOCK_READ)(EFI_BLOCK_IO_PROTOCOL *, uint32_t, uint64_t, uint64_t, void *);
struct EFI_BLOCK_IO_PROTOCOL { uint64_t Revision; EFI_BLOCK_IO_MEDIA *Media; void *Reset; EFI_BLOCK_READ ReadBlocks; void *WriteBlocks; void *FlushBlocks; };

typedef struct { uint32_t Revision, Pad; EFI_HANDLE ParentHandle; EFI_SYSTEM_TABLE *SystemTable; EFI_HANDLE DeviceHandle; } EFI_LOADED_IMAGE_PROTOCOL;
typedef struct EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct EFI_FILE_PROTOCOL {
  uint64_t Revision;
  EFI_STATUS(EFIAPI *Open)(EFI_FILE_PROTOCOL *, EFI_FILE_PROTOCOL **, const uint16_t *, uint64_t, uint64_t);
  EFI_STATUS(EFIAPI *Close)(EFI_FILE_PROTOCOL *);
  void *Delete;
  EFI_STATUS(EFIAPI *Read)(EFI_FILE_PROTOCOL *, uint64_t *, void *);
  void *Write, *GetPosition, *SetPosition;
  EFI_STATUS(EFIAPI *GetInfo)(EFI_FILE_PROTOCOL *, const EFI_GUID *, uint64_t *, void *);
};
typedef struct { uint64_t Revision; EFI_STATUS(EFIAPI *OpenVolume)(void *, EFI_FILE_PROTOCOL **); } EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
typedef struct {
  void *f0, *f1, *f2, *f3, *f4, *f5, *f6, *f7, *f8, *f9, *f10, *f11, *f12, *f13;
  EFI_STATUS(EFIAPI *GetLocation)(void *, uint64_t *, uint64_t *, uint64_t *, uint64_t *);
  EFI_STATUS(EFIAPI *Attributes)(void *, uint32_t, uint64_t, uint64_t *);
  EFI_STATUS(EFIAPI *GetBarAttributes)(void *, uint8_t, uint64_t *, void **);
} EFI_PCI_IO_PROTOCOL;

static const EFI_GUID GUID_GOP          = {0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};
static const EFI_GUID GUID_ACPI_20      = {0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};
static const EFI_GUID GUID_BLOCK_IO     = {0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_LOADED_IMAGE = {0x5b1b31a1, 0x9562, 0x11d2, {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_SIMPLE_FS    = {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_FILE_INFO    = {0x09576e92, 0x6d3f, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_PCI_IO       = {0x4cf5b200, 0x68b8, 0x4ca5, {0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a}};

/* ---- ACPI 2.0 MCFG + PCIe GPU & NIC Discovery ---- */

typedef struct __attribute__((packed)) {
  char Signature[8]; uint8_t Checksum; char OemId[6]; uint8_t Revision;
  uint32_t RsdtAddress; uint32_t Length; uint64_t XsdtAddress;
  uint8_t ExtendedChecksum; uint8_t Reserved[3];
} ACPI_RSDP_20;
typedef struct __attribute__((packed)) {
  char Signature[4]; uint32_t Length; uint8_t Revision; uint8_t Checksum;
  char OemId[6]; char OemTableId[8]; uint32_t OemRevision; uint32_t CreatorId; uint32_t CreatorRevision;
} ACPI_SDT_HEADER;
typedef struct __attribute__((packed)) {
  uint64_t BaseAddress; uint16_t SegmentGroup; uint8_t StartBus; uint8_t EndBus; uint32_t Reserved;
} ACPI_MCFG_ENTRY;

typedef struct {
  bool found;
  uint32_t pcie_funcs;
  uint64_t mcfg_base;
  uint32_t domain, bus, dev, fn, vendor_device;
  uint64_t ecam_addr, bar0, bar1, bar3, bar0_size, bar1_size, bar3_size;
} PciGpuInfo;

typedef struct { uint64_t base; uint64_t size; } PciMmioRange;
static PciMmioRange g_extra_mmio[32];
static uint32_t g_extra_mmio_cnt = 0;

static bool guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
  if (a->Data1 != b->Data1 || a->Data2 != b->Data2 || a->Data3 != b->Data3) return false;
  for (int i = 0; i < 8; i++) if (a->Data4[i] != b->Data4[i]) return false;
  return true;
}
static bool acpi_sum_ok(const void *ptr, uint32_t len) {
  const uint8_t *p = (const uint8_t *)ptr; uint8_t s = 0;
  for (uint32_t i = 0; i < len; i++) s = (uint8_t)(s + p[i]);
  return s == 0;
}
static bool sig_eq(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return false;
  return true;
}
static uint32_t rd_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd_u64_le(const uint8_t *p) {
  return (uint64_t)rd_u32_le(p) | ((uint64_t)rd_u32_le(p + 4) << 32);
}

static bool is_supported_nvidia_gpu(uint32_t vd) {
  if ((vd & 0xFFFFU) != 0x10DEU) return false;
  uint16_t d = (uint16_t)((vd >> 16) & 0xFFFFU);
  switch (d) {
    case 0x2203: case 0x2204: case 0x2206: case 0x2208: case 0x220A: case 0x2216:
    case 0x2230: case 0x2231: case 0x2232: case 0x2235:
    case 0x2482: case 0x2484: case 0x2486: case 0x2488: case 0x2489: case 0x24B0:
    case 0x2503: case 0x2504:
    case 0x2684: case 0x2685: case 0x26B1: case 0x26B5: case 0x26B8: case 0x26B9:
    case 0x2702: case 0x2704: case 0x2705: case 0x2730:
    case 0x2782: case 0x2783: case 0x2786: case 0x27B0: case 0x27B1: case 0x27B8:
      return true;
    default: return false;
  }
}

static uint64_t read_pci_bar(uint64_t cfg, uint32_t idx, uint32_t *next_idx, bool *is_io) {
  uint32_t lo = *(volatile uint32_t *)(uintptr_t)(cfg + 0x10U + idx * 4U);
  if (lo & 1U) { if (is_io) *is_io = true; *next_idx = idx + 1U; return (uint64_t)(lo & ~3U); }
  if (is_io) *is_io = false;
  uint64_t base = (uint64_t)(lo & ~0xFU);
  if ((lo & 6U) == 4U && idx + 1U < 6U) {
    uint32_t hi = *(volatile uint32_t *)(uintptr_t)(cfg + 0x14U + idx * 4U);
    base |= ((uint64_t)hi << 32);
    *next_idx = idx + 2U;
    return base;
  }
  *next_idx = idx + 1U;
  return base;
}

static void probe_pci_bar_sizes(EFI_BOOT_SERVICES *bs, PciGpuInfo *gpu) {
  gpu->bar0_size = 16ULL << 20;
  gpu->bar1_size = 256ULL << 20;
  gpu->bar3_size = 32ULL << 20;
  uint64_t count = 0; EFI_HANDLE *handles = NULL;
  if (bs->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, &GUID_PCI_IO, NULL, &count, &handles) != 0 || !handles) return;
  for (uint64_t i = 0; i < count; i++) {
    EFI_PCI_IO_PROTOCOL *pio = NULL;
    if (bs->HandleProtocol(handles[i], &GUID_PCI_IO, (void **)&pio) != 0 || !pio) continue;
    uint64_t seg = 0, bus = 0, dev = 0, fn = 0;
    if (pio->GetLocation(pio, &seg, &bus, &dev, &fn) != 0) continue;
    if (seg != gpu->domain || bus != gpu->bus || dev != gpu->dev || fn != gpu->fn) continue;
    uint64_t supported = 0;
    if (pio->Attributes(pio, 4U, 0, &supported) == 0 && (supported & 6ULL)) {
      (void)pio->Attributes(pio, 1U, supported & 6ULL, NULL);
    }
    const uint8_t bars[3] = {0, 1, 3};
    uint64_t *sizes[3] = {&gpu->bar0_size, &gpu->bar1_size, &gpu->bar3_size};
    uint64_t bases[3] = {gpu->bar0, gpu->bar1, gpu->bar3};
    for (int k = 0; k < 3; k++) {
      if (!bases[k]) continue;
      void *res = NULL;
      if (pio->GetBarAttributes(pio, bars[k], NULL, &res) == 0 && res) {
        const uint8_t *r = (const uint8_t *)res;
        if (r[0] == 0x8AU && ((uint16_t)r[1] | ((uint16_t)r[2] << 8)) >= 43U && r[3] == 0U) {
          uint64_t addr_min = rd_u64_le(r + 14), addr_len = rd_u64_le(r + 38);
          if (addr_min == bases[k] && addr_len > 0 && addr_len <= (32ULL << 30)) *sizes[k] = addr_len;
        }
        bs->FreePool(res);
      }
    }
    break;
  }
  bs->FreePool(handles);
}

static void discover_pcie_and_devices(const EFI_SYSTEM_TABLE *st, PciGpuInfo *gpu) {
  zero_bytes_fast(gpu, sizeof(*gpu));
  g_extra_mmio_cnt = 0;
  const ACPI_RSDP_20 *rsdp = NULL;
  for (uint64_t i = 0; i < st->NumberOfTableEntries; i++) {
    if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &GUID_ACPI_20)) {
      rsdp = (const ACPI_RSDP_20 *)st->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (!rsdp || !sig_eq(rsdp->Signature, "RSD PTR ", 8) || !acpi_sum_ok(rsdp, 20)) return;
  if (rsdp->Revision < 2 || rsdp->Length < 36 || !acpi_sum_ok(rsdp, rsdp->Length) || !rsdp->XsdtAddress) return;
  const ACPI_SDT_HEADER *xsdt = (const ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
  if (!sig_eq(xsdt->Signature, "XSDT", 4) || xsdt->Length < sizeof(ACPI_SDT_HEADER) || !acpi_sum_ok(xsdt, xsdt->Length)) return;
  const ACPI_SDT_HEADER *mcfg = NULL;
  uint32_t ptr_count = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8U;
  const uint8_t *entries = (const uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER);
  for (uint32_t i = 0; i < ptr_count; i++) {
    uint64_t addr = rd_u64_le(entries + (uint64_t)i * 8ULL);
    if (!addr) continue;
    const ACPI_SDT_HEADER *hdr = (const ACPI_SDT_HEADER *)(uintptr_t)addr;
    if (sig_eq(hdr->Signature, "MCFG", 4) && hdr->Length >= sizeof(ACPI_SDT_HEADER) + 8 && acpi_sum_ok(hdr, hdr->Length)) {
      mcfg = hdr; break;
    }
  }
  if (!mcfg) return;
  uint32_t n_ent = (mcfg->Length - (uint32_t)sizeof(ACPI_SDT_HEADER) - 8U) / (uint32_t)sizeof(ACPI_MCFG_ENTRY);
  const uint8_t *bp = (const uint8_t *)mcfg + sizeof(ACPI_SDT_HEADER) + 8;
  for (uint32_t e = 0; e < n_ent; e++) {
    const ACPI_MCFG_ENTRY *ent = (const ACPI_MCFG_ENTRY *)(bp + e * sizeof(ACPI_MCFG_ENTRY));
    uint64_t ecam = ent->BaseAddress;
    if (!ecam) continue;
    if (!gpu->mcfg_base) gpu->mcfg_base = ecam;
    for (uint32_t bus = ent->StartBus; bus <= ent->EndBus; bus++) {
      for (uint32_t dev = 0; dev < 32; dev++) {
        uint64_t a0 = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15);
        uint32_t id0 = *(volatile uint32_t *)(uintptr_t)a0;
        if ((uint16_t)(id0 & 0xFFFFU) == 0xFFFFU) continue;
        uint8_t ht = *(volatile uint8_t *)(uintptr_t)(a0 + 0x0E);
        uint32_t max_fn = (ht & 0x80U) ? 8U : 1U;
        for (uint32_t fn = 0; fn < max_fn; fn++) {
          uint64_t addr = a0 + ((uint64_t)fn << 12);
          uint32_t id = *(volatile uint32_t *)(uintptr_t)addr;
          if ((uint16_t)(id & 0xFFFFU) == 0xFFFFU) continue;
          gpu->pcie_funcs++;
          uint16_t vid = (uint16_t)(id & 0xFFFFU);
          uint32_t cc = (*(volatile uint32_t *)(uintptr_t)(addr + 0x08U) >> 8) & 0xFFFFFFU;
          if (!gpu->found && is_supported_nvidia_gpu(id)) {
            gpu->found = true; gpu->domain = ent->SegmentGroup;
            gpu->bus = bus; gpu->dev = dev; gpu->fn = fn;
            gpu->vendor_device = id; gpu->ecam_addr = addr;
            uint32_t idx = 0;
            while (idx < 6U) {
              uint32_t cur = idx; bool is_io = false;
              uint64_t b = read_pci_bar(addr, cur, &idx, &is_io);
              if (!is_io) {
                if (cur == 0U) gpu->bar0 = b;
                else if (cur == 1U) gpu->bar1 = b;
                else if (cur == 3U) gpu->bar3 = b;
              }
            }
          } else if (vid == 0x8086U || vid == 0x1AF4U || vid == 0x10ECU || cc == 0x0C0330U || cc == 0x010802U) {
            /* Record NIC (e1000 / virtio-net / RTL8125), xHCI, and NVMe MMIO BARs so Ring-0 page tables map them UC! */
            uint32_t idx = 0;
            while (idx < 6U && g_extra_mmio_cnt < 32U) {
              bool is_io = false;
              uint64_t b = read_pci_bar(addr, idx, &idx, &is_io);
              if (!is_io && b >= 0x100000ULL) {
                g_extra_mmio[g_extra_mmio_cnt].base = b & ~0xFFFULL;
                g_extra_mmio[g_extra_mmio_cnt].size = 2ULL << 20;
                g_extra_mmio_cnt++;
              }
            }
          }
        }
      }
    }
  }
}

/* ---- ESP Firmware Loader & >4 GiB BlockIO OAMD0001 Streamer ---- */

typedef struct { uint64_t pa; uint64_t size; } LoadedBlob;
typedef struct { bool found; uint64_t cgp_pa, cgp_size, shard0_pa, shard0_size, shard1_pa, shard1_size; } StreamedModel;

static uint8_t g_file_info_buf[512] __attribute__((aligned(16)));
static uint8_t g_bio_bounce[16384] __attribute__((aligned(4096)));

static bool load_file_from_vol(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *vol, const uint16_t *path, LoadedBlob *out) {
  EFI_FILE_PROTOCOL *fh = NULL;
  if (vol->Open(vol, &fh, path, EFI_FILE_MODE_READ, 0) != 0 || !fh) return false;
  uint64_t info_sz = sizeof(g_file_info_buf);
  if (fh->GetInfo(fh, &GUID_FILE_INFO, &info_sz, g_file_info_buf) != 0) { fh->Close(fh); return false; }
  uint64_t fsz = rd_u64_le(g_file_info_buf + 8);
  if (fsz == 0 || fsz > (256ULL << 20)) { fh->Close(fh); return false; }
  uint64_t pa = 0;
  if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (fsz + 4095ULL) >> 12, &pa) != 0 || !pa) { fh->Close(fh); return false; }
  uint64_t done = 0;
  while (done < fsz) {
    uint64_t chunk = (fsz - done > (1ULL << 20)) ? (1ULL << 20) : (fsz - done);
    uint64_t got = chunk;
    if (fh->Read(fh, &got, (void *)(uintptr_t)(pa + done)) != 0 || got == 0 || got > chunk) { fh->Close(fh); return false; }
    done += got;
  }
  fh->Close(fh);
  out->pa = pa; out->size = fsz;
  return true;
}

static EFI_FILE_PROTOCOL *find_payload_volume(EFI_HANDLE img_handle, EFI_BOOT_SERVICES *bs, const uint16_t *probe_file) {
  EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
  if (bs->HandleProtocol(img_handle, &GUID_LOADED_IMAGE, (void **)&li) == 0 && li && li->DeviceHandle) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    if (bs->HandleProtocol(li->DeviceHandle, &GUID_SIMPLE_FS, (void **)&sfs) == 0 && sfs) {
      EFI_FILE_PROTOCOL *root = NULL;
      if (sfs->OpenVolume(sfs, &root) == 0 && root) {
        EFI_FILE_PROTOCOL *f = NULL;
        if (root->Open(root, &f, probe_file, EFI_FILE_MODE_READ, 0) == 0 && f) { f->Close(f); return root; }
        root->Close(root);
      }
    }
  }
  uint64_t n = 0; EFI_HANDLE *handles = NULL;
  if (bs->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, &GUID_SIMPLE_FS, NULL, &n, &handles) != 0 || !handles) return NULL;
  EFI_FILE_PROTOCOL *found = NULL;
  for (uint64_t i = 0; i < n; i++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    if (bs->HandleProtocol(handles[i], &GUID_SIMPLE_FS, (void **)&sfs) != 0 || !sfs) continue;
    EFI_FILE_PROTOCOL *root = NULL;
    if (sfs->OpenVolume(sfs, &root) != 0 || !root) continue;
    EFI_FILE_PROTOCOL *f = NULL;
    if (root->Open(root, &f, probe_file, EFI_FILE_MODE_READ, 0) == 0 && f) { f->Close(f); found = root; break; }
    root->Close(root);
  }
  bs->FreePool(handles);
  return found;
}

static bool gpt_name_eq_coax_model(const uint8_t *ent) {
  static const char want[] = "COAX-MODEL-DATA";
  for (int i = 0; i < 15; i++) {
    uint16_t ch = (uint16_t)ent[56 + i * 2] | ((uint16_t)ent[56 + i * 2 + 1] << 8);
    if (ch != (uint16_t)want[i]) return false;
  }
  return ((uint16_t)ent[56 + 30] | ((uint16_t)ent[56 + 31] << 8)) == 0;
}

static bool stream_blockio_bytes(EFI_BLOCK_IO_PROTOCOL *bio, uint64_t first_lba, uint64_t byte_off, uint64_t nbytes, uint64_t dst_pa) {
  uint32_t bs = bio->Media->BlockSize;
  if (bs < 512 || (byte_off % bs) != 0) return false;
  uint64_t cur_lba = first_lba + (byte_off / (uint64_t)bs);
  uint64_t done = 0;
  const uint64_t max_chunk = 4ULL << 20;
  while (done < nbytes) {
    uint64_t rem = nbytes - done;
    uint64_t al = rem - (rem % (uint64_t)bs);
    if (al > 0) {
      uint64_t take = (al > max_chunk) ? max_chunk : al;
      if (bio->ReadBlocks(bio, bio->Media->MediaId, cur_lba, take, (void *)(uintptr_t)(dst_pa + done)) != 0) return false;
      done += take; cur_lba += take / (uint64_t)bs;
    } else {
      if (bio->ReadBlocks(bio, bio->Media->MediaId, cur_lba, (uint64_t)bs, g_bio_bounce) != 0) return false;
      uint8_t *dst = (uint8_t *)(uintptr_t)(dst_pa + done);
      for (uint64_t i = 0; i < rem; i++) dst[i] = g_bio_bounce[i];
      done += rem;
    }
  }
  return true;
}

static bool locate_and_stream_oamd(EFI_BOOT_SERVICES *bs, StreamedModel *out) {
  zero_bytes_fast(out, sizeof(*out));
  static uint8_t lba1[4096] __attribute__((aligned(4096)));
  static uint8_t ents[32768] __attribute__((aligned(4096)));
  static uint8_t hdr512[4096] __attribute__((aligned(4096)));
  uint64_t nh = 0; EFI_HANDLE *hs = NULL;
  if (bs->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, &GUID_BLOCK_IO, NULL, &nh, &hs) != 0 || !hs) return false;
  bool ok = false;
  for (uint64_t d = 0; d < nh && !ok; d++) {
    EFI_BLOCK_IO_PROTOCOL *bio = NULL;
    if (bs->HandleProtocol(hs[d], &GUID_BLOCK_IO, (void **)&bio) != 0 || !bio || !bio->Media || !bio->Media->MediaPresent || bio->Media->LogicalPartition) continue;
    uint32_t sec = bio->Media->BlockSize;
    if (sec < 512 || sec > 4096) continue;
    if (bio->ReadBlocks(bio, bio->Media->MediaId, 1ULL, (uint64_t)sec, lba1) != 0) continue;
    if (!sig_eq((const char *)lba1, "EFI PART", 8)) continue;
    uint64_t part_lba = rd_u64_le(lba1 + 72);
    uint32_t n_ents = rd_u32_le(lba1 + 80), ent_sz = rd_u32_le(lba1 + 84);
    if (n_ents == 0 || n_ents > 128 || ent_sz < 128 || ent_sz > 256) continue;
    uint64_t rsz = ((uint64_t)n_ents * ent_sz + sec - 1ULL) & ~((uint64_t)sec - 1ULL);
    if (rsz > sizeof(ents)) rsz = sizeof(ents) - (sizeof(ents) % sec);
    if (bio->ReadBlocks(bio, bio->Media->MediaId, part_lba, rsz, ents) != 0) continue;
    for (uint32_t i = 0; i < n_ents && (uint64_t)(i + 1) * ent_sz <= rsz; i++) {
      const uint8_t *e = ents + (uint64_t)i * ent_sz;
      if (!gpt_name_eq_coax_model(e)) continue;
      uint64_t flba = rd_u64_le(e + 32);
      if (bio->ReadBlocks(bio, bio->Media->MediaId, flba, (uint64_t)sec, hdr512) != 0) continue;
      if (!sig_eq((const char *)hdr512, "OAMD0001", 8)) continue;
      uint32_t ver = rd_u32_le(hdr512 + 8), scount = rd_u32_le(hdr512 + 12);
      uint64_t cgp_off = rd_u64_le(hdr512 + 16), cgp_len = rd_u64_le(hdr512 + 24);
      uint64_t s0_off  = rd_u64_le(hdr512 + 32), s0_len  = rd_u64_le(hdr512 + 40);
      uint64_t s1_off  = (scount >= 2) ? rd_u64_le(hdr512 + 48) : 0ULL;
      uint64_t s1_len  = (scount >= 2) ? rd_u64_le(hdr512 + 56) : 0ULL;
      if (ver != 1 || scount < 1 || cgp_len == 0 || s0_len == 0) continue;

      com1_str("EFI_M3OS_STREAM: shards="); com1_dec64(scount);
      com1_str(" s0_mb="); com1_dec64(s0_len >> 20);
      com1_str(" s1_mb="); com1_dec64(s1_len >> 20);
      com1_str("\r\n");

      uint64_t cgp_pa = 0, s0_pa = 0, s1_pa = 0;
      if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (cgp_len + 4095ULL) >> 12, &cgp_pa) != 0 ||
          bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (s0_len + 4095ULL) >> 12, &s0_pa) != 0) break;
      if (s1_len > 0 && bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (s1_len + 4095ULL) >> 12, &s1_pa) != 0) break;
      if (!stream_blockio_bytes(bio, flba, cgp_off, cgp_len, cgp_pa)) break;
      if (!stream_blockio_bytes(bio, flba, s0_off, s0_len, s0_pa)) break;
      if (s1_len > 0 && !stream_blockio_bytes(bio, flba, s1_off, s1_len, s1_pa)) break;
      com1_str("EFI_M3OS_STREAM: COMPLETE\r\n");
      out->found = true; out->cgp_pa = cgp_pa; out->cgp_size = cgp_len;
      out->shard0_pa = s0_pa; out->shard0_size = s0_len;
      out->shard1_pa = s1_pa; out->shard1_size = s1_len;
      ok = true;
      break;
    }
  }
  bs->FreePool(hs);
  return ok;
}

/* ---- Private 64-bit GDT, 256-Gate IDT, SSE/FXSR & 4-Level Page Tables ---- */

typedef struct __attribute__((packed)) { uint16_t limit; uint64_t base; } DescPtr;
typedef struct __attribute__((packed)) {
  uint16_t offset_lo; uint16_t selector; uint8_t ist; uint8_t type_attr;
  uint16_t offset_mid; uint32_t offset_hi; uint32_t zero;
} IdtGate;

static uint64_t g_gdt[3] __attribute__((aligned(16))) = {
  0x0000000000000000ULL, 0x00AF9A000000FFFFULL, 0x00CF92000000FFFFULL,
};
static IdtGate g_idt[256] __attribute__((aligned(16)));
static uint8_t g_ring0_stack[524288] __attribute__((aligned(4096)));

_Noreturn void oa_m3os_exception_handler(uint64_t vec, uint64_t err, uint64_t rip, uint64_t cr2) {
  com1_str("CPU_EXCEPTION vec="); com1_hex64(vec);
  com1_str(" err="); com1_hex64(err);
  com1_str(" rip="); com1_hex64(rip);
  com1_str(" cr2="); com1_hex64(cr2);
  com1_str("\r\n");
  halt_or_poweroff();
}

__asm__(
  ".text\n"
  ".macro M3OS_NOERR vec\n"
  ".globl m3os_isr_\\vec\n"
  "m3os_isr_\\vec:\n"
  "  pushq $0\n  pushq $\\vec\n  jmp m3os_isr_common\n"
  ".endm\n"
  ".macro M3OS_ERR vec\n"
  ".globl m3os_isr_\\vec\n"
  "m3os_isr_\\vec:\n"
  "  pushq $\\vec\n  jmp m3os_isr_common\n"
  ".endm\n"
  "M3OS_NOERR 0\n"  "M3OS_NOERR 1\n"  "M3OS_NOERR 2\n"  "M3OS_NOERR 3\n"
  "M3OS_NOERR 4\n"  "M3OS_NOERR 5\n"  "M3OS_NOERR 6\n"  "M3OS_NOERR 7\n"
  "M3OS_ERR   8\n"  "M3OS_NOERR 9\n"  "M3OS_ERR   10\n" "M3OS_ERR   11\n"
  "M3OS_ERR   12\n" "M3OS_ERR   13\n" "M3OS_ERR   14\n" "M3OS_NOERR 15\n"
  "M3OS_NOERR 16\n" "M3OS_ERR   17\n" "M3OS_NOERR 18\n" "M3OS_NOERR 19\n"
  "M3OS_NOERR 20\n" "M3OS_ERR   21\n" "M3OS_NOERR 22\n" "M3OS_NOERR 23\n"
  "M3OS_NOERR 24\n" "M3OS_NOERR 25\n" "M3OS_NOERR 26\n" "M3OS_NOERR 27\n"
  "M3OS_NOERR 28\n" "M3OS_ERR   29\n" "M3OS_ERR   30\n" "M3OS_NOERR 31\n"
  ".globl m3os_isr_irq\n"
  "m3os_isr_irq:\n"
  "  pushq $0\n  pushq $255\n  jmp m3os_isr_common\n"
  "m3os_isr_common:\n"
  "  movq 0(%rsp), %rcx\n"
  "  movq 8(%rsp), %rdx\n"
  "  movq 16(%rsp), %r8\n"
  "  movq %cr2, %r9\n"
  "  andq $-16, %rsp\n"
  "  subq $32, %rsp\n"
  "  call oa_m3os_exception_handler\n"
  "1: cli; hlt; jmp 1b\n"
  ".globl m3os_switch_stack_and_call\n"
  "m3os_switch_stack_and_call:\n"
  "  movq %rdx, %rsp\n"
  "  andq $-16, %rsp\n"
  "  subq $32, %rsp\n"
  "  movq %rcx, %rax\n"
  "  call *%rax\n"
  "2: cli; hlt; jmp 2b\n"
);

extern void m3os_isr_0(void);  extern void m3os_isr_1(void);  extern void m3os_isr_2(void);  extern void m3os_isr_3(void);
extern void m3os_isr_4(void);  extern void m3os_isr_5(void);  extern void m3os_isr_6(void);  extern void m3os_isr_7(void);
extern void m3os_isr_8(void);  extern void m3os_isr_9(void);  extern void m3os_isr_10(void); extern void m3os_isr_11(void);
extern void m3os_isr_12(void); extern void m3os_isr_13(void); extern void m3os_isr_14(void); extern void m3os_isr_15(void);
extern void m3os_isr_16(void); extern void m3os_isr_17(void); extern void m3os_isr_18(void); extern void m3os_isr_19(void);
extern void m3os_isr_20(void); extern void m3os_isr_21(void); extern void m3os_isr_22(void); extern void m3os_isr_23(void);
extern void m3os_isr_24(void); extern void m3os_isr_25(void); extern void m3os_isr_26(void); extern void m3os_isr_27(void);
extern void m3os_isr_28(void); extern void m3os_isr_29(void); extern void m3os_isr_30(void); extern void m3os_isr_31(void);
extern void m3os_isr_irq(void);
extern _Noreturn void m3os_switch_stack_and_call(void (*fn)(void), uint64_t stack_top);

static void set_idt_gate(uint32_t vec, uint64_t fn) {
  g_idt[vec].offset_lo = (uint16_t)(fn & 0xFFFFU);
  g_idt[vec].selector = 0x08; g_idt[vec].ist = 0; g_idt[vec].type_attr = 0x8E;
  g_idt[vec].offset_mid = (uint16_t)((fn >> 16) & 0xFFFFU);
  g_idt[vec].offset_hi = (uint32_t)((fn >> 32) & 0xFFFFFFFFU);
  g_idt[vec].zero = 0;
}

static void install_gdt_and_idt(void) {
  __asm__ volatile("cli");
  DescPtr gdtr = {(uint16_t)(sizeof(g_gdt) - 1), (uint64_t)(uintptr_t)g_gdt};
  __asm__ volatile(
    "lgdt (%0)\n\t"
    "movw $0x10, %%ax\n\tmovw %%ax, %%ds\n\tmovw %%ax, %%es\n\t"
    "movw %%ax, %%fs\n\tmovw %%ax, %%gs\n\tmovw %%ax, %%ss\n\t"
    "pushq $0x08\n\tleaq 1f(%%rip), %%rax\n\tpushq %%rax\n\tlretq\n\t1:\n\t"
    : : "r"(&gdtr) : "rax", "memory");
  set_idt_gate(0,  (uintptr_t)m3os_isr_0);  set_idt_gate(1,  (uintptr_t)m3os_isr_1);
  set_idt_gate(2,  (uintptr_t)m3os_isr_2);  set_idt_gate(3,  (uintptr_t)m3os_isr_3);
  set_idt_gate(4,  (uintptr_t)m3os_isr_4);  set_idt_gate(5,  (uintptr_t)m3os_isr_5);
  set_idt_gate(6,  (uintptr_t)m3os_isr_6);  set_idt_gate(7,  (uintptr_t)m3os_isr_7);
  set_idt_gate(8,  (uintptr_t)m3os_isr_8);  set_idt_gate(9,  (uintptr_t)m3os_isr_9);
  set_idt_gate(10, (uintptr_t)m3os_isr_10); set_idt_gate(11, (uintptr_t)m3os_isr_11);
  set_idt_gate(12, (uintptr_t)m3os_isr_12); set_idt_gate(13, (uintptr_t)m3os_isr_13);
  set_idt_gate(14, (uintptr_t)m3os_isr_14); set_idt_gate(15, (uintptr_t)m3os_isr_15);
  set_idt_gate(16, (uintptr_t)m3os_isr_16); set_idt_gate(17, (uintptr_t)m3os_isr_17);
  set_idt_gate(18, (uintptr_t)m3os_isr_18); set_idt_gate(19, (uintptr_t)m3os_isr_19);
  set_idt_gate(20, (uintptr_t)m3os_isr_20); set_idt_gate(21, (uintptr_t)m3os_isr_21);
  set_idt_gate(22, (uintptr_t)m3os_isr_22); set_idt_gate(23, (uintptr_t)m3os_isr_23);
  set_idt_gate(24, (uintptr_t)m3os_isr_24); set_idt_gate(25, (uintptr_t)m3os_isr_25);
  set_idt_gate(26, (uintptr_t)m3os_isr_26); set_idt_gate(27, (uintptr_t)m3os_isr_27);
  set_idt_gate(28, (uintptr_t)m3os_isr_28); set_idt_gate(29, (uintptr_t)m3os_isr_29);
  set_idt_gate(30, (uintptr_t)m3os_isr_30); set_idt_gate(31, (uintptr_t)m3os_isr_31);
  for (uint32_t v = 32; v < 256; v++) set_idt_gate(v, (uintptr_t)m3os_isr_irq);
  DescPtr idtr = {(uint16_t)(sizeof(g_idt) - 1), (uint64_t)(uintptr_t)g_idt};
  __asm__ volatile("lidt (%0)" : : "r"(&idtr) : "memory");
}

static void enable_sse_fxsr(void) {
  uint64_t cr0 = read_cr0();
  cr0 &= ~(1ULL << 2); cr0 |= (1ULL << 1); write_cr0(cr0);
  uint64_t cr4 = read_cr4();
  cr4 |= (1ULL << 9) | (1ULL << 10); write_cr4(cr4);
}

#define PT_FLAG_P  0x001ULL
#define PT_FLAG_RW 0x002ULL
#define PT_FLAG_PS 0x080ULL
#define PT_UC_BITS (0x008ULL | 0x010ULL)

static uint64_t g_pt_root = 0, g_pt_next = 0, g_pt_limit = 0;

static uint64_t pt_alloc_page(void) {
  if (g_pt_next + 4096ULL > g_pt_limit) { com1_str("PT_OOM\r\n"); halt_or_poweroff(); }
  uint64_t pa = g_pt_next; g_pt_next += 4096ULL;
  zero_bytes_fast((void *)(uintptr_t)pa, 4096ULL);
  return pa;
}

static uint64_t *pt_walk_slot(uint64_t va, uint32_t leaf_shift) {
  uint64_t tbl = g_pt_root;
  for (uint32_t shift = 39; shift > leaf_shift; shift -= 9) {
    uint64_t idx = (va >> shift) & 511ULL;
    uint64_t *slot = (uint64_t *)(uintptr_t)(tbl + idx * 8ULL);
    uint64_t entry = *slot;
    if (!(entry & PT_FLAG_P)) {
      uint64_t child = pt_alloc_page();
      *slot = child | PT_FLAG_P | PT_FLAG_RW;
      tbl = child;
    } else if (entry & PT_FLAG_PS) {
      uint64_t child = pt_alloc_page();
      uint64_t base = entry & ~0x1FFFFFULL;
      uint64_t flags = (entry & 0x1BULL);
      if (entry & (1ULL << 12)) flags |= (1ULL << 7);
      uint64_t *pt = (uint64_t *)(uintptr_t)child;
      for (uint64_t k = 0; k < 512ULL; k++) pt[k] = (base + k * 4096ULL) | flags;
      *slot = child | PT_FLAG_P | PT_FLAG_RW;
      tbl = child;
    } else {
      tbl = entry & ~0xFFFULL;
    }
  }
  return (uint64_t *)(uintptr_t)(tbl + ((va >> leaf_shift) & 511ULL) * 8ULL);
}

static void pt_map_identity(uint64_t start_pa, uint64_t num_pages_4k, uint64_t cache_bits) {
  uint64_t pa = start_pa & ~0xFFFULL, rem = num_pages_4k;
  while (rem > 0) {
    if (pa >= (1ULL << 47)) return;
    if (rem >= 512ULL && (pa & 0x1FFFFFULL) == 0ULL) {
      *pt_walk_slot(pa, 21) = pa | cache_bits | PT_FLAG_PS | PT_FLAG_RW | PT_FLAG_P;
      pa += 0x200000ULL; rem -= 512ULL;
    } else {
      *pt_walk_slot(pa, 12) = pa | cache_bits | PT_FLAG_RW | PT_FLAG_P;
      pa += 4096ULL; rem -= 1ULL;
    }
  }
}

static void install_pat_and_cr3(uint64_t new_cr3) {
  uint64_t cr0 = read_cr0(), cr4 = read_cr4();
  write_cr0((cr0 | (1ULL << 30)) & ~(1ULL << 29));
  __asm__ volatile("wbinvd" ::: "memory");
  write_cr4(cr4 & ~(1ULL << 7));
  write_cr3(read_cr3());
  wrmsr(0x277U, 0x0007040100070406ULL);
  __asm__ volatile("wbinvd" ::: "memory");
  write_cr3(new_cr3);
  write_cr0(cr0);
  write_cr4(cr4);
}

/* ---- Static 4 KiB-Aligned BSS Arenas ---- */

static uint8_t               g_mmap_buf[131072]     __attribute__((aligned(16)));
static uint32_t              g_fb[1280 * 800]       __attribute__((aligned(4096)));
static coax_t_WmState        g_wm[1]                __attribute__((aligned(64)));
static coax_t_AppRegistry    g_reg[1]               __attribute__((aligned(64)));
static coax_t_SvmCompiler    g_comp[1]              __attribute__((aligned(64)));
static coax_t_SvmProgram     g_scratch[1]           __attribute__((aligned(64)));
static coax_t_AppWriteResult g_wres[1]              __attribute__((aligned(64)));
static coax_t_SvmExecResult  g_eres[1]              __attribute__((aligned(64)));
static coax_t_ToolCall       g_tc[1]                __attribute__((aligned(64)));
static coax_t_NetStack       g_ns[1]                __attribute__((aligned(64)));

static const uint16_t PATH_GSP_DAT[]    = {'\\', 'G', 'S', 'P', '.', 'D', 'A', 'T', 0};
static const uint16_t PATH_BOOTER_BIN[] = {'\\', 'B', 'O', 'O', 'T', 'E', 'R', '.', 'B', 'I', 'N', 0};

#define HW_DMA_ARENA_BYTES  0x02800000ULL
#define HW_FW_IMG_BYTES     0x06000000ULL
#define HW_FW_FRAMES_COUNT  24576ULL
#define HW_PT_POOL_BYTES    0x01000000ULL
#define HW_LAUNCH_BYTES     0x04000000ULL
#define HW_WORK_BYTES       0x02000000ULL

typedef struct {
  PciGpuInfo    gpu;
  LoadedBlob    gsp_blob, booter_blob;
  StreamedModel model;
  uint64_t      fw_img_pa, fw_frames_pa, dma_pa, pt_pool_pa, launch_pa, work_pa, ctx_pa;
  uint64_t      tsc_per_ms, final_map_size, final_desc_size;
} OsSiliconBoot;

static OsSiliconBoot g_osboot;

static void run_m3os_silicon_on_private_stack(void) {
  OsSiliconBoot *sb = &g_osboot;

  /* Build fresh 4-level x86_64 identity page tables covering ALL RAM + GOP FB + NIC BARs + ECAM + 64-bit GPU BAR0/1/3! */
  g_pt_root = sb->pt_pool_pa; g_pt_next = sb->pt_pool_pa; g_pt_limit = sb->pt_pool_pa + HW_PT_POOL_BYTES;
  (void)pt_alloc_page();

  if (sb->final_desc_size >= 40ULL) {
    for (uint64_t off = 0; off + sb->final_desc_size <= sb->final_map_size; off += sb->final_desc_size) {
      const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)(g_mmap_buf + off);
      if (d->Type == 0 || d->Type == 8 || d->Type > 10 || d->NumberOfPages == 0) continue;
      pt_map_identity(d->PhysicalStart, d->NumberOfPages, (d->Attribute & 8ULL) ? 0ULL : PT_UC_BITS);
    }
  }
  pt_map_identity(sb->gsp_blob.pa, (sb->gsp_blob.size + 4095ULL) >> 12, 0ULL);
  pt_map_identity(sb->booter_blob.pa, (sb->booter_blob.size + 4095ULL) >> 12, 0ULL);
  pt_map_identity(sb->fw_img_pa, HW_FW_IMG_BYTES >> 12, 0ULL);
  pt_map_identity(sb->fw_frames_pa, (HW_FW_FRAMES_COUNT * 8ULL + 4095ULL) >> 12, 0ULL);
  pt_map_identity(sb->dma_pa, HW_DMA_ARENA_BYTES >> 12, 0ULL);
  pt_map_identity(sb->pt_pool_pa, HW_PT_POOL_BYTES >> 12, 0ULL);
  pt_map_identity(sb->launch_pa, HW_LAUNCH_BYTES >> 12, 0ULL);
  pt_map_identity(sb->work_pa, HW_WORK_BYTES >> 12, 0ULL);
  pt_map_identity(sb->ctx_pa, (sizeof(Q4SiliconCtx) + 4095ULL) >> 12, 0ULL);
  pt_map_identity(sb->model.cgp_pa, (sb->model.cgp_size + 4095ULL) >> 12, 0ULL);
  pt_map_identity(sb->model.shard0_pa, (sb->model.shard0_size + 4095ULL) >> 12, 0ULL);
  if (sb->model.shard1_size > 0) pt_map_identity(sb->model.shard1_pa, (sb->model.shard1_size + 4095ULL) >> 12, 0ULL);

  /* Map GOP framebuffer, MCFG ECAM (64 MiB), NIC MMIO BARs, and 64-bit RTX 4080 BAR0/1/3 as UC! */
  if (g_gop_base && g_gop_size) pt_map_identity(g_gop_base, (g_gop_size + 4095ULL) >> 12, PT_UC_BITS);
  if (sb->gpu.mcfg_base) pt_map_identity(sb->gpu.mcfg_base, 16384ULL, PT_UC_BITS);
  if (sb->gpu.ecam_addr) pt_map_identity(sb->gpu.ecam_addr & ~0xFFFULL, 1ULL, PT_UC_BITS);
  for (uint32_t i = 0; i < g_extra_mmio_cnt; i++) {
    pt_map_identity(g_extra_mmio[i].base, (g_extra_mmio[i].size + 4095ULL) >> 12, PT_UC_BITS);
  }
  if (sb->gpu.bar0 && sb->gpu.bar0_size) pt_map_identity(sb->gpu.bar0, (sb->gpu.bar0_size + 4095ULL) >> 12, PT_UC_BITS);
  if (sb->gpu.bar1 && sb->gpu.bar1_size) pt_map_identity(sb->gpu.bar1, (sb->gpu.bar1_size + 4095ULL) >> 12, PT_UC_BITS);
  if (sb->gpu.bar3 && sb->gpu.bar3_size) pt_map_identity(sb->gpu.bar3, (sb->gpu.bar3_size + 4095ULL) >> 12, PT_UC_BITS);

  install_pat_and_cr3(g_pt_root);
  zero_bytes_fast((void *)(uintptr_t)sb->dma_pa, HW_DMA_ARENA_BYTES);
  zero_bytes_fast((void *)(uintptr_t)sb->launch_pa, HW_LAUNCH_BYTES);

  uint64_t gpu_info[16];
  zero_bytes_fast(gpu_info, sizeof(gpu_info));
  uint32_t bdf = (sb->gpu.bus << 8) | (sb->gpu.dev << 3) | sb->gpu.fn;
  uint32_t brc = oa_hw_gpu_boot(
      read_cr3(), rdmsr(0x277U), sb->gpu.pcie_funcs, sb->gpu.domain, bdf,
      sb->gpu.vendor_device, sb->gpu.ecam_addr, sb->gpu.bar0, sb->gpu.bar1, sb->gpu.bar3,
      (coax_rv_u8){(const uint8_t *)(uintptr_t)sb->gsp_blob.pa, (int64_t)sb->gsp_blob.size},
      (coax_rv_u8){(const uint8_t *)(uintptr_t)sb->booter_blob.pa, (int64_t)sb->booter_blob.size},
      sb->fw_img_pa, (coax_v_u8){(uint8_t *)(uintptr_t)sb->fw_img_pa, (int64_t)HW_FW_IMG_BYTES},
      (coax_v_u64){(uint64_t *)(uintptr_t)sb->fw_frames_pa, (int64_t)HW_FW_FRAMES_COUNT},
      sb->dma_pa, (coax_v_u8){(uint8_t *)(uintptr_t)sb->dma_pa, (int64_t)HW_DMA_ARENA_BYTES},
      (coax_v_u64){gpu_info, 16});
  if (brc != 0) {
    com1_str("M3_SELF_EVOLVING_SILICON_FAIL gpu_boot_rc="); com1_dec64(brc); com1_str("\r\n");
    halt_or_poweroff();
  }

  Q4SiliconInit si;
  zero_bytes_fast(&si, sizeof(si));
  for (int i = 0; i < 16; i++) si.gpu_info[i] = gpu_info[i];
  si.dma_pa = sb->dma_pa; si.dma = (uint8_t *)(uintptr_t)sb->dma_pa;
  si.launch_pa = sb->launch_pa; si.launch_size = HW_LAUNCH_BYTES;
  si.shard0_pa = sb->model.shard0_pa; si.shard0_size = sb->model.shard0_size;
  si.shard1_pa = sb->model.shard1_pa; si.shard1_size = sb->model.shard1_size;
  si.work_pa = sb->work_pa; si.work_size = HW_WORK_BYTES;
  si.cgp_ptr = (const uint8_t *)(uintptr_t)sb->model.cgp_pa; si.cgp_size = sb->model.cgp_size;
  si.tsc_per_ms = sb->tsc_per_ms;

  Q4SiliconCtx *ctx = (Q4SiliconCtx *)(uintptr_t)sb->ctx_pa;
  int irc = q4_silicon_init(ctx, &si);
  if (irc != 0) {
    com1_str("M3_SELF_EVOLVING_SILICON_FAIL qwen4_init_rc="); com1_dec32(irc); com1_str("\r\n");
    halt_or_poweroff();
  }
  g_q4_ctx = ctx;

  /* Start Ring-0 OS monotonic clock cleanly now that GPU + 35GB model are live! */
  oa_time_calibrate(sb->tsc_per_ms, oa_rdtsc());

  (void)oa_m3_os_main(
    g_gop_w, g_gop_h, g_gop_stride, g_gop_fmt, g_gop_base,
    sb->gpu.mcfg_base, read_cr3(), rdmsr(0x277U),
    (coax_v_u32){g_fb, (int64_t)(1280 * 800)},
    (coax_v_t_WmState){g_wm, 1},
    (coax_v_t_AppRegistry){g_reg, 1},
    (coax_v_t_SvmCompiler){g_comp, 1},
    (coax_v_t_SvmProgram){g_scratch, 1},
    (coax_v_t_AppWriteResult){g_wres, 1},
    (coax_v_t_SvmExecResult){g_eres, 1},
    (coax_v_t_ToolCall){g_tc, 1},
    (coax_v_t_NetStack){g_ns, 1});

  halt_or_poweroff();
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
  com1_init();
  com1_str("EFI_M3OS_ENTRY: COM1 online\r\n");

  EFI_BOOT_SERVICES *bs = SystemTable->BootServices;
  if (bs->SetWatchdogTimer) bs->SetWatchdogTimer(0, 0, 0, NULL);

  /* Locate GOP & prefer native 1280x800 mode (falling back cleanly to current mode). */
  EFI_GOP *gop = NULL;
  if (bs->LocateProtocol && bs->LocateProtocol(&GUID_GOP, NULL, (void **)&gop) == 0 && gop && gop->Mode) {
    if (gop->QueryMode && gop->SetMode) {
      for (uint32_t m = 0; m < gop->Mode->MaxMode; m++) {
        uint64_t sz = 0; EFI_GOP_MODE_INFO *info = NULL;
        if (gop->QueryMode(gop, m, &sz, &info) == 0 && info && info->PixelFormat != 3) {
          if (info->HorizontalResolution == 1280 && info->VerticalResolution == 800) {
            (void)gop->SetMode(gop, m);
            break;
          }
        }
      }
    }
    if (gop->Mode->Info) {
      g_gop_base = gop->Mode->FrameBufferBase;
      g_gop_size = gop->Mode->FrameBufferSize;
      g_gop_w = gop->Mode->Info->HorizontalResolution;
      g_gop_h = gop->Mode->Info->VerticalResolution;
      g_gop_stride = gop->Mode->Info->PixelsPerScanLine;
      g_gop_fmt = gop->Mode->Info->PixelFormat;
    }
  }

  /* Discover ACPI MCFG ECAM, NIC BARs & physical NVIDIA GA10x/AD10x GPU */
  zero_bytes_fast(&g_osboot, sizeof(g_osboot));
  discover_pcie_and_devices(SystemTable, &g_osboot.gpu);

  uint64_t t0 = oa_rdtsc();
  if (bs->Stall) {
    for (int i = 0; i < 5; i++) (void)bs->Stall(10000ULL);
  }
  uint64_t t1 = oa_rdtsc();
  g_osboot.tsc_per_ms = (t1 > t0) ? ((t1 - t0) / 50ULL) : 2000000ULL;

  bool silicon_mode = false;
  if (g_osboot.gpu.found) {
    probe_pci_bar_sizes(bs, &g_osboot.gpu);
    com1_str("EFI_M3OS_GPU: detected 10de:");
    com1_hex64((uint64_t)(g_osboot.gpu.vendor_device >> 16));
    com1_str(" gop="); com1_dec64(g_gop_w); com1_putc('x'); com1_dec64(g_gop_h);
    com1_str(" nics_mmio="); com1_dec64(g_extra_mmio_cnt);
    com1_str("\r\n");

    EFI_FILE_PROTOCOL *vol = find_payload_volume(ImageHandle, bs, PATH_GSP_DAT);
    if (!vol ||
        !load_file_from_vol(bs, vol, PATH_GSP_DAT, &g_osboot.gsp_blob) ||
        !load_file_from_vol(bs, vol, PATH_BOOTER_BIN, &g_osboot.booter_blob)) {
      com1_str("EFI_M3OS_ERR: failed to load \\GSP.DAT or \\BOOTER.BIN from ESP\r\n");
      halt_or_poweroff();
    }
    vol->Close(vol);

    if (!locate_and_stream_oamd(bs, &g_osboot.model)) {
      com1_str("EFI_M3OS_ERR: failed to locate/stream GPT COAX-MODEL-DATA OAMD0001\r\n");
      halt_or_poweroff();
    }

    if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_FW_IMG_BYTES >> 12, &g_osboot.fw_img_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (HW_FW_FRAMES_COUNT * 8ULL + 4095ULL) >> 12, &g_osboot.fw_frames_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_DMA_ARENA_BYTES >> 12, &g_osboot.dma_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_PT_POOL_BYTES >> 12, &g_osboot.pt_pool_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_LAUNCH_BYTES >> 12, &g_osboot.launch_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_WORK_BYTES >> 12, &g_osboot.work_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (sizeof(Q4SiliconCtx) + 4095ULL) >> 12, &g_osboot.ctx_pa) != 0) {
      com1_str("EFI_M3OS_ERR: AllocatePages failed\r\n");
      halt_or_poweroff();
    }
    silicon_mode = true;
  }

  /* ExitBootServices retry loop with zero intervening allocations. */
  bool exited = false;
  for (int attempt = 0; attempt < 8; attempt++) {
    uint64_t map_size = sizeof(g_mmap_buf);
    uint64_t map_key = 0, desc_size = 0;
    uint32_t desc_ver = 0;
    EFI_STATUS st = bs->GetMemoryMap(&map_size, g_mmap_buf, &map_key, &desc_size, &desc_ver);
    if (st != 0) continue;
    st = bs->ExitBootServices(ImageHandle, map_key);
    if (st == 0) {
      g_osboot.final_map_size = map_size;
      g_osboot.final_desc_size = desc_size;
      exited = true;
      break;
    }
  }
  if (!exited) {
    com1_str("EFI_M3OS_ENTRY: ExitBootServices FAILED\r\n");
    halt_or_poweroff();
  }

  install_gdt_and_idt();
  enable_sse_fxsr();

  if (silicon_mode) {
    m3os_switch_stack_and_call(run_m3os_silicon_on_private_stack,
                               (uint64_t)(uintptr_t)(g_ring0_stack + sizeof(g_ring0_stack)));
  }

  /* Non-VFIO Rehearsal Mode: identical zero-regression M3 self-evolving OS path. */
  oa_time_calibrate(g_osboot.tsc_per_ms, oa_rdtsc());
  (void)oa_m3_os_main(
    g_gop_w, g_gop_h, g_gop_stride, g_gop_fmt, g_gop_base,
    g_osboot.gpu.mcfg_base, read_cr3(), rdmsr(0x277U),
    (coax_v_u32){g_fb, (int64_t)(1280 * 800)},
    (coax_v_t_WmState){g_wm, 1},
    (coax_v_t_AppRegistry){g_reg, 1},
    (coax_v_t_SvmCompiler){g_comp, 1},
    (coax_v_t_SvmProgram){g_scratch, 1},
    (coax_v_t_AppWriteResult){g_wres, 1},
    (coax_v_t_SvmExecResult){g_eres, 1},
    (coax_v_t_ToolCall){g_tc, 1},
    (coax_v_t_NetStack){g_ns, 1});

  halt_or_poweroff();
}
