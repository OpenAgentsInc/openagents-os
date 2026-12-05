/* Firm reason: 6 (freestanding zero-libc Native PCIe NVMe 1.4+ controller driver & crash-safe dual-slot A/B CRC32 persistent state store header) */
#ifndef OA_NVME_DRIVER_H
#define OA_NVME_DRIVER_H

#include <stdint.h>

#define NVME_STATE_MAGIC_LO   0x534F414FU /* "OAOS" */
#define NVME_STATE_MAGIC_HI   0x454D564EU /* "NVME" */
#define NVME_STATE_VERSION    1U
#define NVME_STATE_SLOT_A_LBA 64ULL
#define NVME_STATE_SLOT_B_LBA 80ULL

typedef struct {
  uint32_t ready;
  uint32_t pci_bdf;
  uint32_t vendor_device;
  uint64_t mmio_base;
  uint32_t version;
  uint32_t block_size;
  uint64_t nsze_lbas;
  uint32_t mqes;
  char     serial[24];
  char     model[44];
} NvmeInfo;

typedef struct __attribute__((packed)) {
  uint32_t magic_lo;
  uint32_t magic_hi;
  uint32_t version;
  uint32_t reserved0;
  uint64_t generation;
  uint32_t payload_len;
  uint32_t crc32;
} NvmePersistHdr;

typedef struct __attribute__((packed)) {
  uint32_t theme_len;
  uint8_t  theme[24];
  int32_t  app_counter;
  uint32_t boot_count;
  uint32_t web_ui_patched;
  uint32_t route_path_len;
  uint8_t  route_path[64];
  uint32_t route_body_len;
  uint8_t  route_body[256];
} NvmePersistPayload;

typedef struct {
  uint32_t valid;
  uint32_t active_slot; /* 0 = Slot A (LBA 64), 1 = Slot B (LBA 80) */
  uint64_t generation;
  uint32_t crc32;
  NvmePersistPayload payload;
} NvmePersistMeta;

/* Discover PCIe NVMe (0x01/0x08/0x02), reset/enable controller, Admin Identify Controller & NS 1,
 * create IO CQ1 & SQ1. Returns 1 if ready, 0 if no NVMe controller found or init failed. */
uint32_t nvme_hw_init(uint64_t ecam_base, NvmeInfo *out_info);

/* Raw block Read/Write/Flush on Namespace 1 (up to 4096 bytes per call). Returns 1 on success. */
uint32_t nvme_hw_read_4k(uint64_t lba, uint8_t dst[4096]);
uint32_t nvme_hw_write_4k(uint64_t lba, const uint8_t src[4096]);
uint32_t nvme_hw_flush(void);

/* Load highest valid CRC32-verified generation across dual slots A (LBA 64) and B (LBA 80).
 * Returns 1 if valid persisted state was found, 0 if media is empty/uninitialized. */
uint32_t nvme_state_load(NvmePersistMeta *out_meta);

/* Write next monotonic generation into the alternating A/B slot, NVMe Flush, and verify readback CRC32.
 * Returns 1 on verified commit, 0 on failure. */
uint32_t nvme_state_save(const NvmePersistPayload *payload, NvmePersistMeta *out_meta);

/* Standard IEEE 802.3 CRC32 helper (exact match with core/policy/bare-io-policy.coax). */
uint32_t nvme_crc32_ieee(const uint8_t *data, uint32_t len);

#endif /* OA_NVME_DRIVER_H */
