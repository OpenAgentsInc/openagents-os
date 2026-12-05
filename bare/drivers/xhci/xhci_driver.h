/* Firm reason: 6 (freestanding zero-libc PCIe USB xHCI 1.1+ host controller & HID boot keyboard/mouse driver header) */
#ifndef OA_XHCI_DRIVER_H
#define OA_XHCI_DRIVER_H

#include <stdint.h>

#define OA_XHCI_EVT_NONE  0U
#define OA_XHCI_EVT_KBD   1U
#define OA_XHCI_EVT_MOUSE 2U

typedef struct {
  uint32_t ready;
  uint32_t pci_bdf;
  uint32_t vendor_device;
  uint64_t mmio_base;
  uint32_t max_slots;
  uint32_t max_ports;
  uint32_t kbd_slot;
  uint32_t mouse_slot;
  uint32_t hid_devices;
} XhciInfo;

typedef struct {
  uint32_t kind;      /* OA_XHCI_EVT_KBD or OA_XHCI_EVT_MOUSE */
  uint32_t slot_id;
  uint8_t  report[8]; /* Raw 8-byte boot keyboard or 3..4-byte boot mouse report */
} XhciRawEvent;

/* Discover PCIe xHCI (0x0C/0x03/0x30), perform USBLEGSUP BIOS handoff, reset controller,
 * set up DCBAAP/CmdRing/EventRing, enumerate connected USB HID boot keyboards & mice,
 * and arm Interrupt IN TRBs for post-ExitBootServices polling. Returns 1 if ready, 0 otherwise. */
uint32_t xhci_hw_init(uint64_t ecam_base, XhciInfo *out_info);

/* Poll xHCI Event Ring non-blockingly for the next raw USB HID report (keyboard or mouse).
 * Automatically re-arms Interrupt IN TRBs on completion. Returns OA_XHCI_EVT_* (0 if none). */
uint32_t xhci_hw_poll_event(XhciRawEvent *out_evt);

#endif /* OA_XHCI_DRIVER_H */
