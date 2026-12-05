/* Firm reason: 1 (freestanding dual-mode UEFI PE32+ hardware loader: ACPI MCFG ECAM NVIDIA GPU scan, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL payload loading, AllocatePages physical DMA arenas, 4-level x86_64 identity page tables covering >4 GiB 64-bit PCIe BAR0/BAR1/BAR3 + IA32_PAT, private GDT/IDT/stack, and dispatch to freestanding Coax oa_m2_hw_run / oa_m2_rehearsal_run; zero libc/EDK2) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hw_bringup.h"

int _fltused = 0;

/* ---- Zero-libc low-level x86_64 primitives ---- */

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

static inline void write_cr3(uint64_t v) {
  __asm__ volatile("movq %0, %%cr3" : : "r"(v) : "memory");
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

static inline void wrmsr(uint32_t msr, uint64_t v) {
  uint32_t lo = (uint32_t)(v & 0xFFFFFFFFULL);
  uint32_t hi = (uint32_t)(v >> 32);
  __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

static void zero_bytes(void *ptr, uint64_t n) {
  volatile uint8_t *p = (volatile uint8_t *)ptr;
  for (uint64_t i = 0; i < n; i++) {
    p[i] = 0;
  }
}

/* ---- COM1 serial output (0x3F8, 115200 8N1) ---- */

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

static void com1_dec64(uint64_t v) {
  char buf[24];
  int n = 0;
  if (v == 0) {
    com1_putc('0');
    return;
  }
  while (v > 0 && n < 23) {
    buf[n++] = (char)('0' + (v % 10));
    v /= 10;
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
  if (line < 0) {
    com1_putc('-');
    com1_dec64((uint64_t)(-(int64_t)line));
  } else {
    com1_dec64((uint64_t)line);
  }
  com1_str(": ");
  com1_str(what ? what : "<unknown>");
  com1_str("\r\n");
  halt_or_poweroff();
}

/* ---- Minimal UEFI 2.10 Tables & Protocols (ms_abi) ---- */

#define EFIAPI __attribute__((ms_abi))
#define EFI_ALLOCATE_ANY_PAGES 0U
#define EFI_LOADER_DATA        2U
#define EFI_BY_PROTOCOL        2U
#define EFI_FILE_MODE_READ     1ULL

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

typedef struct {
  uint32_t Type;
  uint32_t Pad;
  uint64_t PhysicalStart;
  uint64_t VirtualStart;
  uint64_t NumberOfPages;
  uint64_t Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef EFI_STATUS(EFIAPI *EFI_ALLOCATE_PAGES)(
    uint32_t Type,
    uint32_t MemoryType,
    uint64_t Pages,
    uint64_t *Memory);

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

_Static_assert(offsetof(EFI_BOOT_SERVICES, AllocatePages) == 40, "AllocatePages");
_Static_assert(offsetof(EFI_BOOT_SERVICES, GetMemoryMap) == 56, "GetMemoryMap");
_Static_assert(offsetof(EFI_BOOT_SERVICES, FreePool) == 72, "FreePool");
_Static_assert(offsetof(EFI_BOOT_SERVICES, HandleProtocol) == 152, "HandleProtocol");
_Static_assert(offsetof(EFI_BOOT_SERVICES, ExitBootServices) == 232, "ExitBootServices");
_Static_assert(offsetof(EFI_BOOT_SERVICES, SetWatchdogTimer) == 256, "SetWatchdogTimer");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateHandleBuffer) == 312, "LocateHandleBuffer");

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

_Static_assert(offsetof(EFI_SYSTEM_TABLE, BootServices) == 96, "BootServices");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, ConfigurationTable) == 112, "ConfigurationTable");

typedef struct {
  uint32_t Revision;
  uint32_t Pad;
  EFI_HANDLE ParentHandle;
  EFI_SYSTEM_TABLE *SystemTable;
  EFI_HANDLE DeviceHandle;
} EFI_LOADED_IMAGE_PROTOCOL;

_Static_assert(offsetof(EFI_LOADED_IMAGE_PROTOCOL, DeviceHandle) == 24, "DeviceHandle");

typedef struct EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct EFI_FILE_PROTOCOL {
  uint64_t Revision;
  EFI_STATUS(EFIAPI *Open)(EFI_FILE_PROTOCOL *This, EFI_FILE_PROTOCOL **NewHandle, const uint16_t *FileName, uint64_t OpenMode, uint64_t Attributes);
  EFI_STATUS(EFIAPI *Close)(EFI_FILE_PROTOCOL *This);
  void *Delete;
  EFI_STATUS(EFIAPI *Read)(EFI_FILE_PROTOCOL *This, uint64_t *BufferSize, void *Buffer);
  void *Write;
  void *GetPosition;
  void *SetPosition;
  EFI_STATUS(EFIAPI *GetInfo)(EFI_FILE_PROTOCOL *This, const EFI_GUID *InformationType, uint64_t *BufferSize, void *Buffer);
};

_Static_assert(offsetof(EFI_FILE_PROTOCOL, Open) == 8, "File.Open");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Close) == 16, "File.Close");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Read) == 32, "File.Read");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, GetInfo) == 64, "File.GetInfo");

typedef struct {
  uint64_t Revision;
  EFI_STATUS(EFIAPI *OpenVolume)(void *This, EFI_FILE_PROTOCOL **Root);
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

_Static_assert(offsetof(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL, OpenVolume) == 8, "OpenVolume");

typedef struct {
  void *f0, *f1, *f2, *f3, *f4, *f5, *f6, *f7, *f8, *f9, *f10, *f11, *f12, *f13;
  EFI_STATUS(EFIAPI *GetLocation)(void *This, uint64_t *Seg, uint64_t *Bus, uint64_t *Dev, uint64_t *Fn);
  EFI_STATUS(EFIAPI *Attributes)(void *This, uint32_t Operation, uint64_t Attributes, uint64_t *Result);
  EFI_STATUS(EFIAPI *GetBarAttributes)(void *This, uint8_t BarIndex, uint64_t *Supports, void **Resources);
} EFI_PCI_IO_PROTOCOL;

_Static_assert(offsetof(EFI_PCI_IO_PROTOCOL, GetLocation) == 112, "PciIo.GetLocation");
_Static_assert(offsetof(EFI_PCI_IO_PROTOCOL, GetBarAttributes) == 128, "PciIo.GetBarAttributes");

static const EFI_GUID GUID_ACPI_20 = {
    0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};
static const EFI_GUID GUID_LOADED_IMAGE = {
    0x5b1b31a1, 0x9562, 0x11d2, {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_SIMPLE_FS = {
    0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_FILE_INFO = {
    0x09576e92, 0x6d3f, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID GUID_PCI_IO = {
    0x4cf5b200, 0x68b8, 0x4ca5, {0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a}};

static bool guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
  if (a->Data1 != b->Data1 || a->Data2 != b->Data2 || a->Data3 != b->Data3) return false;
  for (int i = 0; i < 8; i++) {
    if (a->Data4[i] != b->Data4[i]) return false;
  }
  return true;
}

/* ---- ACPI 2.0 MCFG & PCIe ECAM NVIDIA GA10x/AD10x Discovery ---- */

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

typedef struct {
  bool found;
  uint32_t pcie_funcs;
  uint64_t mcfg_base;
  uint32_t domain;
  uint32_t bus;
  uint32_t dev;
  uint32_t fn;
  uint32_t vendor_device;
  uint64_t ecam_addr;
  uint64_t bar0;
  uint64_t bar1;
  uint64_t bar3;
  uint64_t bar0_size;
  uint64_t bar1_size;
  uint64_t bar3_size;
} PciGpuInfo;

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

static uint64_t rd_u64_unaligned(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = (v << 8) | (uint64_t)p[i];
  return v;
}

static bool is_supported_nvidia_gpu(uint32_t vendor_device) {
  uint16_t vendor = (uint16_t)(vendor_device & 0xFFFFU);
  uint16_t dev = (uint16_t)((vendor_device >> 16) & 0xFFFFU);
  if (vendor != 0x10DEU) return false;
  switch (dev) {
    /* Ampere GA102 / GA104 / GA106 */
    case 0x2203: case 0x2204: case 0x2206: case 0x2208: case 0x220A: case 0x2216:
    case 0x2230: case 0x2231: case 0x2232: case 0x2235:
    case 0x2482: case 0x2484: case 0x2486: case 0x2488: case 0x2489: case 0x24B0:
    case 0x2503: case 0x2504:
    /* Ada Lovelace AD102 / AD103 / AD104 */
    case 0x2684: case 0x2685: case 0x26B1: case 0x26B5: case 0x26B8: case 0x26B9:
    case 0x2702: case 0x2704: case 0x2705: case 0x2730:
    case 0x2782: case 0x2783: case 0x2786: case 0x27B0: case 0x27B1: case 0x27B8:
      return true;
    default:
      return false;
  }
}

static uint64_t read_pci_bar(uint64_t cfg, uint32_t idx, uint32_t *next_idx) {
  uint32_t lo = *(volatile uint32_t *)(uintptr_t)(cfg + 0x10U + idx * 4U);
  if (lo & 1U) {
    *next_idx = idx + 1U;
    return (uint64_t)(lo & ~3U);
  }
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
  /* Default conservative sizes if EFI_PCI_IO_PROTOCOL doesn't report ACPI QWORD descriptors. */
  gpu->bar0_size = 16ULL * 1024ULL * 1024ULL;
  gpu->bar1_size = 256ULL * 1024ULL * 1024ULL;
  gpu->bar3_size = 32ULL * 1024ULL * 1024ULL;

  uint64_t count = 0;
  EFI_HANDLE *handles = NULL;
  if (bs->LocateHandleBuffer(EFI_BY_PROTOCOL, &GUID_PCI_IO, NULL, &count, &handles) != 0 || !handles) {
    return;
  }
  for (uint64_t i = 0; i < count; i++) {
    EFI_PCI_IO_PROTOCOL *pio = NULL;
    if (bs->HandleProtocol(handles[i], &GUID_PCI_IO, (void **)&pio) != 0 || !pio) continue;
    uint64_t seg = 0, bus = 0, dev = 0, fn = 0;
    if (pio->GetLocation(pio, &seg, &bus, &dev, &fn) != 0) continue;
    if (seg != gpu->domain || bus != gpu->bus || dev != gpu->dev || fn != gpu->fn) continue;

    /* Enable Memory Space + Bus Master across the GPU and upstream PCIe root port(s). */
    uint64_t supported = 0;
    if (pio->Attributes(pio, 4U /* Supported */, 0, &supported) == 0) {
      uint64_t want = supported & 0x0006ULL; /* EFI_PCI_IO_ATTRIBUTE_MEMORY | BUS_MASTER */
      if (want) {
        (void)pio->Attributes(pio, 1U /* Enable */, want, NULL);
      }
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
          uint64_t addr_min = rd_u64_unaligned(r + 14);
          uint64_t addr_len = rd_u64_unaligned(r + 38);
          if (addr_min == bases[k] && addr_len > 0 && addr_len <= (32ULL << 30)) {
            *sizes[k] = addr_len;
          }
        }
        bs->FreePool(res);
      }
    }
    break;
  }
  bs->FreePool(handles);
}

static void discover_pcie_and_gpu(const EFI_SYSTEM_TABLE *st, PciGpuInfo *gpu) {
  zero_bytes(gpu, sizeof(*gpu));
  const ACPI_RSDP_20 *rsdp = NULL;
  for (uint64_t i = 0; i < st->NumberOfTableEntries; i++) {
    if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &GUID_ACPI_20)) {
      rsdp = (const ACPI_RSDP_20 *)st->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (!rsdp || !sig_eq(rsdp->Signature, "RSD PTR ", 8) || !acpi_checksum_ok(rsdp, 20)) return;
  if (rsdp->Revision < 2 || rsdp->Length < 36 || !acpi_checksum_ok(rsdp, rsdp->Length)) return;
  if (!rsdp->XsdtAddress) return;

  const ACPI_SDT_HEADER *xsdt = (const ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
  if (!sig_eq(xsdt->Signature, "XSDT", 4) || xsdt->Length < sizeof(ACPI_SDT_HEADER)) return;
  if (!acpi_checksum_ok(xsdt, xsdt->Length)) return;

  const ACPI_SDT_HEADER *mcfg = NULL;
  uint32_t ptr_count = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8U;
  const uint8_t *entries = (const uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER);
  for (uint32_t i = 0; i < ptr_count; i++) {
    uint64_t addr = rd_u64_unaligned(entries + (uint64_t)i * 8ULL);
    if (!addr) continue;
    const ACPI_SDT_HEADER *hdr = (const ACPI_SDT_HEADER *)(uintptr_t)addr;
    if (sig_eq(hdr->Signature, "MCFG", 4) && hdr->Length >= sizeof(ACPI_SDT_HEADER) + 8 &&
        acpi_checksum_ok(hdr, hdr->Length)) {
      mcfg = hdr;
      break;
    }
  }
  if (!mcfg) return;

  uint32_t body_bytes = mcfg->Length - (uint32_t)sizeof(ACPI_SDT_HEADER) - 8U;
  uint32_t mcfg_n = body_bytes / (uint32_t)sizeof(ACPI_MCFG_ENTRY);
  const uint8_t *mptr = (const uint8_t *)mcfg + sizeof(ACPI_SDT_HEADER) + 8;

  for (uint32_t e = 0; e < mcfg_n; e++) {
    const ACPI_MCFG_ENTRY *ent = (const ACPI_MCFG_ENTRY *)(mptr + e * sizeof(ACPI_MCFG_ENTRY));
    uint64_t ecam = ent->BaseAddress;
    if (!ecam) continue;
    if (!gpu->mcfg_base) gpu->mcfg_base = ecam;
    for (uint32_t bus = ent->StartBus; bus <= ent->EndBus; bus++) {
      for (uint32_t dev = 0; dev < 32; dev++) {
        uint64_t addr0 = ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15);
        uint32_t id0 = *(volatile uint32_t *)(uintptr_t)addr0;
        if ((uint16_t)(id0 & 0xFFFFU) == 0xFFFFU) continue;
        uint8_t hdr_type = *(volatile uint8_t *)(uintptr_t)(addr0 + 0x0E);
        uint32_t max_fn = (hdr_type & 0x80U) ? 8U : 1U;
        for (uint32_t fn = 0; fn < max_fn; fn++) {
          uint64_t addr = addr0 + ((uint64_t)fn << 12);
          uint32_t id = *(volatile uint32_t *)(uintptr_t)addr;
          if ((uint16_t)(id & 0xFFFFU) == 0xFFFFU) continue;
          gpu->pcie_funcs++;
          if (!gpu->found && is_supported_nvidia_gpu(id)) {
            gpu->found = true;
            gpu->domain = ent->SegmentGroup;
            gpu->bus = bus;
            gpu->dev = dev;
            gpu->fn = fn;
            gpu->vendor_device = id;
            gpu->ecam_addr = addr;
            uint32_t idx = 0;
            while (idx < 6U) {
              uint32_t cur = idx;
              uint64_t b = read_pci_bar(addr, cur, &idx);
              if (cur == 0U) gpu->bar0 = b;
              else if (cur == 1U) gpu->bar1 = b;
              else if (cur == 3U) gpu->bar3 = b;
            }
          }
        }
      }
    }
  }
}

/* ---- UEFI Pre-ExitBootServices ESP File Loader ---- */

typedef struct {
  uint64_t pa;
  uint64_t size;
} LoadedBlob;

static uint8_t g_file_info_buf[512] __attribute__((aligned(16)));

static bool load_file_from_vol(
    EFI_BOOT_SERVICES *bs,
    EFI_FILE_PROTOCOL *vol,
    const uint16_t *path,
    LoadedBlob *out) {
  EFI_FILE_PROTOCOL *fh = NULL;
  if (vol->Open(vol, &fh, path, EFI_FILE_MODE_READ, 0) != 0 || !fh) {
    return false;
  }
  uint64_t info_sz = sizeof(g_file_info_buf);
  if (fh->GetInfo(fh, &GUID_FILE_INFO, &info_sz, g_file_info_buf) != 0) {
    fh->Close(fh);
    return false;
  }
  uint64_t fsz = rd_u64_unaligned(g_file_info_buf + 8);
  if (fsz == 0 || fsz > (256ULL << 20)) {
    fh->Close(fh);
    return false;
  }
  uint64_t pages = (fsz + 4095ULL) >> 12;
  uint64_t pa = 0;
  if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, pages, &pa) != 0 || !pa) {
    fh->Close(fh);
    return false;
  }
  uint64_t done = 0;
  while (done < fsz) {
    uint64_t chunk = fsz - done;
    if (chunk > (1ULL << 20)) chunk = 1ULL << 20;
    uint64_t got = chunk;
    if (fh->Read(fh, &got, (void *)(uintptr_t)(pa + done)) != 0 || got == 0 || got > chunk) {
      fh->Close(fh);
      return false;
    }
    done += got;
  }
  fh->Close(fh);
  out->pa = pa;
  out->size = fsz;
  return true;
}

static EFI_FILE_PROTOCOL *find_payload_volume(
    EFI_HANDLE img_handle,
    EFI_BOOT_SERVICES *bs,
    const uint16_t *probe_file) {
  EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
  if (bs->HandleProtocol(img_handle, &GUID_LOADED_IMAGE, (void **)&li) == 0 && li && li->DeviceHandle) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    if (bs->HandleProtocol(li->DeviceHandle, &GUID_SIMPLE_FS, (void **)&sfs) == 0 && sfs) {
      EFI_FILE_PROTOCOL *root = NULL;
      if (sfs->OpenVolume(sfs, &root) == 0 && root) {
        EFI_FILE_PROTOCOL *f = NULL;
        if (root->Open(root, &f, probe_file, EFI_FILE_MODE_READ, 0) == 0 && f) {
          f->Close(f);
          return root;
        }
        root->Close(root);
      }
    }
  }

  uint64_t n = 0;
  EFI_HANDLE *handles = NULL;
  if (bs->LocateHandleBuffer(EFI_BY_PROTOCOL, &GUID_SIMPLE_FS, NULL, &n, &handles) != 0 || !handles) {
    return NULL;
  }
  EFI_FILE_PROTOCOL *found = NULL;
  for (uint64_t i = 0; i < n; i++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    if (bs->HandleProtocol(handles[i], &GUID_SIMPLE_FS, (void **)&sfs) != 0 || !sfs) continue;
    EFI_FILE_PROTOCOL *root = NULL;
    if (sfs->OpenVolume(sfs, &root) != 0 || !root) continue;
    EFI_FILE_PROTOCOL *f = NULL;
    if (root->Open(root, &f, probe_file, EFI_FILE_MODE_READ, 0) == 0 && f) {
      f->Close(f);
      found = root;
      break;
    }
    root->Close(root);
  }
  bs->FreePool(handles);
  return found;
}

/* ---- Private 64-bit GDT, 256-gate IDT, SSE/FXSR ---- */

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
    "OA_ISR_NOERR 0\n"  "OA_ISR_NOERR 1\n"  "OA_ISR_NOERR 2\n"  "OA_ISR_NOERR 3\n"
    "OA_ISR_NOERR 4\n"  "OA_ISR_NOERR 5\n"  "OA_ISR_NOERR 6\n"  "OA_ISR_NOERR 7\n"
    "OA_ISR_ERR   8\n"  "OA_ISR_NOERR 9\n"  "OA_ISR_ERR   10\n" "OA_ISR_ERR   11\n"
    "OA_ISR_ERR   12\n" "OA_ISR_ERR   13\n" "OA_ISR_ERR   14\n" "OA_ISR_NOERR 15\n"
    "OA_ISR_NOERR 16\n" "OA_ISR_ERR   17\n" "OA_ISR_NOERR 18\n" "OA_ISR_NOERR 19\n"
    "OA_ISR_NOERR 20\n" "OA_ISR_ERR   21\n" "OA_ISR_NOERR 22\n" "OA_ISR_NOERR 23\n"
    "OA_ISR_NOERR 24\n" "OA_ISR_NOERR 25\n" "OA_ISR_NOERR 26\n" "OA_ISR_NOERR 27\n"
    "OA_ISR_NOERR 28\n" "OA_ISR_ERR   29\n" "OA_ISR_ERR   30\n" "OA_ISR_NOERR 31\n"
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
  cr0 &= ~(1ULL << 2);
  cr0 |= (1ULL << 1);
  write_cr0(cr0);

  uint64_t cr4 = read_cr4();
  cr4 |= (1ULL << 9) | (1ULL << 10);
  write_cr4(cr4);
}

/* ---- 4-Level x86_64 Identity Page Tables (supports >4 GiB 64-bit BAR0/BAR1/BAR3!) ---- */

#define PT_FLAG_P       0x001ULL
#define PT_FLAG_RW      0x002ULL
#define PT_FLAG_PWT     0x008ULL
#define PT_FLAG_PCD     0x010ULL
#define PT_FLAG_PS      0x080ULL
#define PT_UC_BITS      (PT_FLAG_PWT | PT_FLAG_PCD) /* PAT3 = UC */

static uint64_t g_pt_root = 0;
static uint64_t g_pt_next = 0;
static uint64_t g_pt_limit = 0;

static uint64_t pt_alloc_page(void) {
  if (g_pt_next + 4096ULL > g_pt_limit) {
    com1_str("PT_ALLOC_OOM\r\n");
    halt_or_poweroff();
  }
  uint64_t pa = g_pt_next;
  g_pt_next += 4096ULL;
  zero_bytes((void *)(uintptr_t)pa, 4096ULL);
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
      /* Split existing 2 MiB huge page into 512 x 4 KiB PTEs. */
      uint64_t child = pt_alloc_page();
      uint64_t base = entry & ~0x1FFFFFULL;
      uint64_t flags = (entry & 0x1BULL);
      if (entry & (1ULL << 12)) flags |= (1ULL << 7); /* PAT bit 12 -> bit 7 */
      uint64_t *pt = (uint64_t *)(uintptr_t)child;
      for (uint64_t k = 0; k < 512ULL; k++) {
        pt[k] = (base + k * 4096ULL) | flags;
      }
      *slot = child | PT_FLAG_P | PT_FLAG_RW;
      tbl = child;
    } else {
      tbl = entry & ~0xFFFULL;
    }
  }
  uint64_t leaf_idx = (va >> leaf_shift) & 511ULL;
  return (uint64_t *)(uintptr_t)(tbl + leaf_idx * 8ULL);
}

static void pt_map_identity(uint64_t start_pa, uint64_t num_pages_4k, uint64_t cache_bits) {
  uint64_t pa = start_pa & ~0xFFFULL;
  uint64_t rem = num_pages_4k;
  while (rem > 0) {
    if (pa >= (1ULL << 47)) return; /* stay inside 48-bit canonical lower half */
    if (rem >= 512ULL && (pa & 0x1FFFFFULL) == 0) {
      uint64_t *pde = pt_walk_slot(pa, 21);
      *pde = pa | cache_bits | PT_FLAG_PS | PT_FLAG_RW | PT_FLAG_P;
      pa += 0x200000ULL;
      rem -= 512ULL;
    } else {
      uint64_t *pte = pt_walk_slot(pa, 12);
      *pte = pa | cache_bits | PT_FLAG_RW | PT_FLAG_P;
      pa += 4096ULL;
      rem -= 1ULL;
    }
  }
}

static void install_pat_and_cr3(uint64_t new_cr3) {
  uint64_t cr0 = read_cr0();
  uint64_t cr4 = read_cr4();
  write_cr0((cr0 | (1ULL << 30)) & ~(1ULL << 29)); /* CD=1, NW=0 */
  __asm__ volatile("wbinvd" ::: "memory");
  write_cr4(cr4 & ~(1ULL << 7)); /* clear PGE */
  write_cr3(read_cr3());
  /* PAT0=WB(6), PAT1=WT(4), PAT2=UC-(7), PAT3=UC(0), PAT4=WC(1), PAT5=WT(4), PAT6=UC-(7), PAT7=UC(0) */
  wrmsr(0x277U, 0x0007040100070406ULL);
  __asm__ volatile("wbinvd" ::: "memory");
  write_cr3(new_cr3);
  write_cr0(cr0);
  write_cr4(cr4);
}

/* ---- Static BSS Arenas for Rehearsal Mode & UEFI MemoryMap ---- */

static uint8_t  g_mmap_buf[65536]      __attribute__((aligned(16)));
static uint8_t  g_rom_buf[4096]        __attribute__((aligned(4096)));
static uint8_t  g_elf_buf[512]         __attribute__((aligned(64)));
static uint8_t  g_radix_arena[16384]   __attribute__((aligned(4096)));
static uint64_t g_radix_frames[513]    __attribute__((aligned(64)));
static uint8_t  g_tx_q[0x40000]        __attribute__((aligned(4096)));
static uint8_t  g_peer_q[0x40000]      __attribute__((aligned(4096)));
static uint8_t  g_wire_a[65536]        __attribute__((aligned(4096)));
static uint8_t  g_wire_b[65536]        __attribute__((aligned(4096)));
static uint8_t  g_frag_payload[131072] __attribute__((aligned(4096)));
static uint8_t  g_gmmu_tables[65536]   __attribute__((aligned(4096)));

/* ---- UTF-16 ESP payload filenames ---- */

static const uint16_t PATH_GSP_DAT[]    = {'\\', 'G', 'S', 'P', '.', 'D', 'A', 'T', 0};
static const uint16_t PATH_BOOTER_BIN[] = {'\\', 'B', 'O', 'O', 'T', 'E', 'R', '.', 'B', 'I', 'N', 0};
static const uint16_t PATH_SMOKE_CGP[]  = {'\\', 'S', 'M', 'O', 'K', 'E', '.', 'C', 'G', 'P', 0};

/* Hardware arena constants matching hw_bringup.coax */
#define HW_DMA_ARENA_BYTES  0x02800000ULL /* 40 MiB */
#define HW_FW_IMG_BYTES     0x06000000ULL /* 96 MiB */
#define HW_FW_FRAMES_COUNT  24576ULL      /* 192 KiB */
#define HW_PT_POOL_BYTES    0x01000000ULL /* 16 MiB */

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
  com1_init();
  com1_str("EFI_ENTRY: COM1 online\r\n");

  EFI_BOOT_SERVICES *bs = SystemTable->BootServices;
  if (bs->SetWatchdogTimer) {
    bs->SetWatchdogTimer(0, 0, 0, NULL);
  }

  /* Discover ACPI MCFG + PCIe ECAM + detect physical NVIDIA GA10x/AD10x GPU. */
  PciGpuInfo gpu;
  discover_pcie_and_gpu(SystemTable, &gpu);

  LoadedBlob gsp_blob = {0, 0};
  LoadedBlob booter_blob = {0, 0};
  LoadedBlob smoke_blob = {0, 0};
  uint64_t fw_img_pa = 0;
  uint64_t fw_frames_pa = 0;
  uint64_t dma_pa = 0;
  uint64_t pt_pool_pa = 0;
  bool hw_mode = false;

  if (gpu.found) {
    probe_pci_bar_sizes(bs, &gpu);
    com1_str("EFI_GPU: detected 10de:");
    com1_hex64((uint64_t)(gpu.vendor_device >> 16));
    com1_str(" bar0=");
    com1_hex64(gpu.bar0);
    com1_str(" bar1=");
    com1_hex64(gpu.bar1);
    com1_str(" bar1_sz=");
    com1_hex64(gpu.bar1_size);
    com1_str("\r\n");

    EFI_FILE_PROTOCOL *vol = find_payload_volume(ImageHandle, bs, PATH_GSP_DAT);
    if (!vol) {
      com1_str("EFI_GPU_ERR: \\GSP.DAT volume not found on ESP\r\n");
      halt_or_poweroff();
    }
    if (!load_file_from_vol(bs, vol, PATH_GSP_DAT, &gsp_blob)) {
      com1_str("EFI_GPU_ERR: failed to load \\GSP.DAT\r\n");
      halt_or_poweroff();
    }
    if (!load_file_from_vol(bs, vol, PATH_BOOTER_BIN, &booter_blob)) {
      com1_str("EFI_GPU_ERR: failed to load \\BOOTER.BIN\r\n");
      halt_or_poweroff();
    }
    if (!load_file_from_vol(bs, vol, PATH_SMOKE_CGP, &smoke_blob)) {
      com1_str("EFI_GPU_ERR: failed to load \\SMOKE.CGP\r\n");
      halt_or_poweroff();
    }
    vol->Close(vol);

    if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_FW_IMG_BYTES >> 12, &fw_img_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (HW_FW_FRAMES_COUNT * 8ULL + 4095ULL) >> 12, &fw_frames_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_DMA_ARENA_BYTES >> 12, &dma_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_PT_POOL_BYTES >> 12, &pt_pool_pa) != 0) {
      com1_str("EFI_GPU_ERR: AllocatePages failed (boot QEMU with >= 2G RAM)\r\n");
      halt_or_poweroff();
    }
    com1_str("EFI_GPU: payloads loaded GSP=");
    com1_dec64(gsp_blob.size);
    com1_str(" BOOTER=");
    com1_dec64(booter_blob.size);
    com1_str(" SMOKE=");
    com1_dec64(smoke_blob.size);
    com1_str(" dma_pa=");
    com1_hex64(dma_pa);
    com1_str("\r\n");
    hw_mode = true;
  }

  /* ExitBootServices retry loop with zero intervening allocations. */
  uint64_t final_map_size = 0;
  uint64_t final_desc_size = 0;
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
      final_map_size = map_size;
      final_desc_size = desc_size;
      exited = true;
      break;
    }
  }
  if (!exited) {
    com1_str("EFI_ENTRY: ExitBootServices FAILED\r\n");
    halt_or_poweroff();
  }

  install_gdt_and_idt();
  enable_sse_fxsr();

  if (hw_mode) {
    /* Build fresh 4-level x86_64 identity page tables covering ALL RAM + >4 GiB 64-bit BAR0/BAR1/BAR3! */
    g_pt_root = pt_pool_pa;
    g_pt_next = pt_pool_pa;
    g_pt_limit = pt_pool_pa + HW_PT_POOL_BYTES;
    (void)pt_alloc_page(); /* PML4 root */

    if (final_desc_size >= 40ULL) {
      for (uint64_t off = 0; off + final_desc_size <= final_map_size; off += final_desc_size) {
        const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)(g_mmap_buf + off);
        if (d->Type == 0 || d->Type == 8 || d->Type > 10 || d->NumberOfPages == 0) continue;
        uint64_t cache = (d->Attribute & 8ULL) ? 0ULL : PT_UC_BITS;
        pt_map_identity(d->PhysicalStart, d->NumberOfPages, cache);
      }
    }
    /* Guarantee all allocated payload/DMA/PT buffers are mapped WB. */
    pt_map_identity(gsp_blob.pa, (gsp_blob.size + 4095ULL) >> 12, 0ULL);
    pt_map_identity(booter_blob.pa, (booter_blob.size + 4095ULL) >> 12, 0ULL);
    pt_map_identity(smoke_blob.pa, (smoke_blob.size + 4095ULL) >> 12, 0ULL);
    pt_map_identity(fw_img_pa, HW_FW_IMG_BYTES >> 12, 0ULL);
    pt_map_identity(fw_frames_pa, (HW_FW_FRAMES_COUNT * 8ULL + 4095ULL) >> 12, 0ULL);
    pt_map_identity(dma_pa, HW_DMA_ARENA_BYTES >> 12, 0ULL);
    pt_map_identity(pt_pool_pa, HW_PT_POOL_BYTES >> 12, 0ULL);

    /* Map MCFG ECAM + GPU ECAM page + 64-bit GPU BAR0/BAR1/BAR3 as UC! */
    if (gpu.mcfg_base) {
      pt_map_identity(gpu.mcfg_base, 4096ULL, PT_UC_BITS); /* 16 MiB ECAM */
    }
    if (gpu.ecam_addr) {
      pt_map_identity(gpu.ecam_addr & ~0xFFFULL, 1ULL, PT_UC_BITS);
    }
    if (gpu.bar0 && gpu.bar0_size) {
      pt_map_identity(gpu.bar0, (gpu.bar0_size + 4095ULL) >> 12, PT_UC_BITS);
    }
    if (gpu.bar1 && gpu.bar1_size) {
      pt_map_identity(gpu.bar1, (gpu.bar1_size + 4095ULL) >> 12, PT_UC_BITS);
    }
    if (gpu.bar3 && gpu.bar3_size) {
      pt_map_identity(gpu.bar3, (gpu.bar3_size + 4095ULL) >> 12, PT_UC_BITS);
    }

    install_pat_and_cr3(g_pt_root);

    /* Zero 40 MiB DMA arena cleanly before handing to Coax driver. */
    zero_bytes((void *)(uintptr_t)dma_pa, HW_DMA_ARENA_BYTES);

    uint64_t cr3 = read_cr3();
    uint64_t ia32_pat = rdmsr(0x277U);
    uint32_t bdf = (gpu.bus << 8) | (gpu.dev << 3) | gpu.fn;

    (void)oa_m2_hw_run(
        cr3,
        ia32_pat,
        gpu.pcie_funcs,
        gpu.domain,
        bdf,
        gpu.vendor_device,
        gpu.ecam_addr,
        gpu.bar0,
        gpu.bar1,
        gpu.bar3,
        (coax_rv_u8){(const uint8_t *)(uintptr_t)gsp_blob.pa, (int64_t)gsp_blob.size},
        (coax_rv_u8){(const uint8_t *)(uintptr_t)booter_blob.pa, (int64_t)booter_blob.size},
        (coax_rv_u8){(const uint8_t *)(uintptr_t)smoke_blob.pa, (int64_t)smoke_blob.size},
        fw_img_pa,
        (coax_v_u8){(uint8_t *)(uintptr_t)fw_img_pa, (int64_t)HW_FW_IMG_BYTES},
        (coax_v_u64){(uint64_t *)(uintptr_t)fw_frames_pa, (int64_t)HW_FW_FRAMES_COUNT},
        dma_pa,
        (coax_v_u8){(uint8_t *)(uintptr_t)dma_pa, (int64_t)HW_DMA_ARENA_BYTES});
    halt_or_poweroff();
  }

  /* Non-VFIO Rehearsal Mode: identical zero-regression M2 rehearsal path. */
  uint64_t cr3 = read_cr3();
  uint64_t ia32_pat = rdmsr(0x277U);
  (void)oa_m2_rehearsal_run(
      cr3,
      ia32_pat,
      gpu.pcie_funcs,
      (coax_v_u8){g_rom_buf, (int64_t)sizeof(g_rom_buf)},
      (coax_v_u8){g_elf_buf, (int64_t)sizeof(g_elf_buf)},
      (coax_v_u8){g_radix_arena, (int64_t)sizeof(g_radix_arena)},
      (coax_v_u64){g_radix_frames, (int64_t)(sizeof(g_radix_frames) / sizeof(g_radix_frames[0]))},
      (coax_v_u8){g_tx_q, (int64_t)sizeof(g_tx_q)},
      (coax_v_u8){g_peer_q, (int64_t)sizeof(g_peer_q)},
      (coax_v_u8){g_wire_a, (int64_t)sizeof(g_wire_a)},
      (coax_v_u8){g_wire_b, (int64_t)sizeof(g_wire_b)},
      (coax_v_u8){g_frag_payload, (int64_t)sizeof(g_frag_payload)},
      (coax_v_u8){g_gmmu_tables, (int64_t)sizeof(g_gmmu_tables)});

  halt_or_poweroff();
}
