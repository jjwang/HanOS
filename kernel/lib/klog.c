/**-----------------------------------------------------------------------------

 @file    klog.c
 @brief   Implementation of kernel log related functions
 @details
 @verbatim

  This file provides the implementation of the kernel-level log system for the
  HanOS kernel. It supports logging messages at various levels (verbose, debug,
  info, warn, error), handling log buffers, and displaying log output on the 
  terminal.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <kconfig.h>

#include <lib/klog.h>
#include <lib/time.h>
#include <arch/x64/hpet.h>
#include <arch/x64/cmos.h>
#include <arch/x64/smp.h>
#include <arch/x64/serial.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <srv/console_srv.h>
#include <string.h>
#include <printf.h>

static klog_info_t klog_info = { 0 };

spinlock_t klog_info_lock;

/* Mirror kprintf() output (the kernel console and userspace writes such as the
 * shell) to the serial port. The framebuffer console is not part of the serial
 * log, so without this a shell that runs after boot leaves no trace there. */
#define KPRINTF_SERIAL_MIRROR   true

static void klog_putch(klog_info_t * k, uint8_t i)
{
    k->buff[k->end] = i;
    k->end++;
    if (k->end >= KLOG_BUFFER_SIZE)
        k->end = 0;
    if (k->end == k->start)
        k->start++;
    if (k->start >= KLOG_BUFFER_SIZE)
        k->start = 0;
}

static void klog_puts_buf(klog_info_t * k, const char *s)
{
    for (; *s != '\0'; s++)
        klog_putch(k, (uint8_t) *s);
}

/* Serial monitors usually do not interpret ANSI escapes, so drop them from
 * the serial stream and emit plain text instead. The caller keeps the state
 * across a line so a sequence split over characters is still removed. */
static bool serial_keep(uint8_t c, int32_t *state)
{
    switch (*state) {
    case 0:
        if (c == 0x1B) {
            *state = 1;
            return false;
        }
        return true;
    case 1:
        *state = (c == '[') ? 2 : 0;
        return false;
    default:
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
            *state = 0;
        return false;
    }
}

void klog_vprintf_wrapper(klog_info_t * k, const char *s, ...)
{
    char buf[512];
    va_list args;
    va_start(args, s);
    vsnprintf(buf, sizeof(buf), s, args);  // flawfinder: ignore
    va_end(args);
    klog_puts_buf(k, buf);
}

void klog_init()
{
    spinlock_acquire(&klog_info_lock);

    klog_info.start = 0;
    klog_info.end = 0;

    spinlock_release(&klog_info_lock);
}

void klog_vprintf(klog_level_t level, const char *s, ...)
{
    klog_info_t logout;         /* Fake output to speed up */
    logout.start = 0;
    logout.end = 0;

#if !ENABLE_KLOG_DEBUG
    if (level <= KLOG_LEVEL_DEBUG)
        return;
#else
    if (level <= KLOG_LEVEL_VERBOSE)
        return;
#endif

    if (level < KLOG_LEVEL_UNK) {
        uint64_t now_sec = hpet_get_nanos() / 1000000000;
        uint64_t now_ms = (hpet_get_nanos() / 1000000) % 1000;

        time_t boot_time = cmos_boot_time();
        time_t now_time = now_sec + boot_time;

        tm_t now_tm = { 0 };
        localtime(&now_time, &now_tm);

        if (boot_time == 0) {
            cmos_rtc_t rt = cmos_read_rtc();
            now_tm.year = rt.year - 1900;
            now_tm.mon = rt.month - 1;
            now_tm.mday = rt.day;
            now_tm.hour = rt.hours;
            now_tm.min = rt.minutes;
            now_tm.sec = rt.seconds;
        }

        uint16_t cpu_id = smp_get_current_cpu_id();
        klog_vprintf_wrapper(&logout,
                             "%04d-%02d-%02d %02d:%02d:%02d %03d %02d ",
                             1900 + now_tm.year, now_tm.mon + 1,
                             now_tm.mday, now_tm.hour, now_tm.min,
                             now_tm.sec, now_ms, cpu_id);
    }

    switch (level) {
    case KLOG_LEVEL_VERBOSE:
        klog_puts_buf(&logout, "\e[34m[VERB] \e[0m ");
        break;
    case KLOG_LEVEL_DEBUG:
        klog_puts_buf(&logout, "\e[34m[DEBUG]\e[0m ");
        break;
    case KLOG_LEVEL_INFO:
        klog_puts_buf(&logout, "\e[32m[INFO] \e[0m ");
        break;
    case KLOG_LEVEL_WARN:
        klog_puts_buf(&logout, "\e[33m[WARN] \e[0m ");
        break;
    case KLOG_LEVEL_ERROR:
        klog_puts_buf(&logout, "\e[31m[ERROR]\e[0m ");
        break;
    case KLOG_LEVEL_UNK:
        break;
    }

    char buf[512];
    va_list args;
    va_start(args, s);
    vsnprintf(buf, sizeof(buf), s, args);  // flawfinder: ignore
    va_end(args);
    klog_puts_buf(&logout, buf);

    spinlock_acquire(&klog_info_lock);

    int32_t esc_state = 0;

    for (uint64_t i = logout.start; i < logout.end;) {
        klog_info.buff[klog_info.end] = logout.buff[i];
        klog_info.end++;

        if (klog_info.end >= KLOG_BUFFER_SIZE)
            klog_info.end = 0;
        if (klog_info.end == klog_info.start)
            klog_info.start++;
        if (klog_info.start >= KLOG_BUFFER_SIZE)
            klog_info.start = 0;

        if (serial_keep(logout.buff[i], &esc_state))
            serial_putc_queued(logout.buff[i]);

        i++;
        if (i >= KLOG_BUFFER_SIZE)
            i = 0;
    }

    spinlock_release(&klog_info_lock);
}

void kprintf(const char *s, ...)
{
    char buf[512];
    va_list args;
    va_start(args, s);
    vsnprintf(buf, sizeof(buf), s, args);  // flawfinder: ignore
    va_end(args);

#if KPRINTF_SERIAL_MIRROR
    {
        int32_t esc_state = 0;

        /* Serialise with klogi()'s serial output so the two streams do not
         * interleave character by character. */
        spinlock_acquire(&klog_info_lock);
        for (uint64_t i = 0; buf[i] != '\0'; i++)
            if (serial_keep((uint8_t) buf[i], &esc_state))
                serial_putc_queued(buf[i]);
        spinlock_release(&klog_info_lock);
    }
#endif

    console_write_buf(buf, strlen(buf));
}

/* Write raw bytes to the serial console under the log lock, so server output
 * and kernel log lines cannot interleave character by character. */
void klog_write_raw(const char *buf, uint64_t len)
{
    int32_t esc_state = 0;

    spinlock_acquire(&klog_info_lock);
    for (uint64_t i = 0; i < len; i++)
        if (serial_keep((uint8_t) buf[i], &esc_state))
            serial_putc_queued(buf[i]);
    spinlock_release(&klog_info_lock);
}

/* Copy the kernel log ring in order into dst, dropping ANSI escapes, and
 * return the byte count (at most max). */
uint64_t klog_read(char *dst, uint64_t max)
{
    uint64_t n = 0;
    int32_t esc_state = 0;

    spinlock_acquire(&klog_info_lock);
    for (uint64_t i = klog_info.start; i != klog_info.end && n < max;) {
        uint8_t c = klog_info.buff[i];

        if (serial_keep(c, &esc_state) && n < max)
            dst[n++] = (char) c;

        i++;
        if (i >= KLOG_BUFFER_SIZE)
            i = 0;
    }
    spinlock_release(&klog_info_lock);
    return n;
}
