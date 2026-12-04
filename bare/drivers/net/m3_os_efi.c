/* Firm reason: 1 (freestanding zero-libc UEFI PE32+ entry selecting native 1280x800 GOP mode, ACPI MCFG ECAM discovery, RDTSC calibration, GDT/IDT/SSE, and static BSS arenas bridging to Ring-0 Coax M3 self-evolving OS) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "m3_os_main.h"
#include "nic_boundary.h"

int _fltused = 0;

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
static inline uint64_t read_cr4(void) { uint64_t v; __asm__ volatile("movq %%cr4, %0" : "=r"(v)); return v; }
static inline void write_cr4(uint64_t v) { __asm__ volatile("movq %0, %%cr4" : : "r"(v) : "memory"); }
static inline uint64_t rdmsr(uint32_t msr) {
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
}
static inline uint64_t read_tsc(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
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

static void com1_dec32(int32_t v) {
  char buf[16];
  int n = 0;
  uint32_t u = (v < 0) ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
  if (v < 0) com1_putc('-');
  if (u == 0) { com1_putc('0'); return; }
  while (u > 0 && n < 15) { buf[n++] = (char)('0' + (u % 10)); u /= 10; }
  while (n > 0) com1_putc((uint8_t)buf[--n]);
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

/* ---- UEFI 2.10 Minimal Tables + GOP QueryMode/SetMode ---- */

#define EFIAPI __attribute__((ms_abi))
typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;

typedef struct { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } EFI_GUID;
typedef struct { uint64_t Signature; uint32_t Revision; uint32_t HeaderSize; uint32_t CRC32; uint32_t Reserved; } EFI_TABLE_HEADER;
typedef struct { EFI_GUID VendorGuid; void *VendorTable; } EFI_CONFIGURATION_TABLE;

typedef EFI_STATUS(EFIAPI *EFI_GET_MEMORY_MAP)(uint64_t *, void *, uint64_t *, uint64_t *, uint32_t *);
typedef EFI_STATUS(EFIAPI *EFI_EXIT_BOOT_SERVICES)(EFI_HANDLE, uint64_t);
typedef EFI_STATUS(EFIAPI *EFI_STALL)(uint64_t Microseconds);
typedef EFI_STATUS(EFIAPI *EFI_SET_WATCHDOG_TIMER)(uint64_t, uint64_t, uint64_t, uint16_t *);
typedef EFI_STATUS(EFIAPI *EFI_LOCATE_PROTOCOL)(const EFI_GUID *, void *, void **);

typedef struct {
  EFI_TABLE_HEADER Hdr;
  void *RaiseTPL;
  void *RestoreTPL;
  void *AllocatePages;
  void *FreePages;
  EFI_GET_MEMORY_MAP GetMemoryMap;
  void *AllocatePool;
  void *FreePool;
  void *CreateEvent;
  void *SetTimer;
  void *WaitForEvent;
  void *SignalEvent;
  void *CloseEvent;
  void *CheckEvent;
  void *InstallProtocolInterface;
  void *ReinstallProtocolInterface;
  void *UninstallProtocolInterface;
  void *HandleProtocol;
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
  void *LocateHandleBuffer;
  EFI_LOCATE_PROTOCOL LocateProtocol;
} EFI_BOOT_SERVICES;

_Static_assert(offsetof(EFI_BOOT_SERVICES, GetMemoryMap) == 56, "GetMemoryMap offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, ExitBootServices) == 232, "ExitBootServices offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, Stall) == 248, "Stall offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateProtocol) == 320, "LocateProtocol offset");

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
  uint32_t Version;
  uint32_t HorizontalResolution;
  uint32_t VerticalResolution;
  uint32_t PixelFormat;
  EFI_PIXEL_BITMASK PixelInformation;
  uint32_t PixelsPerScanLine;
} EFI_GOP_MODE_INFO;

typedef struct {
  uint32_t MaxMode;
  uint32_t Mode;
  EFI_GOP_MODE_INFO *Info;
  uint64_t SizeOfInfo;
  uint64_t FrameBufferBase;
  uint64_t FrameBufferSize;
} EFI_GOP_MODE;

typedef struct EFI_GOP EFI_GOP;
typedef EFI_STATUS(EFIAPI *EFI_GOP_QUERY_MODE)(EFI_GOP *, uint32_t, uint64_t *, EFI_GOP_MODE_INFO **);
typedef EFI_STATUS(EFIAPI *EFI_GOP_SET_MODE)(EFI_GOP *, uint32_t);

struct EFI_GOP {
  EFI_GOP_QUERY_MODE QueryMode;
  EFI_GOP_SET_MODE SetMode;
  void *Blt;
  EFI_GOP_MODE *Mode;
};

static const EFI_GUID GUID_GOP = {0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};
static const EFI_GUID GUID_ACPI_20 = {0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};

/* ---- ACPI 2.0 MCFG ECAM Base Discovery ---- */

typedef struct __attribute__((packed)) {
  char Signature[8]; uint8_t Checksum; char OemId[6]; uint8_t Revision;
  uint32_t RsdtAddress; uint32_t Length; uint64_t XsdtAddress;
  uint8_t ExtendedChecksum; uint8_t Reserved[3];
} ACPI_RSDP_20;

typedef struct __attribute__((packed)) {
  char Signature[4]; uint32_t Length; uint8_t Revision; uint8_t Checksum;
  char OemId[6]; char OemTableId[8]; uint32_t OemRevision;
  uint32_t CreatorId; uint32_t CreatorRevision;
} ACPI_SDT_HEADER;

typedef struct __attribute__((packed)) {
  uint64_t BaseAddress; uint16_t SegmentGroup; uint8_t StartBus; uint8_t EndBus; uint32_t Reserved;
} ACPI_MCFG_ENTRY;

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
static uint64_t rd_u64_ua(const uint8_t *p) {
  uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | (uint64_t)p[i];
  return v;
}

static uint64_t discover_mcfg_ecam(const EFI_SYSTEM_TABLE *st) {
  const ACPI_RSDP_20 *rsdp = NULL;
  for (uint64_t i = 0; i < st->NumberOfTableEntries; i++) {
    if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &GUID_ACPI_20)) {
      rsdp = (const ACPI_RSDP_20 *)st->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (!rsdp || !sig_eq(rsdp->Signature, "RSD PTR ", 8) || !acpi_sum_ok(rsdp, 20)) return 0;
  if (rsdp->Revision < 2 || rsdp->Length < 36 || !acpi_sum_ok(rsdp, rsdp->Length) || !rsdp->XsdtAddress) return 0;
  const ACPI_SDT_HEADER *xsdt = (const ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
  if (!sig_eq(xsdt->Signature, "XSDT", 4) || xsdt->Length < sizeof(ACPI_SDT_HEADER) || !acpi_sum_ok(xsdt, xsdt->Length)) return 0;
  uint32_t n = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8U;
  const uint8_t *ents = (const uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER);
  for (uint32_t i = 0; i < n; i++) {
    uint64_t a = rd_u64_ua(ents + (uint64_t)i * 8U);
    if (!a) continue;
    const ACPI_SDT_HEADER *mcfg = (const ACPI_SDT_HEADER *)(uintptr_t)a;
    if (sig_eq(mcfg->Signature, "MCFG", 4) && mcfg->Length >= sizeof(ACPI_SDT_HEADER) + 8 + sizeof(ACPI_MCFG_ENTRY) && acpi_sum_ok(mcfg, mcfg->Length)) {
      const ACPI_MCFG_ENTRY *e = (const ACPI_MCFG_ENTRY *)((const uint8_t *)mcfg + sizeof(ACPI_SDT_HEADER) + 8);
      return e->BaseAddress;
    }
  }
  return 0;
}

/* ---- Private 64-bit GDT & 256-Gate IDT ---- */

typedef struct __attribute__((packed)) { uint16_t limit; uint64_t base; } DescPtr;
typedef struct __attribute__((packed)) {
  uint16_t offset_lo; uint16_t selector; uint8_t ist; uint8_t type_attr;
  uint16_t offset_mid; uint32_t offset_hi; uint32_t zero;
} IdtGate;

static uint64_t g_gdt[3] __attribute__((aligned(16))) = {
  0x0000000000000000ULL, 0x00AF9A000000FFFFULL, 0x00CF92000000FFFFULL,
};
static IdtGate g_idt[256] __attribute__((aligned(16)));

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
  ".globl oa_m3os_isr_generic\n"
  "oa_m3os_isr_generic:\n"
  "  pushq $0\n"
  "  pushq $255\n"
  "  movq 0(%rsp), %rcx\n"
  "  movq 8(%rsp), %rdx\n"
  "  movq 16(%rsp), %r8\n"
  "  movq %cr2, %r9\n"
  "  andq $-16, %rsp\n"
  "  subq $32, %rsp\n"
  "  call oa_m3os_exception_handler\n"
  "1: cli; hlt; jmp 1b\n"
);
extern void oa_m3os_isr_generic(void);

static void install_gdt_and_idt(void) {
  __asm__ volatile("cli");
  DescPtr gdtr = {(uint16_t)(sizeof(g_gdt) - 1), (uint64_t)(uintptr_t)g_gdt};
  __asm__ volatile(
    "lgdt (%0)\n\t"
    "movw $0x10, %%ax\n\t"
    "movw %%ax, %%ds\n\t"
    "movw %%ax, %%es\n\t"
    "movw %%ax, %%fs\n\t"
    "movw %%ax, %%gs\n\t"
    "movw %%ax, %%ss\n\t"
    "pushq $0x08\n\t"
    "leaq 1f(%%rip), %%rax\n\t"
    "pushq %%rax\n\t"
    "lretq\n\t"
    "1:\n\t"
    : : "r"(&gdtr) : "rax", "memory");
  uint64_t fn = (uint64_t)(uintptr_t)oa_m3os_isr_generic;
  for (uint32_t v = 0; v < 256; v++) {
    g_idt[v].offset_lo = (uint16_t)(fn & 0xFFFFU);
    g_idt[v].selector = 0x08;
    g_idt[v].ist = 0;
    g_idt[v].type_attr = 0x8E;
    g_idt[v].offset_mid = (uint16_t)((fn >> 16) & 0xFFFFU);
    g_idt[v].offset_hi = (uint32_t)((fn >> 32) & 0xFFFFFFFFU);
    g_idt[v].zero = 0;
  }
  DescPtr idtr = {(uint16_t)(sizeof(g_idt) - 1), (uint64_t)(uintptr_t)g_idt};
  __asm__ volatile("lidt (%0)" : : "r"(&idtr) : "memory");
}

static void enable_sse_fxsr(void) {
  uint64_t cr0 = read_cr0();
  cr0 &= ~(1ULL << 2);
  cr0 |= (1ULL << 1);
  write_cr0(cr0);
  uint64_t cr4 = read_cr4();
  cr4 |= (1ULL << 9) | (1ULL << 10);
  write_cr4(cr4);
}

/* ---- Static 4 KiB-Aligned BSS Arenas (zero stack pressure in Ring-0!) ---- */

static uint8_t               g_mmap_buf[65536]      __attribute__((aligned(16)));
static uint32_t              g_fb[1280 * 800]       __attribute__((aligned(4096)));
static coax_t_WmState        g_wm[1]                __attribute__((aligned(64)));
static coax_t_AppRegistry    g_reg[1]               __attribute__((aligned(64)));
static coax_t_SvmCompiler    g_comp[1]              __attribute__((aligned(64)));
static coax_t_SvmProgram     g_scratch[1]           __attribute__((aligned(64)));
static coax_t_AppWriteResult g_wres[1]              __attribute__((aligned(64)));
static coax_t_SvmExecResult  g_eres[1]              __attribute__((aligned(64)));
static coax_t_ToolCall       g_tc[1]                __attribute__((aligned(64)));
static coax_t_NetStack       g_ns[1]                __attribute__((aligned(64)));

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
        uint64_t sz = 0;
        EFI_GOP_MODE_INFO *info = NULL;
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

  /* Discover ACPI MCFG ECAM base & calibrate RDTSC against 10 ms UEFI Stall. */
  uint64_t ecam_base = discover_mcfg_ecam(SystemTable);
  uint64_t t0 = read_tsc();
  if (bs->Stall) bs->Stall(10000ULL);
  uint64_t t1 = read_tsc();
  uint64_t ticks_per_ms = (t1 > t0) ? ((t1 - t0) / 10ULL) : 2000000ULL;

  /* ExitBootServices retry loop with zero intervening allocations. */
  bool exited = false;
  for (int attempt = 0; attempt < 8; attempt++) {
    uint64_t map_size = sizeof(g_mmap_buf);
    uint64_t map_key = 0, desc_size = 0;
    uint32_t desc_ver = 0;
    EFI_STATUS st = bs->GetMemoryMap(&map_size, g_mmap_buf, &map_key, &desc_size, &desc_ver);
    if (st != 0) continue;
    st = bs->ExitBootServices(ImageHandle, map_key);
    if (st == 0) { exited = true; break; }
  }
  if (!exited) {
    com1_str("EFI_M3OS_ENTRY: ExitBootServices FAILED\r\n");
    halt_or_poweroff();
  }

  install_gdt_and_idt();
  enable_sse_fxsr();
  oa_time_calibrate(ticks_per_ms, read_tsc());

  uint64_t cr3 = read_cr3();
  uint64_t ia32_pat = rdmsr(0x277);

  (void)oa_m3_os_main(
    g_gop_w, g_gop_h, g_gop_stride, g_gop_fmt, g_gop_base,
    ecam_base, cr3, ia32_pat,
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
