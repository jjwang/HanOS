/**-----------------------------------------------------------------------------

 @file    pit.c
 @brief   Implementation of PIT related functions
 @details
 @verbatim

   This PIT wait function should be rewritten based on IRQ mechanism, then it
   can be used in different processes at the same time.

   The PIT wait should only be used in system initialization stage. It will not
   be re-written after re-considering it's usage.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <stdbool.h>

#include <arch/x64/pit.h>
#include <arch/x64/cpu.h>
#include <arch/x64/idt.h>
#include <arch/x64/hpet.h>
#include <arch/x64/cmos.h>
#include <arch/x64/isr_base.h>
#include <ipc/irq.h>
#include <device/usb/xhci.h>
#include <lib/spinlock.h>
#include <lib/klog.h>

#define PIT_FREQ_HZ     1000

static volatile uint64_t pit_ticks = 0;

static void pit_callback()
{
    pit_ticks++;

    /* The PS/2 keyboard and mouse are drained by the userspace input server
     * polling port 0x60 (ps2_drain), the same path the touchpad already uses
     * reliably. Delivering keyboard scancodes from this ISR through the IRQ
     * notify endpoint dropped keys under load, so the ISR only keeps the tick
     * and wakes the USB HID drain thread here. */

    /* Service the USB HID drain thread. A timed sched_sleep wakeup proved
     * unreliable under load; sched_wake_key wakes the owner explicitly. 250 Hz
     * is plenty for a pointer. */
    if ((pit_ticks & 1) == 0)
        usb_hid_tick();
    if ((pit_ticks & 3) == 0)
        usb_ch340_tick();
    if ((pit_ticks % 500) == 0)
        usb_hotplug_tick();
}

uint64_t pit_get_ticks(void)
{
    return pit_ticks;
}

/* Enable keyboard scanning from the kernel before the input server starts
 * polling port 0x60. The 0xAE/0xF4 command sequence and its 0xFA ACK must be
 * drained by a single owner; a userspace command would race with the input
 * server's own poll and leave the ACK in the stream as a bogus scancode. */
static void kbd_enable(void)
{
    /* Enable the keyboard port, then discard any byte the firmware left. */
    port_outb(0x64, 0xAE);
    for (int i = 0; i < 16; i++) {
        if (!(port_inb(0x64) & 0x01))
            break;
        (void) port_inb(0x60);
    }

    /* 0xF4 = enable scanning. Wait for the input buffer before writing. */
    for (int t = 0; t < 100000 && (port_inb(0x64) & 0x02); t++)
        ;
    port_outb(0x60, 0xF4);

    /* Drain the 0xFA acknowledge. */
    for (int t = 0; t < 100000; t++) {
        uint8_t s = port_inb(0x64);

        if (s & 0x01) {
            if (port_inb(0x60) == 0xFA)
                break;
        }
    }
}

void pit_init(void)
{
    klogi("PIT: Set frequency to %dHz\n", PIT_FREQ_HZ);

    kbd_enable();

    uint16_t x = 1193182 / PIT_FREQ_HZ;
    if ((1193182 % PIT_FREQ_HZ) > (PIT_FREQ_HZ / 2))
        x++;

    port_outb(0x43, 0x36);
    port_io_wait();
    port_outb(0x40, (uint8_t) (x & 0x00ff));
    port_io_wait();
    port_outb(0x40, (uint8_t) ((x & 0xff00) >> 8));
    port_io_wait();

    exc_register_handler(IRQ0, pit_callback);

    pit_ticks = 0;

    irq_clear_mask(0);
}

void pit_wait(uint64_t ms)
{
    uint64_t start = pit_ticks;
    uint64_t deadline = hpet_get_nanos() + ms * 1000000ULL;

    /* Wait on the PIT tick, but fall back to the HPET main counter. If a PIT
     * interrupt is ever lost (for example, an IRQ0 ISR that failed to send
     * EOI) pit_ticks would stop advancing and a pure tick wait would hang
     * forever. The HPET keeps counting from MMIO regardless of interrupts. */
    while ((pit_ticks - start) < ms) {
        if (hpet_get_nanos() >= deadline)
            break;
        asm volatile ("nop;");
    }
}
