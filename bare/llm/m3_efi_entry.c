/* Firm reason: 1 (freestanding dual-mode UEFI PE32+ entry: non-VFIO BlockIO + Coax M3 Qwen4 rehearsal AND physical NVIDIA GA10x/AD10x RTX 4080 bare-metal Qwen4-35B-A3B silicon inference with ACPI MCFG ECAM discovery, ESP firmware loading, >4 GiB 64-bit LBA BlockIO GGUF streaming, 4-level x86_64 identity page tables covering 64 GiB RAM + 64-bit PCIe BARs, private GDT/IDT/stack/SSE/PAT; zero libc/CUDA/Linux) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "m3_silicon_root.h"
#include "qwen4_silicon_rt.h"

int _fltused = 0;

extern uint64_t oa_rdtsc(void);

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

static void com1_hex32(uint32_t v) {
  static const char hex[] = "0123456789abcdef";
  com1_str("0x");
  for (int i = 7; i >= 0; i--) {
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

static void com1_dec32(int32_t v) {
  if (v < 0) {
    com1_putc('-');
    com1_dec64((uint64_t)(-(int64_t)v));
  } else {
    com1_dec64((uint64_t)v);
  }
}

static void com1_fixed_x100(uint64_t num, uint64_t den) {
  if (den == 0) { com1_str("0.00"); return; }
  uint64_t scaled = (num * 100ULL) / den;
  com1_dec64(scaled / 100ULL);
  com1_putc('.');
  uint64_t frac = scaled % 100ULL;
  com1_putc((uint8_t)('0' + (frac / 10ULL)));
  com1_putc((uint8_t)('0' + (frac % 10ULL)));
}

static void com1_json_escaped(const char *s, size_t n) {
  static const char hx[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (uint8_t)s[i];
    if (c == '"') { com1_str("\\\""); }
    else if (c == '\\') { com1_str("\\\\"); }
    else if (c == '\n') { com1_str("\\n"); }
    else if (c == '\r') { com1_str("\\r"); }
    else if (c == '\t') { com1_str("\\t"); }
    else if (c < 0x20U) {
      com1_str("\\u00");
      com1_putc((uint8_t)hx[(c >> 4) & 0xFU]);
      com1_putc((uint8_t)hx[c & 0xFU]);
    } else {
      com1_putc(c);
    }
  }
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

/* ---- UEFI 2.10 minimal table, SimpleFS, PciIo & BlockIO layouts ---- */

#define EFIAPI __attribute__((ms_abi))
#define EFI_ALLOCATE_ANY_PAGES 0U
#define EFI_LOADER_DATA        2U
#define EFI_LOCATE_BY_PROTOCOL 2U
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

typedef EFI_STATUS(EFIAPI *EFI_STALL)(uint64_t Microseconds);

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
  EFI_STALL Stall;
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
_Static_assert(offsetof(EFI_BOOT_SERVICES, Stall) == 248, "Stall");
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

typedef struct {
  uint32_t Revision;
  uint32_t Pad;
  EFI_HANDLE ParentHandle;
  EFI_SYSTEM_TABLE *SystemTable;
  EFI_HANDLE DeviceHandle;
} EFI_LOADED_IMAGE_PROTOCOL;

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

typedef struct {
  uint64_t Revision;
  EFI_STATUS(EFIAPI *OpenVolume)(void *This, EFI_FILE_PROTOCOL **Root);
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

typedef struct {
  void *f0, *f1, *f2, *f3, *f4, *f5, *f6, *f7, *f8, *f9, *f10, *f11, *f12, *f13;
  EFI_STATUS(EFIAPI *GetLocation)(void *This, uint64_t *Seg, uint64_t *Bus, uint64_t *Dev, uint64_t *Fn);
  EFI_STATUS(EFIAPI *Attributes)(void *This, uint32_t Operation, uint64_t Attributes, uint64_t *Result);
  EFI_STATUS(EFIAPI *GetBarAttributes)(void *This, uint8_t BarIndex, uint64_t *Supports, void **Resources);
} EFI_PCI_IO_PROTOCOL;

static const EFI_GUID GUID_BLOCK_IO = {
    0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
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

static uint32_t rd_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64_le(const uint8_t *p) {
  return (uint64_t)rd_u32_le(p) | ((uint64_t)rd_u32_le(p + 4) << 32);
}

static bool is_supported_nvidia_gpu(uint32_t vendor_device) {
  uint16_t vendor = (uint16_t)(vendor_device & 0xFFFFU);
  uint16_t dev = (uint16_t)((vendor_device >> 16) & 0xFFFFU);
  if (vendor != 0x10DEU) return false;
  switch (dev) {
    case 0x2203: case 0x2204: case 0x2206: case 0x2208: case 0x220A: case 0x2216:
    case 0x2230: case 0x2231: case 0x2232: case 0x2235:
    case 0x2482: case 0x2484: case 0x2486: case 0x2488: case 0x2489: case 0x24B0:
    case 0x2503: case 0x2504:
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
  gpu->bar0_size = 16ULL * 1024ULL * 1024ULL;
  gpu->bar1_size = 256ULL * 1024ULL * 1024ULL;
  gpu->bar3_size = 32ULL * 1024ULL * 1024ULL;

  uint64_t count = 0;
  EFI_HANDLE *handles = NULL;
  if (bs->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, &GUID_PCI_IO, NULL, &count, &handles) != 0 || !handles) {
    return;
  }
  for (uint64_t i = 0; i < count; i++) {
    EFI_PCI_IO_PROTOCOL *pio = NULL;
    if (bs->HandleProtocol(handles[i], &GUID_PCI_IO, (void **)&pio) != 0 || !pio) continue;
    uint64_t seg = 0, bus = 0, dev = 0, fn = 0;
    if (pio->GetLocation(pio, &seg, &bus, &dev, &fn) != 0) continue;
    if (seg != gpu->domain || bus != gpu->bus || dev != gpu->dev || fn != gpu->fn) continue;

    uint64_t supported = 0;
    if (pio->Attributes(pio, 4U, 0, &supported) == 0) {
      uint64_t want = supported & 0x0006ULL;
      if (want) (void)pio->Attributes(pio, 1U, want, NULL);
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
          uint64_t addr_min = rd_u64_le(r + 14);
          uint64_t addr_len = rd_u64_le(r + 38);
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
  zero_bytes_fast(gpu, sizeof(*gpu));
  const ACPI_RSDP_20 *rsdp = NULL;
  for (uint64_t i = 0; i < st->NumberOfTableEntries; i++) {
    if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &GUID_ACPI_20)) {
      rsdp = (const ACPI_RSDP_20 *)st->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (!rsdp || !sig_eq(rsdp->Signature, "RSD PTR ", 8) || !acpi_checksum_ok(rsdp, 20)) return;
  if (rsdp->Revision < 2 || rsdp->Length < 36 || !acpi_checksum_ok(rsdp, rsdp->Length) || !rsdp->XsdtAddress) return;
  const ACPI_SDT_HEADER *xsdt = (const ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
  if (!sig_eq(xsdt->Signature, "XSDT", 4) || xsdt->Length < sizeof(ACPI_SDT_HEADER) || !acpi_checksum_ok(xsdt, xsdt->Length)) return;

  const ACPI_SDT_HEADER *mcfg = NULL;
  uint32_t ptr_count = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8U;
  const uint8_t *entries = (const uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER);
  for (uint32_t i = 0; i < ptr_count; i++) {
    uint64_t addr = rd_u64_le(entries + (uint64_t)i * 8ULL);
    if (!addr) continue;
    const ACPI_SDT_HEADER *hdr = (const ACPI_SDT_HEADER *)(uintptr_t)addr;
    if (sig_eq(hdr->Signature, "MCFG", 4) && hdr->Length >= sizeof(ACPI_SDT_HEADER) + 8 &&
        acpi_checksum_ok(hdr, hdr->Length)) {
      mcfg = hdr;
      break;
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
        uint8_t hdr_type = *(volatile uint8_t *)(uintptr_t)(a0 + 0x0E);
        uint32_t max_fn = (hdr_type & 0x80U) ? 8U : 1U;
        for (uint32_t fn = 0; fn < max_fn; fn++) {
          uint64_t addr = a0 + ((uint64_t)fn << 12);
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

/* ---- UEFI Pre-ExitBootServices ESP File Loader & >4 GiB BlockIO OAMD0001 Streamer ---- */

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
  if (vol->Open(vol, &fh, path, EFI_FILE_MODE_READ, 0) != 0 || !fh) return false;
  uint64_t info_sz = sizeof(g_file_info_buf);
  if (fh->GetInfo(fh, &GUID_FILE_INFO, &info_sz, g_file_info_buf) != 0) {
    fh->Close(fh);
    return false;
  }
  uint64_t fsz = rd_u64_le(g_file_info_buf + 8);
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
  if (bs->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, &GUID_SIMPLE_FS, NULL, &n, &handles) != 0 || !handles) {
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

static bool gpt_name_eq_coax_model(const uint8_t *ent) {
  static const char want[] = "COAX-MODEL-DATA";
  for (int i = 0; i < 15; i++) {
    uint16_t ch = (uint16_t)ent[56 + i * 2] | ((uint16_t)ent[56 + i * 2 + 1] << 8);
    if (ch != (uint16_t)want[i]) return false;
  }
  uint16_t term = (uint16_t)ent[56 + 15 * 2] | ((uint16_t)ent[56 + 15 * 2 + 1] << 8);
  return term == 0;
}

static bool stream_blockio_bytes(
    EFI_BLOCK_IO_PROTOCOL *bio,
    uint64_t part_first_lba,
    uint64_t byte_off,
    uint64_t nbytes,
    uint64_t dst_pa,
    const char *tag) {
  uint32_t bs = bio->Media->BlockSize;
  if (bs < 512 || (byte_off % bs) != 0) return false;
  uint64_t cur_lba = part_first_lba + (byte_off / (uint64_t)bs);
  uint64_t done = 0;
  uint64_t next_log = (4ULL << 30);
  const uint64_t max_chunk = 4ULL * 1024ULL * 1024ULL; /* 4 MiB aligned DMA reads */

  while (done < nbytes) {
    uint64_t rem = nbytes - done;
    uint64_t aligned_rem = rem - (rem % (uint64_t)bs);
    if (aligned_rem > 0) {
      uint64_t take = (aligned_rem > max_chunk) ? max_chunk : aligned_rem;
      if (bio->ReadBlocks(bio, bio->Media->MediaId, cur_lba, take, (void *)(uintptr_t)(dst_pa + done)) != 0) {
        return false;
      }
      done += take;
      cur_lba += take / (uint64_t)bs;
    } else {
      /* Final partial sector via aligned bounce buffer */
      if (bio->ReadBlocks(bio, bio->Media->MediaId, cur_lba, (uint64_t)bs, g_bio_bounce) != 0) {
        return false;
      }
      uint8_t *dst = (uint8_t *)(uintptr_t)(dst_pa + done);
      for (uint64_t i = 0; i < rem; i++) dst[i] = g_bio_bounce[i];
      done += rem;
    }
    if (tag && done >= next_log) {
      com1_str("EFI_BLOCKIO_STREAM: ");
      com1_str(tag);
      com1_str(" ");
      com1_dec64(done >> 20);
      com1_str("/");
      com1_dec64(nbytes >> 20);
      com1_str(" MiB\r\n");
      next_log += (4ULL << 30);
    }
  }
  return true;
}

typedef struct {
  bool     found;
  uint64_t cgp_pa;
  uint64_t cgp_size;
  uint64_t shard0_pa;
  uint64_t shard0_size;
  uint64_t shard1_pa;
  uint64_t shard1_size;
} StreamedModel;

static bool locate_and_stream_oamd(EFI_BOOT_SERVICES *bs, StreamedModel *out) {
  zero_bytes_fast(out, sizeof(*out));
  static uint8_t lba1[4096] __attribute__((aligned(4096)));
  static uint8_t ents[32768] __attribute__((aligned(4096)));
  static uint8_t hdr512[4096] __attribute__((aligned(4096)));

  for (uint32_t d = 0; d < g_bio_count; d++) {
    EFI_BLOCK_IO_PROTOCOL *bio = g_bio_devs[d];
    if (!bio || !bio->Media || !bio->Media->MediaPresent) continue;
    uint32_t sec = bio->Media->BlockSize;
    if (sec < 512 || sec > 4096) continue;
    if (bio->ReadBlocks(bio, bio->Media->MediaId, 1ULL, (uint64_t)sec, lba1) != 0) continue;
    if (!sig_eq((const char *)lba1, "EFI PART", 8)) continue;
    uint64_t part_lba = rd_u64_le(lba1 + 72);
    uint32_t n_ents = rd_u32_le(lba1 + 80);
    uint32_t ent_sz = rd_u32_le(lba1 + 84);
    if (n_ents == 0 || n_ents > 128 || ent_sz < 128 || ent_sz > 256) continue;
    uint64_t read_sz = ((uint64_t)n_ents * (uint64_t)ent_sz + sec - 1ULL) & ~((uint64_t)sec - 1ULL);
    if (read_sz > sizeof(ents)) read_sz = sizeof(ents) - (sizeof(ents) % sec);
    if (bio->ReadBlocks(bio, bio->Media->MediaId, part_lba, read_sz, ents) != 0) continue;

    for (uint32_t i = 0; i < n_ents && (uint64_t)(i + 1) * ent_sz <= read_sz; i++) {
      const uint8_t *e = ents + (uint64_t)i * ent_sz;
      if (!gpt_name_eq_coax_model(e)) continue;
      uint64_t first_lba = rd_u64_le(e + 32);
      if (bio->ReadBlocks(bio, bio->Media->MediaId, first_lba, (uint64_t)sec, hdr512) != 0) continue;
      if (!sig_eq((const char *)hdr512, "OAMD0001", 8)) continue;

      uint32_t ver = rd_u32_le(hdr512 + 8);
      uint32_t scount = rd_u32_le(hdr512 + 12);
      uint64_t cgp_off = rd_u64_le(hdr512 + 16);
      uint64_t cgp_len = rd_u64_le(hdr512 + 24);
      uint64_t s0_off  = rd_u64_le(hdr512 + 32);
      uint64_t s0_len  = rd_u64_le(hdr512 + 40);
      uint64_t s1_off  = (scount >= 2) ? rd_u64_le(hdr512 + 48) : 0ULL;
      uint64_t s1_len  = (scount >= 2) ? rd_u64_le(hdr512 + 56) : 0ULL;
      if (ver != 1 || scount < 1 || cgp_len == 0 || s0_len == 0) continue;

      com1_str("EFI_BLOCKIO_OAMD: dev="); com1_dec64(d);
      com1_str(" lba="); com1_dec64(first_lba);
      com1_str(" shards="); com1_dec64(scount);
      com1_str(" cgp="); com1_dec64(cgp_len);
      com1_str(" s0_mb="); com1_dec64(s0_len >> 20);
      com1_str(" s1_mb="); com1_dec64(s1_len >> 20);
      com1_str("\r\n");

      uint64_t cgp_pa = 0, s0_pa = 0, s1_pa = 0;
      if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (cgp_len + 4095ULL) >> 12, &cgp_pa) != 0 || !cgp_pa) {
        com1_str("EFI_BLOCKIO_ERR: AllocatePages cgp failed\r\n");
        return false;
      }
      if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (s0_len + 4095ULL) >> 12, &s0_pa) != 0 || !s0_pa) {
        com1_str("EFI_BLOCKIO_ERR: AllocatePages shard0 failed (need >= 44G RAM)\r\n");
        return false;
      }
      if (s1_len > 0) {
        if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (s1_len + 4095ULL) >> 12, &s1_pa) != 0 || !s1_pa) {
          com1_str("EFI_BLOCKIO_ERR: AllocatePages shard1 failed\r\n");
          return false;
        }
      }

      if (!stream_blockio_bytes(bio, first_lba, cgp_off, cgp_len, cgp_pa, NULL)) {
        com1_str("EFI_BLOCKIO_ERR: ReadBlocks cgp failed\r\n");
        return false;
      }
      if (!stream_blockio_bytes(bio, first_lba, s0_off, s0_len, s0_pa, "shard0")) {
        com1_str("EFI_BLOCKIO_ERR: ReadBlocks shard0 failed\r\n");
        return false;
      }
      if (s1_len > 0) {
        if (!stream_blockio_bytes(bio, first_lba, s1_off, s1_len, s1_pa, "shard1")) {
          com1_str("EFI_BLOCKIO_ERR: ReadBlocks shard1 failed\r\n");
          return false;
        }
      }
      com1_str("EFI_BLOCKIO_STREAM: COMPLETE s0_pa="); com1_hex64(s0_pa);
      com1_str(" s1_pa="); com1_hex64(s1_pa);
      com1_str("\r\n");

      out->found = true;
      out->cgp_pa = cgp_pa;
      out->cgp_size = cgp_len;
      out->shard0_pa = s0_pa;
      out->shard0_size = s0_len;
      out->shard1_pa = s1_pa;
      out->shard1_size = s1_len;
      return true;
    }
  }
  return false;
}

/* ---- Private 64-bit GDT, 256-gate IDT, SSE/FXSR, 4-Level x86_64 Page Tables ---- */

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
static uint8_t g_ring0_stack[524288] __attribute__((aligned(4096)));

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
    ".macro M3_ISR_NOERR vec\n"
    ".globl m3_isr_\\vec\n"
    "m3_isr_\\vec:\n"
    "  pushq $0\n"
    "  pushq $\\vec\n"
    "  jmp m3_isr_common\n"
    ".endm\n"
    ".macro M3_ISR_ERR vec\n"
    ".globl m3_isr_\\vec\n"
    "m3_isr_\\vec:\n"
    "  pushq $\\vec\n"
    "  jmp m3_isr_common\n"
    ".endm\n"
    "M3_ISR_NOERR 0\n"  "M3_ISR_NOERR 1\n"  "M3_ISR_NOERR 2\n"  "M3_ISR_NOERR 3\n"
    "M3_ISR_NOERR 4\n"  "M3_ISR_NOERR 5\n"  "M3_ISR_NOERR 6\n"  "M3_ISR_NOERR 7\n"
    "M3_ISR_ERR   8\n"  "M3_ISR_NOERR 9\n"  "M3_ISR_ERR   10\n" "M3_ISR_ERR   11\n"
    "M3_ISR_ERR   12\n" "M3_ISR_ERR   13\n" "M3_ISR_ERR   14\n" "M3_ISR_NOERR 15\n"
    "M3_ISR_NOERR 16\n" "M3_ISR_ERR   17\n" "M3_ISR_NOERR 18\n" "M3_ISR_NOERR 19\n"
    "M3_ISR_NOERR 20\n" "M3_ISR_ERR   21\n" "M3_ISR_NOERR 22\n" "M3_ISR_NOERR 23\n"
    "M3_ISR_NOERR 24\n" "M3_ISR_NOERR 25\n" "M3_ISR_NOERR 26\n" "M3_ISR_NOERR 27\n"
    "M3_ISR_NOERR 28\n" "M3_ISR_ERR   29\n" "M3_ISR_ERR   30\n" "M3_ISR_NOERR 31\n"
    ".globl m3_isr_irq\n"
    "m3_isr_irq:\n"
    "  pushq $0\n"
    "  pushq $255\n"
    "  jmp m3_isr_common\n"
    "m3_isr_common:\n"
    "  movq 0(%rsp), %rcx\n"
    "  movq 8(%rsp), %rdx\n"
    "  movq 16(%rsp), %r8\n"
    "  movq %cr2, %r9\n"
    "  andq $-16, %rsp\n"
    "  subq $32, %rsp\n"
    "  call oa_m3_exception_handler\n"
    "1: cli; hlt; jmp 1b\n"
    ".globl m3_switch_stack_and_call\n"
    "m3_switch_stack_and_call:\n"
    "  movq %rdx, %rsp\n"
    "  andq $-16, %rsp\n"
    "  subq $32, %rsp\n"
    "  movq %rcx, %rax\n"
    "  call *%rax\n"
    "2: cli; hlt; jmp 2b\n"
);

extern void m3_isr_0(void);  extern void m3_isr_1(void);  extern void m3_isr_2(void);  extern void m3_isr_3(void);
extern void m3_isr_4(void);  extern void m3_isr_5(void);  extern void m3_isr_6(void);  extern void m3_isr_7(void);
extern void m3_isr_8(void);  extern void m3_isr_9(void);  extern void m3_isr_10(void); extern void m3_isr_11(void);
extern void m3_isr_12(void); extern void m3_isr_13(void); extern void m3_isr_14(void); extern void m3_isr_15(void);
extern void m3_isr_16(void); extern void m3_isr_17(void); extern void m3_isr_18(void); extern void m3_isr_19(void);
extern void m3_isr_20(void); extern void m3_isr_21(void); extern void m3_isr_22(void); extern void m3_isr_23(void);
extern void m3_isr_24(void); extern void m3_isr_25(void); extern void m3_isr_26(void); extern void m3_isr_27(void);
extern void m3_isr_28(void); extern void m3_isr_29(void); extern void m3_isr_30(void); extern void m3_isr_31(void);
extern void m3_isr_irq(void);
extern _Noreturn void m3_switch_stack_and_call(void (*fn)(void), uint64_t stack_top);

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
  set_idt_gate(0,  (uintptr_t)m3_isr_0);  set_idt_gate(1,  (uintptr_t)m3_isr_1);
  set_idt_gate(2,  (uintptr_t)m3_isr_2);  set_idt_gate(3,  (uintptr_t)m3_isr_3);
  set_idt_gate(4,  (uintptr_t)m3_isr_4);  set_idt_gate(5,  (uintptr_t)m3_isr_5);
  set_idt_gate(6,  (uintptr_t)m3_isr_6);  set_idt_gate(7,  (uintptr_t)m3_isr_7);
  set_idt_gate(8,  (uintptr_t)m3_isr_8);  set_idt_gate(9,  (uintptr_t)m3_isr_9);
  set_idt_gate(10, (uintptr_t)m3_isr_10); set_idt_gate(11, (uintptr_t)m3_isr_11);
  set_idt_gate(12, (uintptr_t)m3_isr_12); set_idt_gate(13, (uintptr_t)m3_isr_13);
  set_idt_gate(14, (uintptr_t)m3_isr_14); set_idt_gate(15, (uintptr_t)m3_isr_15);
  set_idt_gate(16, (uintptr_t)m3_isr_16); set_idt_gate(17, (uintptr_t)m3_isr_17);
  set_idt_gate(18, (uintptr_t)m3_isr_18); set_idt_gate(19, (uintptr_t)m3_isr_19);
  set_idt_gate(20, (uintptr_t)m3_isr_20); set_idt_gate(21, (uintptr_t)m3_isr_21);
  set_idt_gate(22, (uintptr_t)m3_isr_22); set_idt_gate(23, (uintptr_t)m3_isr_23);
  set_idt_gate(24, (uintptr_t)m3_isr_24); set_idt_gate(25, (uintptr_t)m3_isr_25);
  set_idt_gate(26, (uintptr_t)m3_isr_26); set_idt_gate(27, (uintptr_t)m3_isr_27);
  set_idt_gate(28, (uintptr_t)m3_isr_28); set_idt_gate(29, (uintptr_t)m3_isr_29);
  set_idt_gate(30, (uintptr_t)m3_isr_30); set_idt_gate(31, (uintptr_t)m3_isr_31);
  for (uint32_t v = 32; v < 256; v++) set_idt_gate(v, (uintptr_t)m3_isr_irq);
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

#define PT_FLAG_P       0x001ULL
#define PT_FLAG_RW      0x002ULL
#define PT_FLAG_PWT     0x008ULL
#define PT_FLAG_PCD     0x010ULL
#define PT_FLAG_PS      0x080ULL
#define PT_UC_BITS      (PT_FLAG_PWT | PT_FLAG_PCD)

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
  uint64_t leaf_idx = (va >> leaf_shift) & 511ULL;
  return (uint64_t *)(uintptr_t)(tbl + leaf_idx * 8ULL);
}

static void pt_map_identity(uint64_t start_pa, uint64_t num_pages_4k, uint64_t cache_bits) {
  uint64_t pa = start_pa & ~0xFFFULL;
  uint64_t rem = num_pages_4k;
  while (rem > 0) {
    if (pa >= (1ULL << 47)) return;
    if (rem >= 512ULL && (pa & 0x1FFFFFULL) == 0ULL) {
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

/* ---- Static BSS Arenas for Non-VFIO Rehearsal & Silicon Boot State ---- */

static uint8_t  g_mmap_buf[131072]     __attribute__((aligned(16)));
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

static const uint16_t PATH_GSP_DAT[]    = {'\\', 'G', 'S', 'P', '.', 'D', 'A', 'T', 0};
static const uint16_t PATH_BOOTER_BIN[] = {'\\', 'B', 'O', 'O', 'T', 'E', 'R', '.', 'B', 'I', 'N', 0};

#define HW_DMA_ARENA_BYTES  0x02800000ULL /* 40 MiB */
#define HW_FW_IMG_BYTES     0x06000000ULL /* 96 MiB */
#define HW_FW_FRAMES_COUNT  24576ULL      /* 192 KiB */
#define HW_PT_POOL_BYTES    0x01000000ULL /* 16 MiB */
#define HW_LAUNCH_BYTES     0x04000000ULL /* 64 MiB */
#define HW_WORK_BYTES       0x02000000ULL /* 32 MiB */

typedef struct {
  PciGpuInfo    gpu;
  LoadedBlob    gsp_blob;
  LoadedBlob    booter_blob;
  StreamedModel model;
  uint64_t      fw_img_pa;
  uint64_t      fw_frames_pa;
  uint64_t      dma_pa;
  uint64_t      pt_pool_pa;
  uint64_t      launch_pa;
  uint64_t      work_pa;
  uint64_t      ctx_pa;
  uint64_t      tsc_per_ms;
  uint64_t      final_map_size;
  uint64_t      final_desc_size;
} SiliconBootState;

static SiliconBootState g_sboot;

static void run_silicon_main_on_private_stack(void) {
  SiliconBootState *sb = &g_sboot;

  /* Build fresh 4-level x86_64 identity page tables covering ALL RAM + >4 GiB 64-bit BAR0/BAR1/BAR3! */
  g_pt_root = sb->pt_pool_pa;
  g_pt_next = sb->pt_pool_pa;
  g_pt_limit = sb->pt_pool_pa + HW_PT_POOL_BYTES;
  (void)pt_alloc_page();

  if (sb->final_desc_size >= 40ULL) {
    for (uint64_t off = 0; off + sb->final_desc_size <= sb->final_map_size; off += sb->final_desc_size) {
      const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)(g_mmap_buf + off);
      if (d->Type == 0 || d->Type == 8 || d->Type > 10 || d->NumberOfPages == 0) continue;
      uint64_t cache = (d->Attribute & 8ULL) ? 0ULL : PT_UC_BITS;
      pt_map_identity(d->PhysicalStart, d->NumberOfPages, cache);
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
  if (sb->model.shard1_size > 0) {
    pt_map_identity(sb->model.shard1_pa, (sb->model.shard1_size + 4095ULL) >> 12, 0ULL);
  }

  if (sb->gpu.mcfg_base) pt_map_identity(sb->gpu.mcfg_base, 4096ULL, PT_UC_BITS);
  if (sb->gpu.ecam_addr) pt_map_identity(sb->gpu.ecam_addr & ~0xFFFULL, 1ULL, PT_UC_BITS);
  if (sb->gpu.bar0 && sb->gpu.bar0_size) pt_map_identity(sb->gpu.bar0, (sb->gpu.bar0_size + 4095ULL) >> 12, PT_UC_BITS);
  if (sb->gpu.bar1 && sb->gpu.bar1_size) pt_map_identity(sb->gpu.bar1, (sb->gpu.bar1_size + 4095ULL) >> 12, PT_UC_BITS);
  if (sb->gpu.bar3 && sb->gpu.bar3_size) pt_map_identity(sb->gpu.bar3, (sb->gpu.bar3_size + 4095ULL) >> 12, PT_UC_BITS);

  install_pat_and_cr3(g_pt_root);
  zero_bytes_fast((void *)(uintptr_t)sb->dma_pa, HW_DMA_ARENA_BYTES);
  zero_bytes_fast((void *)(uintptr_t)sb->launch_pa, HW_LAUNCH_BYTES);

  /* Step 1: Cold-boot physical RTX 4080 via freestanding Coax GSP RM driver! */
  uint64_t gpu_info[16];
  zero_bytes_fast(gpu_info, sizeof(gpu_info));
  uint32_t bdf = (sb->gpu.bus << 8) | (sb->gpu.dev << 3) | sb->gpu.fn;
  uint32_t brc = oa_hw_gpu_boot(
      read_cr3(),
      rdmsr(0x277U),
      sb->gpu.pcie_funcs,
      sb->gpu.domain,
      bdf,
      sb->gpu.vendor_device,
      sb->gpu.ecam_addr,
      sb->gpu.bar0,
      sb->gpu.bar1,
      sb->gpu.bar3,
      (coax_rv_u8){(const uint8_t *)(uintptr_t)sb->gsp_blob.pa, (int64_t)sb->gsp_blob.size},
      (coax_rv_u8){(const uint8_t *)(uintptr_t)sb->booter_blob.pa, (int64_t)sb->booter_blob.size},
      sb->fw_img_pa,
      (coax_v_u8){(uint8_t *)(uintptr_t)sb->fw_img_pa, (int64_t)HW_FW_IMG_BYTES},
      (coax_v_u64){(uint64_t *)(uintptr_t)sb->fw_frames_pa, (int64_t)HW_FW_FRAMES_COUNT},
      sb->dma_pa,
      (coax_v_u8){(uint8_t *)(uintptr_t)sb->dma_pa, (int64_t)HW_DMA_ARENA_BYTES},
      (coax_v_u64){gpu_info, 16});
  if (brc != 0) {
    com1_str("M3_QWEN4_SILICON_FAIL gpu_boot_rc=");
    com1_dec64(brc);
    com1_str("\r\n");
    halt_or_poweroff();
  }

  /* Step 2: Initialize full 40-layer Qwen4-35B-A3B silicon engine on physical RTX 4080! */
  Q4SiliconInit si;
  zero_bytes_fast(&si, sizeof(si));
  for (int i = 0; i < 16; i++) si.gpu_info[i] = gpu_info[i];
  si.dma_pa = sb->dma_pa;
  si.dma = (uint8_t *)(uintptr_t)sb->dma_pa;
  si.launch_pa = sb->launch_pa;
  si.launch_size = HW_LAUNCH_BYTES;
  si.shard0_pa = sb->model.shard0_pa;
  si.shard0_size = sb->model.shard0_size;
  si.shard1_pa = sb->model.shard1_pa;
  si.shard1_size = sb->model.shard1_size;
  si.work_pa = sb->work_pa;
  si.work_size = HW_WORK_BYTES;
  si.cgp_ptr = (const uint8_t *)(uintptr_t)sb->model.cgp_pa;
  si.cgp_size = sb->model.cgp_size;
  si.tsc_per_ms = sb->tsc_per_ms;

  Q4SiliconCtx *ctx = (Q4SiliconCtx *)(uintptr_t)sb->ctx_pa;
  int irc = q4_silicon_init(ctx, &si);
  if (irc != 0) {
    com1_str("M3_QWEN4_SILICON_FAIL init_rc=");
    com1_dec32(irc);
    com1_str("\r\n");
    halt_or_poweroff();
  }

  /* Step 3: Deterministic full 40-layer Qwen4-35B-A3B inference on physical RTX 4080! */
  static const char k_prompt[] = "The capital of France is";
  int32_t prompt_toks[128];
  int n_prompt = q4_silicon_tokenize(ctx, k_prompt, sizeof(k_prompt) - 1, 0, prompt_toks, 128);
  com1_str("QWEN4_SILICON_PROMPT_TOKENS: [");
  for (int i = 0; i < n_prompt; i++) {
    if (i > 0) com1_str(", ");
    com1_dec32(prompt_toks[i]);
  }
  com1_str("]\r\n");
  if (n_prompt <= 0) {
    com1_str("M3_QWEN4_SILICON_FAIL tokenize=0\r\n");
    halt_or_poweroff();
  }

  uint64_t t_pre0 = oa_rdtsc();
  if (q4_silicon_prefill(ctx, prompt_toks, n_prompt, 1) != 0) {
    com1_str("M3_QWEN4_SILICON_FAIL prefill\r\n");
    halt_or_poweroff();
  }
  uint64_t t_pre1 = oa_rdtsc();

  int32_t top_ids[3] = { -1, -1, -1 };
  uint32_t top_hex[3] = { 0, 0, 0 };
  if (q4_silicon_top3_logits(ctx, top_ids, top_hex) != 0) {
    com1_str("M3_QWEN4_SILICON_FAIL top3_logits\r\n");
    halt_or_poweroff();
  }
  com1_str("QWEN4_SILICON_LOGITS_STEP0: top0=(");
  com1_dec32(top_ids[0]); com1_putc(','); com1_hex32(top_hex[0]);
  com1_str(") top1=(");
  com1_dec32(top_ids[1]); com1_putc(','); com1_hex32(top_hex[1]);
  com1_str(") top2=(");
  com1_dec32(top_ids[2]); com1_putc(','); com1_hex32(top_hex[2]);
  com1_str(")\r\n");

  int32_t arg0 = q4_silicon_argmax(ctx);
  if (arg0 != top_ids[0]) {
    com1_str("M3_QWEN4_SILICON_FAIL argmax_mismatch arg0=");
    com1_dec32(arg0); com1_str(" top0="); com1_dec32(top_ids[0]); com1_str("\r\n");
    halt_or_poweroff();
  }

  /* Greedy decode 24 tokens on physical RTX 4080 */
  const int GEN_N = 24;
  int32_t gen_toks[32];
  gen_toks[0] = arg0;
  int n_gen = 1;
  uint64_t t_dec0 = oa_rdtsc();
  for (int step = 1; step < GEN_N; step++) {
    int32_t prev = gen_toks[step - 1];
    if (prev == ctx->tok.eos_id) break;
    if (q4_silicon_step(ctx, prev, 1) != 0) {
      com1_str("M3_QWEN4_SILICON_FAIL step=");
      com1_dec32(step);
      com1_str("\r\n");
      halt_or_poweroff();
    }
    int32_t nxt = q4_silicon_argmax(ctx);
    if (nxt < 0) {
      com1_str("M3_QWEN4_SILICON_FAIL argmax_step=");
      com1_dec32(step);
      com1_str("\r\n");
      halt_or_poweroff();
    }
    gen_toks[n_gen++] = nxt;
  }
  uint64_t t_dec1 = oa_rdtsc();

  com1_str("QWEN4_SILICON_GEN_TOKENS: [");
  for (int i = 0; i < n_gen; i++) {
    if (i > 0) com1_str(", ");
    com1_dec32(gen_toks[i]);
  }
  com1_str("]\r\n");

  com1_str("QWEN4_SILICON_TEXT: \"");
  char tbuf[128];
  for (int i = 0; i < n_gen; i++) {
    int dl = q4_silicon_decode_token(ctx, gen_toks[i], tbuf, (int)sizeof(tbuf));
    if (dl > 0) com1_json_escaped(tbuf, (size_t)dl);
  }
  com1_str("\"\r\n");

  uint64_t tpm = (sb->tsc_per_ms > 0) ? sb->tsc_per_ms : 3000000ULL;
  uint64_t pre_ms = (t_pre1 > t_pre0) ? ((t_pre1 - t_pre0) / tpm) : 1ULL;
  if (pre_ms == 0) pre_ms = 1;
  uint64_t dec_steps = (n_gen > 1) ? (uint64_t)(n_gen - 1) : 1ULL;
  uint64_t dec_ms = (t_dec1 > t_dec0) ? ((t_dec1 - t_dec0) / tpm) : 1ULL;
  if (dec_ms == 0) dec_ms = 1;

  uint32_t temp_c = 0, pstate = 8;
  uint64_t vram_used_mb = 0, vram_total_mb = 0;
  q4_silicon_telemetry(ctx, &temp_c, &pstate, &vram_used_mb, &vram_total_mb);

  com1_str("QWEN4_SILICON_BENCH: prefill_toks="); com1_dec64((uint64_t)n_prompt);
  com1_str(" prefill_ms="); com1_dec64(pre_ms);
  com1_str(" prefill_tps="); com1_fixed_x100((uint64_t)n_prompt * 1000ULL, pre_ms);
  com1_str(" decode_toks="); com1_dec64(dec_steps);
  com1_str(" decode_ms="); com1_dec64(dec_ms);
  com1_str(" decode_tps="); com1_fixed_x100(dec_steps * 1000ULL, dec_ms);
  com1_str(" cache_hits="); com1_dec64(ctx->cache_hits);
  com1_str(" cache_misses="); com1_dec64(ctx->cache_misses);
  com1_str(" kernels="); com1_dec64(ctx->kernels_launched);
  com1_str(" temp_c="); com1_dec64(temp_c);
  com1_str(" pstate=P"); com1_dec64(pstate);
  com1_str(" vram_used_mb="); com1_dec64(vram_used_mb);
  com1_str(" vram_total_mb="); com1_dec64(vram_total_mb);
  com1_str("\r\n");

  com1_str("M3_QWEN4_SILICON_PASS\r\n");
  halt_or_poweroff();
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
  com1_init();
  com1_str("EFI_M3_ENTRY: COM1 online\r\n");

  EFI_BOOT_SERVICES *bs = SystemTable->BootServices;
  if (bs->SetWatchdogTimer) {
    bs->SetWatchdogTimer(0, 0, 0, NULL);
  }

  /* Discover whole-disk EFI_BLOCK_IO_PROTOCOL handles */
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
    if (bs->FreePool) bs->FreePool(handles);
  }

  /* Discover PCIe ECAM + physical NVIDIA GA10x/AD10x GPU */
  zero_bytes_fast(&g_sboot, sizeof(g_sboot));
  discover_pcie_and_gpu(SystemTable, &g_sboot.gpu);

  bool silicon_mode = false;
  if (g_sboot.gpu.found) {
    probe_pci_bar_sizes(bs, &g_sboot.gpu);
    com1_str("EFI_M3_GPU: detected 10de:");
    com1_hex64((uint64_t)(g_sboot.gpu.vendor_device >> 16));
    com1_str(" bar0="); com1_hex64(g_sboot.gpu.bar0);
    com1_str(" bar1="); com1_hex64(g_sboot.gpu.bar1);
    com1_str(" bar1_sz="); com1_hex64(g_sboot.gpu.bar1_size);
    com1_str("\r\n");

    /* Calibrate RDTSC ticks/ms via UEFI Stall(10ms) x 5 */
    if (bs->Stall) {
      uint64_t t0 = oa_rdtsc();
      for (int i = 0; i < 5; i++) (void)bs->Stall(10000ULL);
      uint64_t t1 = oa_rdtsc();
      g_sboot.tsc_per_ms = (t1 > t0) ? ((t1 - t0) / 50ULL) : 3000000ULL;
    } else {
      g_sboot.tsc_per_ms = 3000000ULL;
    }

    EFI_FILE_PROTOCOL *vol = find_payload_volume(ImageHandle, bs, PATH_GSP_DAT);
    if (!vol ||
        !load_file_from_vol(bs, vol, PATH_GSP_DAT, &g_sboot.gsp_blob) ||
        !load_file_from_vol(bs, vol, PATH_BOOTER_BIN, &g_sboot.booter_blob)) {
      com1_str("EFI_M3_ERR: failed to load \\GSP.DAT or \\BOOTER.BIN from ESP\r\n");
      halt_or_poweroff();
    }
    vol->Close(vol);

    if (!locate_and_stream_oamd(bs, &g_sboot.model)) {
      com1_str("EFI_M3_ERR: failed to locate/stream GPT COAX-MODEL-DATA OAMD0001\r\n");
      halt_or_poweroff();
    }

    if (bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_FW_IMG_BYTES >> 12, &g_sboot.fw_img_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (HW_FW_FRAMES_COUNT * 8ULL + 4095ULL) >> 12, &g_sboot.fw_frames_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_DMA_ARENA_BYTES >> 12, &g_sboot.dma_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_PT_POOL_BYTES >> 12, &g_sboot.pt_pool_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_LAUNCH_BYTES >> 12, &g_sboot.launch_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, HW_WORK_BYTES >> 12, &g_sboot.work_pa) != 0 ||
        bs->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, (sizeof(Q4SiliconCtx) + 4095ULL) >> 12, &g_sboot.ctx_pa) != 0) {
      com1_str("EFI_M3_ERR: AllocatePages for GPU/runtime arenas failed\r\n");
      halt_or_poweroff();
    }
    silicon_mode = true;
  } else {
    /* Non-VFIO Rehearsal Phase 1: stream rehearsal GPT COAX-MODEL-DATA via Coax */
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
  }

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
      g_sboot.final_map_size = map_size;
      g_sboot.final_desc_size = desc_size;
      exited = true;
      break;
    }
  }
  if (!exited) {
    com1_str("EFI_M3_ENTRY: ExitBootServices FAILED\r\n");
    halt_or_poweroff();
  }

  install_gdt_and_idt();
  enable_sse_fxsr();

  if (silicon_mode) {
    m3_switch_stack_and_call(run_silicon_main_on_private_stack,
                             (uint64_t)(uintptr_t)(g_ring0_stack + sizeof(g_ring0_stack)));
  }

  /* Non-VFIO Rehearsal Phase 2: identical zero-regression M3 rehearsal path. */
  uint64_t cr3 = read_cr3();
  uint64_t ia32_pat = rdmsr(0x277U);
  (void)oa_m3_rehearsal_run(
      cr3,
      ia32_pat,
      g_sboot.gpu.pcie_funcs,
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
