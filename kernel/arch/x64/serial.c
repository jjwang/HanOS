/**-----------------------------------------------------------------------------

 @file    serial.c
 @brief   Implementation of serial port communication functions
 @details
 @verbatim

  This file contains the implementation of functions to initialize and use the
  serial port for communication in the HanOS kernel. It sets up the serial port
  with the specified baud rate and configuration, and provides functions to
  write individual characters and strings to the serial port. The initialization
  function ensures the serial port is properly configured before any data is
sent.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <arch/x64/cpu.h>
#include <arch/x64/serial.h>
#include <string.h>
#include <proc/process.h>
#include <proc/sched.h>

#define BAUD_RATE       115200

static bool serial_initialized = false;

extern void usb_serial_putc(char c);

void serial_init()
{
    port_outb(SERIAL_PORT + 3, 0x00);
    port_outb(SERIAL_PORT + 1, 0x00);   /* Disable all interrupts */
    port_outb(SERIAL_PORT + 3, 0x80);   /* Enable DLAB (set baud rate divisor) */

    uint16_t divisor = (uint16_t) (115200 / BAUD_RATE);
    port_outb(SERIAL_PORT + 0, divisor & 0xFF);          /* Divisor 3(lo byte) */
    port_outb(SERIAL_PORT + 1, (divisor >> 8) & 0xff);   /*          (hi byte) */

    port_outb(SERIAL_PORT + 1, 0x00);
    port_outb(SERIAL_PORT + 3, 0x03);   /* 8 bits, no parity, one stop bit */
    port_outb(SERIAL_PORT + 2, 0xC7);   /* Enable FIFO, clear them, with 14-byte
                                         * threshold
                                         */
    port_outb(SERIAL_PORT + 4, 0x0B);   /* IRQs enabled, RTS/DSR set */

    serial_initialized = true;
}

void serial_write(char a)
{
    if (!serial_initialized) {
        serial_init();
    }

    /* Do not block the caller on the transmit holding register. The kernel log
     * path runs under a spinlock; a host that stops draining the port would
     * otherwise stall that lock for as long as the backpressure lasts. Poll a
     * bounded number of times, then drop the byte. */
    for (uint32_t spin = 0; spin < 100; spin++) {
        if (port_inb(SERIAL_PORT + 5) & 0x20)
            break;
    }

    port_outb(SERIAL_PORT, a);
    usb_serial_putc(a);
}

void serial_puts(char *s)
{
    uint64_t len = strlen(s);
    for (uint64_t i = 0; i < len; i++) {
        serial_write(s[i]);
    }
}

#define SERIAL_TX_RING (128 * 1024)
static char tx_ring[SERIAL_TX_RING];
static volatile uint32_t tx_head, tx_tail;
volatile uint64_t serial_tx_pid;

bool serial_tx_pending(void)
{
    return tx_tail != tx_head;
}

void serial_putc_queued(char a)
{
    uint32_t next = (tx_head + 1u) % SERIAL_TX_RING;

    if (next == tx_tail)
        return;
    tx_ring[tx_head] = a;
    asm volatile ("":::"memory");
    tx_head = next;
}

static _Noreturn void serial_tx_thread(pid_t pid)
{
    (void) pid;

    for (;;) {
        uint32_t tail = tx_tail;

        if (tail == tx_head) {
            sched_sleep(1);
            continue;
        }
        serial_write(tx_ring[tail]);
        tail = (tail + 1u) % SERIAL_TX_RING;
        tx_tail = tail;
        asm volatile ("":::"memory");
    }
}

void serial_tx_start(void)
{
    process_t *t = sched_new("klogd", serial_tx_thread, false);

    if (t != NULL) {
        serial_tx_pid = t->pid;
        sched_add_on(t, 0);
    }
}
