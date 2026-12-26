/**-----------------------------------------------------------------------------

 @file    timer.c
 @brief   Implementation of APIC timer related functions
 @details
 @verbatim

  The timer has 2 or 3 modes. The first 2 modes (periodic and one-shot)
  are supported by all local APICs. The third mode (TSC-Deadline mode) is
  an extension that is only supported on recent CPUs.

  Periodic Mode:
  - Generate IRQs at a fixed rate depending on the initial count.

  One-Shot Mode:
  - Decrement the current count (and generates a timer IRQ when the count
    reaches zero) in the same way as in periodic mode. However it doesn't
    reset the current count to the initial count when the current count
    reaches zero.

  TSC-Deadline mode:
  - Similar with one-shot mode but using CPU's time stamp counter instead
    to get higher precision.

 @endverbatim
   Ref: https://wiki.osdev.org/APIC_timer

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <arch/x64/timer.h>
#include <arch/x64/apic.h>
#include <arch/x64/idt.h>
#include <arch/x64/pit.h>
#include <arch/x64/smp.h>
#include <lib/klog.h>
#include <lib/time.h>

static uint64_t base_freq[CPU_MAX];
static uint8_t divisor[CPU_MAX];
static uint8_t vector[CPU_MAX];
static uint32_t timer_count[CPU_MAX];

static uint16_t timer_current_cpu(void)
{
    uint16_t id = smp_get_current_cpu_id();

    return id < CPU_MAX ? id : 0;
}

[[gnu::interrupt]]
void apic_timer_handler(void *v);

void apic_timer_stop(void)
{
    uint32_t val = apic_read_reg(APIC_REG_TIMER_LVT);
    apic_write_reg(APIC_REG_TIMER_LVT, val | APIC_TIMER_FLAG_MASKED);
}

void apic_timer_start(void)
{
    uint16_t id = timer_current_cpu();
    uint32_t val = apic_read_reg(APIC_REG_TIMER_LVT);

    apic_write_reg(APIC_REG_TIMER_LVT, val & ~(APIC_TIMER_FLAG_MASKED));

    /* Reload the initial count after the mask is cleared. Loading it while the
     * timer was masked leaves the periodic reload unarmed on some platforms,
     * so the timer would deliver a single interrupt and then stop.
     */
    apic_write_reg(APIC_REG_TIMER_ICR, timer_count[id]);
}

void apic_timer_set_handler(void (*h)(void *))
{
    idt_set_handler(vector[timer_current_cpu()], h);
}

void apic_timer_set_frequency(uint64_t freq)
{
    uint16_t id = timer_current_cpu();

    timer_count[id] = base_freq[id] / (freq * divisor[id]);
    apic_write_reg(APIC_REG_TIMER_ICR, timer_count[id]);
}

void apic_timer_set_period(time_t tv)
{
    uint64_t freq = 1000000000 / tv;
    klogv("APIC timer's frequency is %dHz.\n", freq);
    apic_timer_set_frequency(freq);
}

uint8_t apic_timer_get_vector(void)
{
    return vector[timer_current_cpu()];
}

void apic_timer_set_mode(apic_timer_mode_t mode)
{
    uint32_t val = apic_read_reg(APIC_REG_TIMER_LVT);

    if (mode == APIC_TIMER_MODE_PERIODIC)
        apic_write_reg(APIC_REG_TIMER_LVT, val | APIC_TIMER_FLAG_PERIODIC);
    else
        apic_write_reg(APIC_REG_TIMER_LVT,
                       val & ~(APIC_TIMER_FLAG_PERIODIC));
}

void apic_timer_enable(void)
{
    uint16_t id = timer_current_cpu();

    apic_write_reg(APIC_REG_TIMER_LVT, APIC_TIMER_FLAG_MASKED | vector[id]);
    apic_write_reg(APIC_REG_TIMER_ICR, UINT32_MAX);
    apic_write_reg(APIC_REG_TIMER_DCR, 0x1);
}

uint8_t apic_timer_init(uint64_t cpu_id)
{
    uint16_t id = cpu_id < CPU_MAX ? (uint16_t) cpu_id : 0;
    uint8_t v = idt_get_available_vector();

    vector[id] = v;

    /* The caller installs the real handler once its per-CPU state is ready.
     * The timer stays masked until apic_timer_start(), so the vector does not
     * need a handler while it is being calibrated. */
    apic_write_reg(APIC_REG_TIMER_LVT, APIC_TIMER_FLAG_MASKED | v);
    apic_write_reg(APIC_REG_TIMER_DCR, 0x1);
    divisor[id] = 4;

    apic_write_reg(APIC_REG_TIMER_ICR, UINT32_MAX);

    /* If we do not sleep enough time, the whole system will halt when
     * running in QEMU-KVM mode.
     */
    /* The calibration sleep is 100 ms, so scale the elapsed decrement
     * count by 10 to recover the per-second raw bus rate. */
    hpet_sleep(100);

    base_freq[id] =
        ((UINT32_MAX - apic_read_reg(APIC_REG_TIMER_CCR)) * 10) * divisor[id];

    klogi("CPU %ld: APIC timer base frequency: %ld Hz. Divisor: 4. IRQ %ld.\n",
          cpu_id, base_freq[id], v);

    return v;
}
