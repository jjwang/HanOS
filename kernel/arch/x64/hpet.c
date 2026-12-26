/**-----------------------------------------------------------------------------

 @file    hpet.c
 @brief   Implementation of HPET (High Precision Event Timer) functions
 @details
 @verbatim

  This module includes implementation of HPET initialization, getting nanos
  and nanos sleep.

  HPET consists of (usually 64-bit) main counter (which counts up), as well
  as from 3 to 32 32-bit or 64-bit wide comparators. HPET is programmed
  using memory mapped IO, and the base address of HPET can be found using
  ACPI.

  General initialization:
    1. Find HPET base address in 'HPET' ACPI table.
    2. Calculate HPET frequency (f = 10^15 / period).
    3. Save minimal tick (either from ACPI table or configuration register).
    4. Initialize comparators.
    5. Set ENABLE_CNF bit.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <lib/klog.h>
#include <lib/time.h>
#include <arch/x64/hpet.h>

#include <arch/x64/acpi.h>
#include <arch/x64/pit.h>
#include <arch/x64/panic.h>
#include <mm/mm.h>
#include <proc/sched.h>

hpet_t *hpet = NULL;

static uint64_t hpet_period = 0;
static uint64_t hpet_base = 0;
static uint64_t hpet_phys = 0;
static bool debug_info = false;

uint64_t hpet_get_nanos()
{
    if (hpet == NULL) {
        return pit_get_ticks();
    }

    process_t *t = sched_get_current_process();
    if (t != NULL && debug_info) {
        /* If we use klogi() here, maybe we can not get screen outputs. */
        kprintf("HPET: pid %ld tries to get nanos from 0x%016lx\n", t->pid,
                hpet);
    }

    uint64_t tf = (hpet->main_counter_value - hpet_base) * hpet_period;

    return tf;
}

uint64_t hpet_get_millis()
{
    return hpet_get_nanos() / MILLIS_TO_NANOS(1);
}

void hpet_nanosleep(uint64_t nanos)
{
    uint64_t stt = hpet_get_nanos();
    uint64_t tgt = hpet_get_nanos() + nanos;
    while (true) {
        uint64_t cur = hpet_get_nanos();
        if (cur >= tgt)
            break;
        if (cur <= stt) {
            break;
        }
        asm volatile ("nop;");
    }
}

void hpet_init()
{
    /* Find the HPET description table */
    hpet_sdt_t *hpet_sdt = (hpet_sdt_t *) acpi_get_sdt("HPET");
    if (!hpet_sdt) {
        kpanic("HPET not found\n");
        return;
    }

    /* MEMMAP: hpet should be visible for all kernel processes */
    vmm_map(NULL, PHYS_TO_VIRT(hpet_sdt->base_addr.address),
            (uint64_t) hpet_sdt->base_addr.address, 1, VMM_FLAGS_MMIO);

    hpet_phys = (uint64_t) hpet_sdt->base_addr.address;
    hpet = (hpet_t *) PHYS_TO_VIRT(hpet_sdt->base_addr.address);
    uint64_t tmp = hpet->general_capabilities;

    /* Check that the HPET is valid or not */
    if (!(tmp & (1 << 15))) {
        kloge("HPET is not legacy replacement capable\n");
        hpet = NULL;
        return;
    }

    /* Calculate HPET frequency (f = 10^15 / period) */
    uint64_t counter_clk_period = tmp >> 32;
    uint64_t frequency = 1000000000000000 / counter_clk_period;

    klogi("HPET: Detected frequency of %ld Hz\n", frequency);
    hpet_period = counter_clk_period / 1000000;

    /* The main counter is free-running from firmware time, so take a baseline
     * now: hpet_get_nanos() should report time since this point, not the
     * counter's absolute value (which includes the pre-boot firmware phase). */
    hpet_base = hpet->main_counter_value;

    /* Set ENABLE_CNF bit */
    hpet->general_configuration = hpet->general_configuration | 0x1;

    klogi("HPET initialization finished\n");
}

uint64_t hpet_phys_base(void)
{
    return hpet_phys;
}

uint64_t hpet_counter_period(void)
{
    return hpet_period;
}

uint64_t hpet_counter_base(void)
{
    return hpet_base;
}
