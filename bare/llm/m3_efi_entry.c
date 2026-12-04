/* Firm reason: 1 (freestanding UEFI PE32+ entry with EFI_BLOCK_IO_PROTOCOL discovery/reads, x86_64 GDT/IDT/SSE/COM1, and static BSS arenas bridging to Coax M3 Qwen4 rehearsal; zero libc/gnu-efi/EDK2) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "m3_rehearsal.h"

int _fltused = 0;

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
  outw(0x604, 0x2000);
  outw(0xB004, 0x2000);
  for (;;) {
    __asm__ volatile("cli; hlt");
  }
}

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

/* ---- UEFI 2.10 minimal table & EFI_BLOCK_IO_PROTOCOL layouts ---- */

#define EFIAPI __attribute__((ms_abi))
#define EFI_LOCATE_BY_PROTOCOL 2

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

typedef EFI_STATUS(EFIAPI *EFI_FREE_POOL)(void *Buffer);

typedef EFI_STATUS(EFIAPI *EFI_HANDLE_PROTOCOL)(
    EFI_HANDLE Handle,
    const EFI_GUID *Protocol,
    void **Interface);

typedef EFI_STATUS(EFIAPI *EFI_EXIT_BOOT_SERVICES)(
    EFI_HANDLE ImageHandle,
    uint64_t MapKey);

typedef EFI_STATUS(EFIAPI *EFI_SET_WATCHDOG_TIMER)(
    uint64_t Timeout,
    uint64_t WatchdogCode,
    uint64_t DataSize,
    uint16_t *WatchdogData);

typedef EFI_STATUS(EFIAPI *EFI_LOCATE_HANDLE_BUFFER)(
    uint32_t SearchType,
    const EFI_GUID *Protocol,
    void *SearchKey,
    uint64_t *NoHandles,
    EFI_HANDLE **Buffer);

typedef struct {
  EFI_TABLE_HEADER Hdr;
  void *RaiseTPL;
  void *RestoreTPL;
  void *AllocatePages;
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
  void *Stall;
  EFI_SET_WATCHDOG_TIMER SetWatchdogTimer;
  void *ConnectController;
  void *DisconnectController;
  void *OpenProtocol;
  void *CloseProtocol;
  void *OpenProtocolInformation;
  void *ProtocolsPerHandle;
  EFI_LOCATE_HANDLE_BUFFER LocateHandleBuffer;
  void *LocateProtocol;
} EFI_BOOT_SERVICES;

_Static_assert(offsetof(EFI_BOOT_SERVICES, GetMemoryMap) == 56, "GetMemoryMap offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, FreePool) == 72, "FreePool offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, HandleProtocol) == 152, "HandleProtocol offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, ExitBootServices) == 232, "ExitBootServices offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, SetWatchdogTimer) == 256, "SetWatchdogTimer offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateHandleBuffer) == 312, "LocateHandleBuffer offset");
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

typedef struct {
  uint32_t MediaId;
  uint8_t RemovableMedia;
  uint8_t MediaPresent;
  uint8_t LogicalPartition;
  uint8_t ReadOnly;
  uint8_t WriteCaching;
  uint8_t _pad0[3];
  uint32_t BlockSize;
  uint32_t IoAlign;
  uint32_t _pad1;
  uint64_t LastBlock;
} EFI_BLOCK_IO_MEDIA;

_Static_assert(offsetof(EFI_BLOCK_IO_MEDIA, BlockSize) == 12, "BlockSize offset");
_Static_assert(offsetof(EFI_BLOCK_IO_MEDIA, LastBlock) == 24, "LastBlock offset");

typedef struct EFI_BLOCK_IO_PROTOCOL EFI_BLOCK_IO_PROTOCOL;

typedef EFI_STATUS(EFIAPI *EFI_BLOCK_READ)(
    EFI_BLOCK_IO_PROTOCOL *This,
    uint32_t MediaId,
    uint64_t LBA,
    uint64_t BufferSize,
    void *Buffer);

struct EFI_BLOCK_IO_PROTOCOL {
  uint64_t Revision;
  EFI_BLOCK_IO_MEDIA *Media;
  void *Reset;
  EFI_BLOCK_READ ReadBlocks;
  void *WriteBlocks;
  void *FlushBlocks;
};

_Static_assert(offsetof(EFI_BLOCK_IO_PROTOCOL, Media) == 8, "BlockIO Media offset");
_Static_assert(offsetof(EFI_BLOCK_IO_PROTOCOL, ReadBlocks) == 24, "BlockIO ReadBlocks offset");

static const EFI_GUID GUID_BLOCK_IO = {
    0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_ACPI_20 = {
    0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};

/* ---- Active UEFI BlockIO Device Table (valid prior to ExitBootServices) ---- */

#define M3_MAX_BIO_DEVS 32
static EFI_BLOCK_IO_PROTOCOL *g_bio_devs[M3_MAX_BIO_DEVS];
static uint32_t g_bio_count = 0;
static uint8_t g_bio_bounce[16384] __attribute__((aligned(4096)));

uint32_t oa_efi_block_info(uint32_t dev_idx, coax_v_u32 out_sec_bytes, coax_v_u64 out_last_lba) {
  if (dev_idx >= g_bio_count || out_sec_bytes.count < 1 || out_last_lba.count < 1) return 0;
  EFI_BLOCK_IO_PROTOCOL *bio = g_bio_devs[dev_idx];
  if (!bio || !bio->Media || !bio->Media->MediaPresent) return 0;
  out_sec_bytes.data[0] = bio->Media->BlockSize;
  out_last_lba.data[0] = bio->Media->LastBlock;
  return 1;
}

uint32_t oa_efi_block_read(uint32_t dev_idx, uint64_t lba, uint32_t nbytes, coax_v_u8 dst) {
  if (dev_idx >= g_bio_count || nbytes == 0 || (int64_t)nbytes > dst.count) return 0;
  EFI_BLOCK_IO_PROTOCOL *bio = g_bio_devs[dev_idx];
  if (!bio || !bio->Media || !bio->Media->MediaPresent || !bio->ReadBlocks) return 0;
  uint32_t bs = bio->Media->BlockSize;
  if (bs < 512 || bs > 4096 || (nbytes % bs) != 0) return 0;

  uint32_t done = 0;
  uint64_t cur_lba = lba;
  while (done < nbytes) {
    uint32_t rem = nbytes - done;
    uint32_t chunk = (rem <= sizeof(g_bio_bounce)) ? rem : (uint32_t)(sizeof(g_bio_bounce) - (sizeof(g_bio_bounce) % bs));
    EFI_STATUS st = bio->ReadBlocks(bio, bio->Media->MediaId, cur_lba, (uint64_t)chunk, g_bio_bounce);
    if (st != 0) return 0;
    for (uint32_t i = 0; i < chunk; i++) {
      dst.data[done + i] = g_bio_bounce[i];
    }
    done += chunk;
    cur_lba += (uint64_t)(chunk / bs);
  }
  return 1;
}

/* ---- ACPI 2.0 MCFG PCIe read-only count (same contract as bare/boot/efi_entry.c) ---- */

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

static bool guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
  if (a->Data1 != b->Data1 || a->Data2 != b->Data2 || a->Data3 != b->Data3) return false;
  for (int i = 0; i < 8; i++) {
    if (a->Data4[i] != b->Data4[i]) return false;
  }
  return true;
}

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

static uint32_t discover_pcie_funcs(const EFI_SYSTEM_TABLE *st) {
  const ACPI_RSDP_20 *rsdp = NULL;
  for (uint64_t i = 0; i < st->NumberOfTableEntries; i++) {
    if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &GUID_ACPI_20)) {
      rsdp = (const ACPI_RSDP_20 *)st->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (!rsdp || !sig_eq(rsdp->Signature, "RSD PTR ", 8) || !acpi_checksum_ok(rsdp, 20)) return 0;
  if (rsdp->Revision < 2 || rsdp->Length < 36 || !acpi_checksum_ok(rsdp, rsdp->Length) || !rsdp->XsdtAddress) return 0;
  const ACPI_SDT_HEADER *xsdt = (const ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
  if (!sig_eq(xsdt->Signature, "XSDT", 4) || xsdt->Length < sizeof(ACPI_SDT_HEADER) || !acpi_checksum_ok(xsdt, xsdt->Length)) return 0;

  uint32_t ptr_count = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8;
  const uint8_t *entries = (const uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER);
  for (uint32_t i = 0; i < ptr_count; i++) {
    uint64_t addr = read_u64_unaligned(entries + (uint64_t)i * 8);
    if (!addr) continue;
    const ACPI_SDT_HEADER *mcfg = (const ACPI_SDT_HEADER *)(uintptr_t)addr;
    if (!sig_eq(mcfg->Signature, "MCFG", 4) || mcfg->Length < sizeof(ACPI_SDT_HEADER) + 8 || !acpi_checksum_ok(mcfg, mcfg->Length)) {
      continue;
    }
    uint32_t n_ent = (mcfg->Length - (uint32_t)sizeof(ACPI_SDT_HEADER) - 8) / (uint32_t)sizeof(ACPI_MCFG_ENTRY);
    const uint8_t *bp = (const uint8_t *)mcfg + sizeof(ACPI_SDT_HEADER) + 8;
    uint32_t count = 0;
    for (uint32_t e = 0; e < n_ent; e++) {
      const ACPI_MCFG_ENTRY *ent = (const ACPI_MCFG_ENTRY *)(bp + e * sizeof(ACPI_MCFG_ENTRY));
      if (!ent->BaseAddress) continue;
      for (uint32_t bus = ent->StartBus; bus <= ent->EndBus; bus++) {
        for (uint32_t dev = 0; dev < 32; dev++) {
          uint64_t a0 = ent->BaseAddress + ((uint64_t)bus << 20) + ((uint64_t)dev << 15);
          uint32_t id0 = *(volatile uint32_t *)(uintptr_t)a0;
          if ((uint16_t)(id0 & 0xFFFFU) == 0xFFFFU) continue;
          count++;
          if (*(volatile uint8_t *)(uintptr_t)(a0 + 0x0E) & 0x80U) {
            for (uint32_t fn = 1; fn < 8; fn++) {
              uint32_t id = *(volatile uint32_t *)(uintptr_t)(a0 + ((uint64_t)fn << 12));
              if ((uint16_t)(id & 0xFFFFU) != 0xFFFFU) count++;
            }
          }
        }
      }
    }
    return count;
  }
  return 0;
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
    0x0000000000000000ULL,
    0x00AF9A000000FFFFULL,
    0x00CF92000000FFFFULL,
};
static IdtGate g_idt[256] __attribute__((aligned(16)));

_Noreturn void oa_m3_exception_handler(uint64_t vec, uint64_t err, uint64_t rip, uint64_t cr2) {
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
    ".globl oa_m3_isr_generic\n"
    "oa_m3_isr_generic:\n"
    "  pushq $0\n"
    "  pushq $255\n"
    "  movq 0(%rsp), %rcx\n"
    "  movq 8(%rsp), %rdx\n"
    "  movq 16(%rsp), %r8\n"
    "  movq %cr2, %r9\n"
    "  andq $-16, %rsp\n"
    "  subq $32, %rsp\n"
    "  call oa_m3_exception_handler\n"
    "1: cli; hlt; jmp 1b\n"
);

extern void oa_m3_isr_generic(void);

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
  uint64_t fn = (uint64_t)(uintptr_t)oa_m3_isr_generic;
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

/* ---- Static 4 KiB-aligned BSS arenas (tiny UEFI stack!) ---- */

static uint8_t  g_mmap_buf[65536]      __attribute__((aligned(16)));
static uint8_t  g_lba1_buf[4096]       __attribute__((aligned(4096)));
static uint8_t  g_entries_buf[32768]   __attribute__((aligned(4096)));
static uint8_t  g_hdr512_buf[512]      __attribute__((aligned(512)));
static uint8_t  g_sec_bounce[4096]     __attribute__((aligned(4096)));
static uint8_t  g_coaxgpu_buf[32768]   __attribute__((aligned(4096)));
static uint8_t  g_gguf_buf[65536]      __attribute__((aligned(4096)));
static uint8_t  g_sass_scratch[4096]   __attribute__((aligned(64)));
static uint64_t g_blockio_meta[8]      __attribute__((aligned(64)));
static coax_t_OamdContainer   g_oamd_scratch[1]    __attribute__((aligned(64)));
static coax_t_Q4KernelTable   g_ktbl_scratch[1]    __attribute__((aligned(64)));
static coax_t_GgufQwen4Meta   g_meta_scratch[1]    __attribute__((aligned(64)));
static coax_t_GgufTensorEntry g_tensors_scratch[8] __attribute__((aligned(64)));
static coax_t_Q4EmuEngine g_eng_a[1]   __attribute__((aligned(64)));
static coax_t_Q4EmuEngine g_eng_b[1]   __attribute__((aligned(64)));
static coax_t_Q4EmuEngine g_eng_c[1]   __attribute__((aligned(64)));
static coax_t_Q4EmuState  g_snaps[8]   __attribute__((aligned(64)));

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
  com1_init();
  com1_str("EFI_M3_ENTRY: COM1 online\r\n");

  EFI_BOOT_SERVICES *bs = SystemTable->BootServices;
  if (bs->SetWatchdogTimer) {
    bs->SetWatchdogTimer(0, 0, 0, NULL);
  }

  /* Phase 1 (before ExitBootServices): discover whole-disk EFI_BLOCK_IO_PROTOCOL handles
     and stream GPT COAX-MODEL-DATA (.coaxgpu + GGUF v3) into RAM via freestanding Coax! */
  uint64_t n_handles = 0;
  EFI_HANDLE *handles = NULL;
  if (bs->LocateHandleBuffer &&
      bs->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, &GUID_BLOCK_IO, NULL, &n_handles, &handles) == 0 &&
      handles) {
    for (uint64_t i = 0; i < n_handles && g_bio_count < M3_MAX_BIO_DEVS; i++) {
      EFI_BLOCK_IO_PROTOCOL *bio = NULL;
      if (bs->HandleProtocol(handles[i], &GUID_BLOCK_IO, (void **)&bio) == 0 &&
          bio && bio->Media && bio->Media->MediaPresent && !bio->Media->LogicalPartition &&
          bio->Media->BlockSize >= 512 && bio->Media->BlockSize <= 4096) {
        g_bio_devs[g_bio_count++] = bio;
      }
    }
    if (bs->FreePool) {
      bs->FreePool(handles);
    }
  }

  (void)oa_m3_blockio_ingest(
      g_bio_count,
      (coax_v_u8){g_lba1_buf, (int64_t)sizeof(g_lba1_buf)},
      (coax_v_u8){g_entries_buf, (int64_t)sizeof(g_entries_buf)},
      (coax_v_u8){g_hdr512_buf, (int64_t)sizeof(g_hdr512_buf)},
      (coax_v_u8){g_sec_bounce, (int64_t)sizeof(g_sec_bounce)},
      (coax_v_u8){g_coaxgpu_buf, (int64_t)sizeof(g_coaxgpu_buf)},
      (coax_v_u8){g_gguf_buf, (int64_t)sizeof(g_gguf_buf)},
      (coax_v_t_OamdContainer){g_oamd_scratch, 1},
      (coax_v_u64){g_blockio_meta, 8});

  uint32_t pcie_funcs = discover_pcie_funcs(SystemTable);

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
    com1_str("EFI_M3_ENTRY: ExitBootServices FAILED\r\n");
    halt_or_poweroff();
  }

  /* Phase 2 (Ring 0): install private GDT/IDT, enable SSE, and execute M3 Qwen4 rehearsal. */
  install_gdt_and_idt();
  enable_sse_fxsr();

  uint64_t cr3 = read_cr3();
  uint64_t ia32_pat = rdmsr(0x277);

  (void)oa_m3_rehearsal_run(
      cr3,
      ia32_pat,
      pcie_funcs,
      (coax_rv_u64){g_blockio_meta, 8},
      (coax_rv_u8){g_coaxgpu_buf, (int64_t)sizeof(g_coaxgpu_buf)},
      (coax_rv_u8){g_gguf_buf, (int64_t)sizeof(g_gguf_buf)},
      (coax_v_u8){g_sass_scratch, (int64_t)sizeof(g_sass_scratch)},
      (coax_v_t_Q4KernelTable){g_ktbl_scratch, 1},
      (coax_v_t_GgufQwen4Meta){g_meta_scratch, 1},
      (coax_v_t_GgufTensorEntry){g_tensors_scratch, 8},
      (coax_v_t_Q4EmuEngine){g_eng_a, 1},
      (coax_v_t_Q4EmuEngine){g_eng_b, 1},
      (coax_v_t_Q4EmuEngine){g_eng_c, 1},
      (coax_v_t_Q4EmuState){g_snaps, 8});

  halt_or_poweroff();
}
