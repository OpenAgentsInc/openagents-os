/* Firm reason: 6 (freestanding zero-libc PCI DMA ring boundary header for e1000 8086:100e and virtio-net 1af4:1000/1041) */
#ifndef OA_NIC_BOUNDARY_H
#define OA_NIC_BOUNDARY_H

#include <stdint.h>

#define OA_NIC_KIND_NONE          0U
#define OA_NIC_KIND_E1000         1U
#define OA_NIC_KIND_VIRTIO_LEGACY 2U
#define OA_NIC_KIND_VIRTIO_MODERN 3U
#define OA_NIC_KIND_RTL8125       4U

/* Calibrate RDTSC ticks/ms before ExitBootServices (using UEFI BootServices->Stall). */
void oa_time_calibrate(uint64_t ticks_per_ms, uint64_t start_tsc);

/* Monotonic milliseconds since boot (freestanding RDTSC). */
uint32_t oa_now_ms(void);

/* CPU spin-wait relax hint. */
void oa_cpu_relax(void);

/* Probe PCIe ECAM + legacy PCI config space for e1000 or virtio-net, init RX/TX DMA rings, write 6-byte MAC. */
uint32_t nic_hw_init(uint64_t ecam_base, uint8_t out_mac[6]);

/* Poll NIC RX ring for one Ethernet frame; returns byte length (>0) or 0 if empty. */
uint32_t nic_hw_rx_poll(uint8_t *dst, uint32_t cap);

/* Transmit one raw Ethernet frame over NIC TX ring; returns 1 on success, 0 on error. */
uint32_t nic_hw_tx_send(const uint8_t *frame, uint32_t len);

#endif
