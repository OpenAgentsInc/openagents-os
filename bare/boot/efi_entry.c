/* Firm reason: 1 (UEFI PE32+ hardware entry, x86_64 GDT/IDT/MSR/port-IO and GOP/ACPI boundary shim; zero libc/gnu-efi/EDK2) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef OA_BARE_TEST_TRAP
#define OA_BARE_TEST_TRAP 0
#endif

/* Required by Clang x86_64-unknown-windows if any floating-point symbol reference is emitted. */
int _fltused = 0;

/* Freestanding Coax entry exported from bare/boot/main.coax. */
extern uint32_t oa_bare_main(
    uint32_t gop_w,
    uint32_t gop_h,
    uint32_t gop_stride,
    uint32_t gop_fmt,
    uint64_t gop_base,
    uint32_t acpi_ok,
    uint32_t mcfg_ok,
    uint32_t pcie_funcs,
    uint64_t cr3,
    uint64_t ia32_pat,
    uint32_t test_trap);

/* ---- x86_64 port I/O, MSR, and control register primitives ---- */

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

static inline uint64_t read_cr0(void) {
  uint64_t v;
  __asm__ volatile("movq %%cr0, %0" : "=r"(v));
  return v;
}

static inline void write_cr0(uint64_t v) {
  __asm__ volatile("movq %0, %%cr0" : : "r"(v) : "memory");
}

static inline uint64_t read_cr3(void) {
  uint64_t v;
  __asm__ volatile("movq %%cr3, %0" : "=r"(v));
  return v;
}

static inline uint64_t read_cr4(void) {
  uint64_t v;
  __asm__ volatile("movq %%cr4, %0" : "=r"(v));
  return v;
}

static inline void write_cr4(uint64_t v) {
  __asm__ volatile("movq %0, %%cr4" : : "r"(v) : "memory");
}

static inline uint64_t rdmsr(uint32_t msr) {
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* ---- COM1 serial diagnostics (0x3F8, 115200 8N1) ---- */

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
  for (int i = 15; i >= 0; i--) {
    com1_putc((uint8_t)hex[(v >> (i * 4)) & 0xFU]);
  }
}

static void com1_dec32(int32_t v) {
  char buf[16];
  int n = 0;
  uint32_t u;
  if (v < 0) {
    com1_putc('-');
    u = (uint32_t)(-(int64_t)v);
  } else {
    u = (uint32_t)v;
  }
  if (u == 0) {
    com1_putc('0');
    return;
  }
  while (u > 0 && n < 15) {
    buf[n++] = (char)('0' + (u % 10));
    u /= 10;
  }
  while (n > 0) com1_putc((uint8_t)buf[--n]);
}

_Noreturn static void halt_or_poweroff(void) {
  /* QEMU Q35 / PIIX4 ACPI S5 poweroff, then Bochs fallback, then HLT loop. */
  outw(0x604, 0x2000);
  outw(0xB004, 0x2000);
  for (;;) {
    __asm__ volatile("cli; hlt");
  }
}

/* Freestanding Coax runtime trap hook. */
_Noreturn void coax_os_trap(const char *file, int32_t line, const char *what) {
  com1_str("COAX_TRAP ");
  com1_str(file ? file : "<unknown>");
  com1_putc(':');
  com1_dec32(line);
  com1_str(": ");
  com1_str(what ? what : "<unknown>");
  com1_str("\r\n");
  halt_or_poweroff();
}

/* ---- GOP framebuffer boundary ---- */

static uint64_t g_gop_base = 0;
static uint64_t g_gop_size = 0;
static uint32_t g_gop_w = 0;
static uint32_t g_gop_h = 0;
static uint32_t g_gop_stride = 0;
static uint32_t g_gop_fmt = 3;

static uint32_t rgb_to_fb(uint32_t rgb, uint32_t fmt) {
  if (fmt == 0) {
    /* PixelRedGreenBlueReserved8BitPerColor: byte0=R, byte1=G, byte2=B */
    uint32_t r = (rgb >> 16) & 0xFFU;
    uint32_t g = (rgb >> 8) & 0xFFU;
    uint32_t b = rgb & 0xFFU;
    return (b << 16) | (g << 8) | r;
  }
  /* PixelBlueGreenRedReserved8BitPerColor (1) or direct mask: 0x00RRGGBB */
  return rgb & 0x00FFFFFFU;
}

static uint32_t fb_to_rgb(uint32_t raw, uint32_t fmt) {
  if (fmt == 0) {
    uint32_t b = (raw >> 16) & 0xFFU;
    uint32_t g = (raw >> 8) & 0xFFU;
    uint32_t r = raw & 0xFFU;
    return (r << 16) | (g << 8) | b;
  }
  return raw & 0x00FFFFFFU;
}

void gop_put_pixel(uint32_t x, uint32_t y, uint32_t rgb) {
  if (!g_gop_base || x >= g_gop_w || y >= g_gop_h || g_gop_fmt == 3) return;
  uint64_t idx = (uint64_t)y * (uint64_t)g_gop_stride + (uint64_t)x;
  if ((idx + 1) * 4 > g_gop_size) return;
  volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)g_gop_base;
  fb[idx] = rgb_to_fb(rgb, g_gop_fmt);
}

uint32_t gop_get_pixel(uint32_t x, uint32_t y) {
  if (!g_gop_base || x >= g_gop_w || y >= g_gop_h || g_gop_fmt == 3) return 0;
  uint64_t idx = (uint64_t)y * (uint64_t)g_gop_stride + (uint64_t)x;
  if ((idx + 1) * 4 > g_gop_size) return 0;
  volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)g_gop_base;
  return fb_to_rgb(fb[idx], g_gop_fmt);
}

/* ---- UEFI 2.10 minimal table & protocol layouts ---- */

#define EFIAPI __attribute__((ms_abi))

typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;

typedef struct {
  uint32_t Data1;
  uint16_t Data2;
  uint16_t Data3;
  uint8_t Data4[8];
} EFI_GUID;

typedef struct {
  uint64_t Signature;
  uint32_t Revision;
  uint32_t HeaderSize;
  uint32_t CRC32;
  uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef struct {
  EFI_GUID VendorGuid;
  void *VendorTable;
} EFI_CONFIGURATION_TABLE;

typedef EFI_STATUS(EFIAPI *EFI_GET_MEMORY_MAP)(
    uint64_t *MemoryMapSize,
    void *MemoryMap,
    uint64_t *MapKey,
    uint64_t *DescriptorSize,
    uint32_t *DescriptorVersion);

typedef EFI_STATUS(EFIAPI *EFI_EXIT_BOOT_SERVICES)(
    EFI_HANDLE ImageHandle,
    uint64_t MapKey);

typedef EFI_STATUS(EFIAPI *EFI_SET_WATCHDOG_TIMER)(
    uint64_t Timeout,
    uint64_t WatchdogCode,
    uint64_t DataSize,
    uint16_t *WatchdogData);

typedef EFI_STATUS(EFIAPI *EFI_LOCATE_PROTOCOL)(
    const EFI_GUID *Protocol,
    void *Registration,
    void **Interface);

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
  void *Stall;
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

_Static_assert(offsetof(EFI_BOOT_SERVICES, GetMemoryMap) == 56, "UEFI GetMemoryMap offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, ExitBootServices) == 232, "UEFI ExitBootServices offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, SetWatchdogTimer) == 256, "UEFI SetWatchdogTimer offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateProtocol) == 320, "UEFI LocateProtocol offset");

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

_Static_assert(offsetof(EFI_SYSTEM_TABLE, BootServices) == 96, "UEFI BootServices offset");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, ConfigurationTable) == 112, "UEFI ConfigurationTable offset");

typedef struct {
  uint32_t RedMask;
  uint32_t GreenMask;
  uint32_t BlueMask;
  uint32_t ReservedMask;
} EFI_PIXEL_BITMASK;

typedef struct {
  uint32_t Version;
  uint32_t HorizontalResolution;
  uint32_t VerticalResolution;
  uint32_t PixelFormat;
  EFI_PIXEL_BITMASK PixelInformation;
  uint32_t PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
  uint32_t MaxMode;
  uint32_t Mode;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
  uint64_t SizeOfInfo;
  uint64_t FrameBufferBase;
  uint64_t FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct {
  void *QueryMode;
  void *SetMode;
  void *Blt;
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

static const EFI_GUID GUID_GOP = {
    0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};
static const EFI_GUID GUID_ACPI_20 = {
    0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};

static bool guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
  if (a->Data1 != b->Data1 || a->Data2 != b->Data2 || a->Data3 != b->Data3) return false;
  for (int i = 0; i < 8; i++) {
    if (a->Data4[i] != b->Data4[i]) return false;
  }
  return true;
}

/* ---- ACPI 2.0 RSDP / XSDT / MCFG & read-only ECAM PCIe discovery ---- */

typedef struct __attribute__((packed)) {
  char Signature[8];
  uint8_t Checksum;
  char OemId[6];
  uint8_t Revision;
  uint32_t RsdtAddress;
  uint32_t Length;
  uint64_t XsdtAddress;
  uint8_t ExtendedChecksum;
  uint8_t Reserved[3];
} ACPI_RSDP_20;

typedef struct __attribute__((packed)) {
  char Signature[4];
  uint32_t Length;
  uint8_t Revision;
  uint8_t Checksum;
  char OemId[6];
  char OemTableId[8];
  uint32_t OemRevision;
  uint32_t CreatorId;
  uint32_t CreatorRevision;
} ACPI_SDT_HEADER;

typedef struct __attribute__((packed)) {
  uint64_t BaseAddress;
  uint16_t SegmentGroup;
  uint8_t StartBus;
  uint8_t EndBus;
  uint32_t Reserved;
} ACPI_MCFG_ENTRY;

static bool acpi_checksum_ok(const void *ptr, uint32_t len) {
  const uint8_t *p = (const uint8_t *)ptr;
  uint8_t sum = 0;
  for (uint32_t i = 0; i < len; i++) sum = (uint8_t)(sum + p[i]);
  return sum == 0;
}

static bool sig_eq(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i]) return false;
  }
  return true;
}

static uint64_t read_u64_unaligned(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = (v << 8) | (uint64_t)p[i];
  return v;
}

static uint32_t ecam_count_pcie_functions(const ACPI_SDT_HEADER *mcfg) {
  if (!mcfg || mcfg->Length < sizeof(ACPI_SDT_HEADER) + 8) return 0;
  uint32_t body_bytes = mcfg->Length - (uint32_t)sizeof(ACPI_SDT_HEADER) - 8;
  uint32_t entries = body_bytes / (uint32_t)sizeof(ACPI_MCFG_ENTRY);
  const uint8_t *base_ptr = (const uint8_t *)mcfg + sizeof(ACPI_SDT_HEADER) + 8;
  uint32_t count = 0;
  for (uint32_t e = 0; e < entries; e++) {
    const ACPI_MCFG_ENTRY *ent = (const ACPI_MCFG_ENTRY *)(base_ptr + e * sizeof(ACPI_MCFG_ENTRY));
    uint64_t ecam = ent->BaseAddress;
    if (!ecam) continue;
    for (uint32_t bus = ent->StartBus; bus <= ent->EndBus; bus++) {
      for (uint32_t dev = 0; dev < 32; dev++) {
        uint64_t addr0 = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15);
        uint32_t id0 = *(volatile uint32_t *)(uintptr_t)addr0;
        uint16_t vendor0 = (uint16_t)(id0 & 0xFFFFU);
        if (vendor0 == 0xFFFFU) continue;
        count++;
        uint8_t hdr_type = *(volatile uint8_t *)(uintptr_t)(addr0 + 0x0E);
        if (hdr_type & 0x80U) {
          for (uint32_t fn = 1; fn < 8; fn++) {
            uint64_t addr = addr0 + ((uint64_t)fn << 12);
            uint32_t id = *(volatile uint32_t *)(uintptr_t)addr;
            if ((uint16_t)(id & 0xFFFFU) != 0xFFFFU) count++;
          }
        }
      }
    }
  }
  return count;
}

static void discover_acpi_pcie(
    const EFI_SYSTEM_TABLE *st,
    uint32_t *acpi_ok_out,
    uint32_t *mcfg_ok_out,
    uint32_t *pcie_funcs_out) {
  *acpi_ok_out = 0;
  *mcfg_ok_out = 0;
  *pcie_funcs_out = 0;
  const ACPI_RSDP_20 *rsdp = NULL;
  for (uint64_t i = 0; i < st->NumberOfTableEntries; i++) {
    if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &GUID_ACPI_20)) {
      rsdp = (const ACPI_RSDP_20 *)st->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (!rsdp) return;
  if (!sig_eq(rsdp->Signature, "RSD PTR ", 8)) return;
  if (!acpi_checksum_ok(rsdp, 20)) return;
  if (rsdp->Revision < 2 || rsdp->Length < 36 || !acpi_checksum_ok(rsdp, rsdp->Length)) return;
  if (!rsdp->XsdtAddress) return;

  const ACPI_SDT_HEADER *xsdt = (const ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
  if (!sig_eq(xsdt->Signature, "XSDT", 4) || xsdt->Length < sizeof(ACPI_SDT_HEADER)) return;
  if (!acpi_checksum_ok(xsdt, xsdt->Length)) return;
  *acpi_ok_out = 1;

  uint32_t ptr_count = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8;
  const uint8_t *entries = (const uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER);
  for (uint32_t i = 0; i < ptr_count; i++) {
    uint64_t tbl_addr = read_u64_unaligned(entries + (uint64_t)i * 8);
    if (!tbl_addr) continue;
    const ACPI_SDT_HEADER *hdr = (const ACPI_SDT_HEADER *)(uintptr_t)tbl_addr;
    if (sig_eq(hdr->Signature, "MCFG", 4) && hdr->Length >= sizeof(ACPI_SDT_HEADER) + 8 &&
        acpi_checksum_ok(hdr, hdr->Length)) {
      *mcfg_ok_out = 1;
      *pcie_funcs_out = ecam_count_pcie_functions(hdr);
      break;
    }
  }
}

/* ---- Private 64-bit GDT & 256-gate IDT ---- */

typedef struct __attribute__((packed)) {
  uint16_t limit;
  uint64_t base;
} DescPtr;

typedef struct __attribute__((packed)) {
  uint16_t offset_lo;
  uint16_t selector;
  uint8_t ist;
  uint8_t type_attr;
  uint16_t offset_mid;
  uint32_t offset_hi;
  uint32_t zero;
} IdtGate;

static uint64_t g_gdt[3] __attribute__((aligned(16))) = {
    0x0000000000000000ULL, /* 0x00: null */
    0x00AF9A000000FFFFULL, /* 0x08: 64-bit kernel code */
    0x00CF92000000FFFFULL, /* 0x10: 64-bit kernel data */
};

static IdtGate g_idt[256] __attribute__((aligned(16)));

_Noreturn void oa_exception_handler(uint64_t vec, uint64_t err, uint64_t rip, uint64_t cr2) {
  com1_str("CPU_EXCEPTION vec=");
  com1_hex64(vec);
  com1_str(" err=");
  com1_hex64(err);
  com1_str(" rip=");
  com1_hex64(rip);
  com1_str(" cr2=");
  com1_hex64(cr2);
  com1_str("\r\n");
  halt_or_poweroff();
}

__asm__(
    ".text\n"
    ".macro OA_ISR_NOERR vec\n"
    ".globl oa_isr_\\vec\n"
    "oa_isr_\\vec:\n"
    "  pushq $0\n"
    "  pushq $\\vec\n"
    "  jmp oa_isr_common\n"
    ".endm\n"
    ".macro OA_ISR_ERR vec\n"
    ".globl oa_isr_\\vec\n"
    "oa_isr_\\vec:\n"
    "  pushq $\\vec\n"
    "  jmp oa_isr_common\n"
    ".endm\n"
    "OA_ISR_NOERR 0\n"
    "OA_ISR_NOERR 1\n"
    "OA_ISR_NOERR 2\n"
    "OA_ISR_NOERR 3\n"
    "OA_ISR_NOERR 4\n"
    "OA_ISR_NOERR 5\n"
    "OA_ISR_NOERR 6\n"
    "OA_ISR_NOERR 7\n"
    "OA_ISR_ERR   8\n"
    "OA_ISR_NOERR 9\n"
    "OA_ISR_ERR   10\n"
    "OA_ISR_ERR   11\n"
    "OA_ISR_ERR   12\n"
    "OA_ISR_ERR   13\n"
    "OA_ISR_ERR   14\n"
    "OA_ISR_NOERR 15\n"
    "OA_ISR_NOERR 16\n"
    "OA_ISR_ERR   17\n"
    "OA_ISR_NOERR 18\n"
    "OA_ISR_NOERR 19\n"
    "OA_ISR_NOERR 20\n"
    "OA_ISR_ERR   21\n"
    "OA_ISR_NOERR 22\n"
    "OA_ISR_NOERR 23\n"
    "OA_ISR_NOERR 24\n"
    "OA_ISR_NOERR 25\n"
    "OA_ISR_NOERR 26\n"
    "OA_ISR_NOERR 27\n"
    "OA_ISR_NOERR 28\n"
    "OA_ISR_ERR   29\n"
    "OA_ISR_ERR   30\n"
    "OA_ISR_NOERR 31\n"
    ".globl oa_isr_irq\n"
    "oa_isr_irq:\n"
    "  pushq $0\n"
    "  pushq $255\n"
    "  jmp oa_isr_common\n"
    "oa_isr_common:\n"
    "  movq 0(%rsp), %rcx\n"
    "  movq 8(%rsp), %rdx\n"
    "  movq 16(%rsp), %r8\n"
    "  movq %cr2, %r9\n"
    "  andq $-16, %rsp\n"
    "  subq $32, %rsp\n"
    "  call oa_exception_handler\n"
    "1: cli; hlt; jmp 1b\n"
);

extern void oa_isr_0(void);  extern void oa_isr_1(void);  extern void oa_isr_2(void);  extern void oa_isr_3(void);
extern void oa_isr_4(void);  extern void oa_isr_5(void);  extern void oa_isr_6(void);  extern void oa_isr_7(void);
extern void oa_isr_8(void);  extern void oa_isr_9(void);  extern void oa_isr_10(void); extern void oa_isr_11(void);
extern void oa_isr_12(void); extern void oa_isr_13(void); extern void oa_isr_14(void); extern void oa_isr_15(void);
extern void oa_isr_16(void); extern void oa_isr_17(void); extern void oa_isr_18(void); extern void oa_isr_19(void);
extern void oa_isr_20(void); extern void oa_isr_21(void); extern void oa_isr_22(void); extern void oa_isr_23(void);
extern void oa_isr_24(void); extern void oa_isr_25(void); extern void oa_isr_26(void); extern void oa_isr_27(void);
extern void oa_isr_28(void); extern void oa_isr_29(void); extern void oa_isr_30(void); extern void oa_isr_31(void);
extern void oa_isr_irq(void);

static void set_idt_gate(uint32_t vec, uint64_t fn) {
  g_idt[vec].offset_lo = (uint16_t)(fn & 0xFFFFU);
  g_idt[vec].selector = 0x08;
  g_idt[vec].ist = 0;
  g_idt[vec].type_attr = 0x8E;
  g_idt[vec].offset_mid = (uint16_t)((fn >> 16) & 0xFFFFU);
  g_idt[vec].offset_hi = (uint32_t)((fn >> 32) & 0xFFFFFFFFU);
  g_idt[vec].zero = 0;
}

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
      :
      : "r"(&gdtr)
      : "rax", "memory");

  set_idt_gate(0,  (uintptr_t)oa_isr_0);  set_idt_gate(1,  (uintptr_t)oa_isr_1);
  set_idt_gate(2,  (uintptr_t)oa_isr_2);  set_idt_gate(3,  (uintptr_t)oa_isr_3);
  set_idt_gate(4,  (uintptr_t)oa_isr_4);  set_idt_gate(5,  (uintptr_t)oa_isr_5);
  set_idt_gate(6,  (uintptr_t)oa_isr_6);  set_idt_gate(7,  (uintptr_t)oa_isr_7);
  set_idt_gate(8,  (uintptr_t)oa_isr_8);  set_idt_gate(9,  (uintptr_t)oa_isr_9);
  set_idt_gate(10, (uintptr_t)oa_isr_10); set_idt_gate(11, (uintptr_t)oa_isr_11);
  set_idt_gate(12, (uintptr_t)oa_isr_12); set_idt_gate(13, (uintptr_t)oa_isr_13);
  set_idt_gate(14, (uintptr_t)oa_isr_14); set_idt_gate(15, (uintptr_t)oa_isr_15);
  set_idt_gate(16, (uintptr_t)oa_isr_16); set_idt_gate(17, (uintptr_t)oa_isr_17);
  set_idt_gate(18, (uintptr_t)oa_isr_18); set_idt_gate(19, (uintptr_t)oa_isr_19);
  set_idt_gate(20, (uintptr_t)oa_isr_20); set_idt_gate(21, (uintptr_t)oa_isr_21);
  set_idt_gate(22, (uintptr_t)oa_isr_22); set_idt_gate(23, (uintptr_t)oa_isr_23);
  set_idt_gate(24, (uintptr_t)oa_isr_24); set_idt_gate(25, (uintptr_t)oa_isr_25);
  set_idt_gate(26, (uintptr_t)oa_isr_26); set_idt_gate(27, (uintptr_t)oa_isr_27);
  set_idt_gate(28, (uintptr_t)oa_isr_28); set_idt_gate(29, (uintptr_t)oa_isr_29);
  set_idt_gate(30, (uintptr_t)oa_isr_30); set_idt_gate(31, (uintptr_t)oa_isr_31);
  for (uint32_t v = 32; v < 256; v++) set_idt_gate(v, (uintptr_t)oa_isr_irq);

  DescPtr idtr = {(uint16_t)(sizeof(g_idt) - 1), (uint64_t)(uintptr_t)g_idt};
  __asm__ volatile("lidt (%0)" : : "r"(&idtr) : "memory");
}

static void enable_sse_fxsr(void) {
  uint64_t cr0 = read_cr0();
  cr0 &= ~(1ULL << 2); /* Clear EM */
  cr0 |= (1ULL << 1);  /* Set MP */
  write_cr0(cr0);

  uint64_t cr4 = read_cr4();
  cr4 |= (1ULL << 9) | (1ULL << 10); /* Set OSFXSR and OSXMMEXCPT */
  write_cr4(cr4);
}

/* Static buffer avoids any UEFI allocations between GetMemoryMap and ExitBootServices. */
static uint8_t g_mmap_buf[65536] __attribute__((aligned(16)));

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
  com1_init();
  com1_str("EFI_ENTRY: COM1 online\r\n");

  EFI_BOOT_SERVICES *bs = SystemTable->BootServices;
  if (bs->SetWatchdogTimer) {
    bs->SetWatchdogTimer(0, 0, 0, NULL);
  }

  /* Locate GOP framebuffer before ExitBootServices. */
  EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
  if (bs->LocateProtocol(&GUID_GOP, NULL, (void **)&gop) == 0 && gop && gop->Mode && gop->Mode->Info) {
    g_gop_base = gop->Mode->FrameBufferBase;
    g_gop_size = gop->Mode->FrameBufferSize;
    g_gop_w = gop->Mode->Info->HorizontalResolution;
    g_gop_h = gop->Mode->Info->VerticalResolution;
    g_gop_stride = gop->Mode->Info->PixelsPerScanLine;
    g_gop_fmt = gop->Mode->Info->PixelFormat;
  }

  /* Discover ACPI 2.0 RSDP/XSDT/MCFG and read-only ECAM PCIe function count. */
  uint32_t acpi_ok = 0, mcfg_ok = 0, pcie_funcs = 0;
  discover_acpi_pcie(SystemTable, &acpi_ok, &mcfg_ok, &pcie_funcs);

  /* ExitBootServices retry loop with zero intervening allocations. */
  bool exited = false;
  for (int attempt = 0; attempt < 8; attempt++) {
    uint64_t map_size = sizeof(g_mmap_buf);
    uint64_t map_key = 0;
    uint64_t desc_size = 0;
    uint32_t desc_ver = 0;
    EFI_STATUS st = bs->GetMemoryMap(&map_size, g_mmap_buf, &map_key, &desc_size, &desc_ver);
    if (st != 0) continue;
    st = bs->ExitBootServices(ImageHandle, map_key);
    if (st == 0) {
      exited = true;
      break;
    }
  }
  if (!exited) {
    com1_str("EFI_ENTRY: ExitBootServices FAILED\r\n");
    halt_or_poweroff();
  }

  /* Take ownership of x86_64 CPU tables & SSE/FXSR state. */
  install_gdt_and_idt();
  enable_sse_fxsr();

  uint64_t cr3 = read_cr3();
  uint64_t ia32_pat = rdmsr(0x277);

  (void)oa_bare_main(
      g_gop_w,
      g_gop_h,
      g_gop_stride,
      g_gop_fmt,
      g_gop_base,
      acpi_ok,
      mcfg_ok,
      pcie_funcs,
      cr3,
      ia32_pat,
      (uint32_t)OA_BARE_TEST_TRAP);

  halt_or_poweroff();
}
