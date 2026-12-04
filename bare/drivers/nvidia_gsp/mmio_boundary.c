/* Firm reason: 6 (narrow freestanding #boundary C implementation for x86_64 volatile MMIO, DMA, ECAM, fences, pause, and RDTSC; zero libc) */
#include "mmio_boundary.h"
#include <stddef.h>

uint32_t oa_mmio_rd32(uint64_t addr) {
  if (!addr) return 0;
  return *(volatile uint32_t *)(uintptr_t)addr;
}

void oa_mmio_wr32(uint64_t addr, uint32_t val) {
  if (!addr) return;
  *(volatile uint32_t *)(uintptr_t)addr = val;
}

uint64_t oa_mmio_rd64(uint64_t addr) {
  if (!addr) return 0;
  return *(volatile uint64_t *)(uintptr_t)addr;
}

void oa_mmio_wr64(uint64_t addr, uint64_t val) {
  if (!addr) return;
  *(volatile uint64_t *)(uintptr_t)addr = val;
}

uint32_t oa_dma_rd32(uint64_t phys_addr) {
  if (!phys_addr) return 0;
  return *(volatile uint32_t *)(uintptr_t)phys_addr;
}

void oa_dma_wr32(uint64_t phys_addr, uint32_t val) {
  if (!phys_addr) return;
  *(volatile uint32_t *)(uintptr_t)phys_addr = val;
}

uint64_t oa_dma_rd64(uint64_t phys_addr) {
  if (!phys_addr) return 0;
  return *(volatile uint64_t *)(uintptr_t)phys_addr;
}

void oa_dma_wr64(uint64_t phys_addr, uint64_t val) {
  if (!phys_addr) return;
  *(volatile uint64_t *)(uintptr_t)phys_addr = val;
}

uint32_t oa_pci_ecam_rd32(uint64_t ecam_base, uint32_t offset) {
  if (!ecam_base || (offset & 3U) != 0 || offset >= 4096U) return 0xFFFFFFFFU;
  return *(volatile uint32_t *)(uintptr_t)(ecam_base + (uint64_t)offset);
}

void oa_pci_ecam_wr16(uint64_t ecam_base, uint32_t offset, uint16_t val) {
  if (!ecam_base || (offset & 1U) != 0 || offset >= 4096U) return;
  *(volatile uint16_t *)(uintptr_t)(ecam_base + (uint64_t)offset) = val;
}

void oa_fence_mfence(void) {
#if defined(__x86_64__) || defined(_M_X64)
  __asm__ volatile("mfence" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

void oa_fence_sfence(void) {
#if defined(__x86_64__) || defined(_M_X64)
  __asm__ volatile("sfence" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

void oa_fence_lfence(void) {
#if defined(__x86_64__) || defined(_M_X64)
  __asm__ volatile("lfence" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

void oa_cpu_pause(void) {
#if defined(__x86_64__) || defined(_M_X64)
  __asm__ volatile("pause" ::: "memory");
#endif
}

uint64_t oa_rdtsc(void) {
#if defined(__x86_64__) || defined(_M_X64)
  uint32_t lo = 0, hi = 0;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
#else
  static uint64_t mono = 1;
  return mono++;
#endif
}
