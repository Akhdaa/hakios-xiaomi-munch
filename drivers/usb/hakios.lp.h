/* Ported via xiongnemo/hakios-alioth 4a893b6 and ff55025. */
/*
 * hakios.lp.h: libpayload's environment on XNU, for its USB host stack (hakios.lp.*.c, coreboot's libpayload,
 * BSD-3). POCO F4 port, 2026-12-01 (otg=3).
 *
 * What libpayload takes for granted and this kernel gives differently:
 *   - memory: malloc/calloc/free on kalloc_data (with the size kept in front, since free() is not told it), and
 *     dma_memalign() from one pool of physically contiguous memory below 4 GB that the controller reads and writes:
 *     mapped uncached here (write-combining), so neither side needs a cache operation. libpayload writes 32-bit
 *     pointers into its rings (ptr_high = 0), hence the 4 GB. The USB controller's SMMU stream is left untranslated
 *     by the firmware (hakios.usb.c), so the controller is given physical addresses.
 *   - virt_to_phys/phys_to_virt: of the pool only; any other address is taken to be one already mapped (the
 *     controller's registers: hakios.usbhost.c hands xhci_init() their virtual address).
 *   - udelay/mdelay: the kernel's delay(); this stack runs in a thread of its own, never with interrupts off
 *     (but for the run's end, which does not use it).
 *   - CONFIG(): no PCI, no x86 or MediaTek quirks; hubs, USB mass storage and HID (ours: hakios.usbhid.c).
 *   - usb_debug(): to the console with boot-arg otg_debug=1, else nothing.
 */
#ifndef HAKIOS_LP_H
#define HAKIOS_LP_H

#include "hakios.lp.names.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/param.h>          /* (MIN, MAX) */
#include <libkern/libkern.h>
#include <kern/clock.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef uint32_t pcidev_t;      /* (no PCI here: always 0) */

#ifndef __packed
#define __packed __attribute__((__packed__))
#endif
#ifndef __printf
#define __printf(a, b) __attribute__((__format__(__printf__, a, b)))
#endif
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#ifndef PRIx8
#define PRIx8 "x"
#define PRIx16 "x"
#define PRIx32 "x"
#define PRIu32 "u"
#define PRId32 "d"
#define PRIx64 "llx"
#define PRIxPTR "lx"
#endif

/* CONFIG(OPTION) as libpayload's kconfig has it, for this port */
#define CONFIG(option) (CONFIG_##option)
#define CONFIG_LP_USB_PCI               0
#define CONFIG_LP_ARCH_X86              0
#define CONFIG_LP_USB_XHCI_MTK_QUIRK    0
#define CONFIG_LP_USB_MSC               1
#define CONFIG_LP_USB_HUB               1
#define CONFIG_LP_USB_HID               1
#define CONFIG_LP_MASK_MaxSlotsEn       0xff

/* memory */
void *lp_malloc(size_t size);
void *lp_calloc(size_t count, size_t size);
void lp_free(void *pointer);
void *lp_dma_memalign(size_t align, size_t size);
int lp_dma_coherent(const void *pointer);
uintptr_t lp_virt_to_phys(const volatile void *pointer);
void *lp_phys_to_virt(uintptr_t address);
#define malloc(size)                    lp_malloc(size)
#define calloc(count, size)             lp_calloc(count, size)
#define xzalloc(size)                   lp_calloc(1, size)
#define free(pointer)                   lp_free((void *)(pointer))
#define memalign(align, size)           lp_dma_memalign(align, size)
#define dma_memalign(align, size)       lp_dma_memalign(align, size)
#define dma_coherent(pointer)           lp_dma_coherent(pointer)
#define dma_initialized()               1
#define virt_to_phys(pointer)           lp_virt_to_phys(pointer)
#define phys_to_virt(address)           lp_phys_to_virt((uintptr_t)(address))

/* time */
extern void delay(int usec);
#define udelay(us)                      delay((int)(us))
#define mdelay(ms)                      delay((int)(ms) * 1000)

/* order: the rings are uncached memory the controller reads; a store has to be there before the doorbell's */
#define wmb()                           __asm__ volatile ("dsb st" ::: "memory")
#define mb()                            __asm__ volatile ("dsb sy" ::: "memory")
static inline u32
read32(const volatile void *address)
{
	return *(const volatile u32 *)address;
}

/* messages */
extern unsigned lp_debugging;
void lp_say(const char *format, ...) __printf(1, 2);
#define usb_debug(...)                  do { if (lp_debugging) lp_say(__VA_ARGS__); } while (0)
#define fatal(...)                      lp_say("usbhost: FATAL in libpayload's code: " __VA_ARGS__)

#define div_round_up(n, d)              (((n) + (d) - 1) / (d))

/* the controller drivers this port has (libpayload's xhci.h) */
struct usbdev_hc;
struct usbdev;
struct usbdev_hc *xhci_init(unsigned long physical_bar);
void xhci_rh_init(struct usbdev *dev);

#endif
