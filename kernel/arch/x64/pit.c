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


    /* Drain the PS/2 keyboard every tick. IRQ1 can be missed for the first
     * byte (edge lost while interrupts were off at startup); the 8042 holds
     * only one byte, so the following break code would overwrite the make and
     * lose the key. This reliable 1 kHz drain reads the make in time and hands
     * it to the input server as an IRQ1 notification. Aux (mouse) bytes are
     * left for the input server. */
    for (;;) {
        uint8_t st = port_inb(0x64);

        if (!(st & 0x01) || (st & 0x20))
            break;
        irq_deliver_data(1, (uint64_t) port_inb(0x60));
    }

    /* Service the USB HID drain thread. A timed sched_sleep wakeup proved
     * unreliable under load; sched_wake_key wakes the owner explicitly. 250 Hz
     * is plenty for a pointer. */
    if ((pit_ticks & 1) == 0)
        usb_hid_tick();

}

uint64_t pit_get_ticks(void)
{
    return pit_ticks;
}

void pit_init(void)
{
    klogi("PIT: Set frequency to %dHz\n", PIT_FREQ_HZ);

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
    volatile uint64_t target_ticks = pit_ticks + ms;

    while (true) {
        if (pit_ticks >= target_ticks)
            break;
        asm volatile ("nop;");
    }
}
