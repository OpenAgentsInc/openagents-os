/* Firm reason: 6 (narrow freestanding #boundary C header for volatile MMIO/BAR/ECAM/DMA/fence/RDTSC hardware effects; zero libc) */
#ifndef OA_NVIDIA_GSP_MMIO_BOUNDARY_H
#define OA_NVIDIA_GSP_MMIO_BOUNDARY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Volatile BAR0/BAR1/BAR3 MMIO register reads and writes. */
uint32_t oa_mmio_rd32(uint64_t addr);
void oa_mmio_wr32(uint64_t addr, uint32_t val);
uint64_t oa_mmio_rd64(uint64_t addr);
void oa_mmio_wr64(uint64_t addr, uint64_t val);

/* Read/write coherent DMA physical addresses (identity-mapped in UEFI Ring 0). */
uint32_t oa_dma_rd32(uint64_t phys_addr);
void oa_dma_wr32(uint64_t phys_addr, uint32_t val);
uint64_t oa_dma_rd64(uint64_t phys_addr);
void oa_dma_wr64(uint64_t phys_addr, uint64_t val);

/* PCIe ECAM configuration space reads and command register enable. */
uint32_t oa_pci_ecam_rd32(uint64_t ecam_base, uint32_t offset);
void oa_pci_ecam_wr16(uint64_t ecam_base, uint32_t offset, uint16_t val);

/* CPU memory fences, spin-wait pause hint, and monotonic RDTSC timestamp. */
void oa_fence_mfence(void);
void oa_fence_sfence(void);
void oa_fence_lfence(void);
void oa_cpu_pause(void);
uint64_t oa_rdtsc(void);

#ifdef __cplusplus
}
#endif

#endif /* OA_NVIDIA_GSP_MMIO_BOUNDARY_H */
