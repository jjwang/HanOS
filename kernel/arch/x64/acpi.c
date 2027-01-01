/**-----------------------------------------------------------------------------

 @file    acpi.c
 @brief   Implementation of ACPI (Advanced Configuration and Power Management
          Interface) functions
 @details
 @verbatim

  This module includes implementation of RSDT/XSDT initialization and
  "MADT/HPET" parsing.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <string.h>

#include <arch/x64/acpi.h>
#include <arch/x64/cpu.h>
#include <arch/x64/madt.h>
#include <mm/mm.h>
#include <lib/klog.h>

static acpi_sdt_t *sdt = NULL;
static bool use_xsdt = false;

/* ACPI tables live in firmware-reserved memory, so the HHDM does not cover
 * them. Map the pages of a table into the kernel direct map before reading it. */
static void acpi_map(uint64_t phys, uint64_t len)
{
    if (len < sizeof(acpi_sdt_hdr_t))
        len = sizeof(acpi_sdt_hdr_t);
    vmm_map(NULL, PHYS_TO_VIRT(phys), phys, NUM_PAGES(len), VMM_FLAGS_DEFAULT);
}

acpi_sdt_t *acpi_get_sdt(const char *sign)
{
    uint64_t len = (sdt->hdr.length
                    - sizeof(acpi_sdt_hdr_t)) / (use_xsdt ? 8 : 4);

    for (uint64_t i = 0; i < len; i++) {
        uint64_t phys = use_xsdt
            ? ((uint64_t *) sdt->data)[i] : ((uint32_t *) sdt->data)[i];

        acpi_map(phys, sizeof(acpi_sdt_hdr_t));

        acpi_sdt_t *table = (acpi_sdt_t *) PHYS_TO_VIRT(phys);

        if (memcmp(table->hdr.sign, sign, strlen(sign)) == 0) {
            acpi_map(phys, table->hdr.length);
            klogi("ACPI: found SDT \"%s\" 0x%016lx\n", sign, table);
            return table;
        }
    }

    klogw("ACPI: SDT \"%s\" not found\n", sign);
    return NULL;
}

static uint32_t acpi_rd32(const uint8_t * p)
{
    uint32_t v;

    memcpy(&v, p, sizeof(v));
    return v;
}

static int32_t aml_int(const uint8_t **p, const uint8_t *end)
{
    if (*p >= end)
        return -1;
    uint8_t op = *(*p)++;

    if (op == 0x00)
        return 0;
    if (op == 0x01)
        return 1;
    if (op == 0x0A) {
        if (*p >= end)
            return -1;
        return *(*p)++;
    }
    if (op == 0x0B) {
        if (*p + 1 >= end)
            return -1;
        int v = (*p)[0] | ((*p)[1] << 8);

        *p += 2;
        return v;
    }
    if (op == 0x0C) {
        if (*p + 3 >= end)
            return -1;
        uint32_t v;

        memcpy(&v, *p, sizeof(v));
        *p += 4;
        return (int32_t) v;
    }
    return -1;
}

/* Read the SLP_TYP values from the DSDT \_S5 package when present. */
static bool acpi_s5_types(acpi_sdt_t * fadt, uint8_t * typa, uint8_t * typb)
{
    uint32_t dsdt_phys = acpi_rd32((const uint8_t *) fadt + 40);

    *typa = 0;
    *typb = 0;
    if (dsdt_phys == 0)
        return false;
    acpi_map(dsdt_phys, sizeof(acpi_sdt_hdr_t));
    acpi_sdt_t *dsdt = (acpi_sdt_t *) PHYS_TO_VIRT(dsdt_phys);

    if (dsdt->hdr.length < sizeof(acpi_sdt_hdr_t)
        || dsdt->hdr.length > 1024 * 1024)
        return false;
    acpi_map(dsdt_phys, dsdt->hdr.length);
    const uint8_t *start = (const uint8_t *) dsdt + sizeof(acpi_sdt_hdr_t);
    const uint8_t *end = (const uint8_t *) dsdt + dsdt->hdr.length;

    for (const uint8_t * q = start; q + 4 <= end; q++) {
        if (memcmp(q, "_S5_", 4) != 0)
            continue;
        const uint8_t *p = q + 4;

        while (p < end && *p != 0x12 && p < q + 32)
            p++;
        if (p >= end || *p != 0x12)
            continue;
        p++;
        if (p >= end)
            continue;
        uint8_t lead = *p++;

        p += lead >> 6;
        if (p >= end)
            continue;
        p++;                    /* NumElements */
        int32_t a = aml_int(&p, end);
        int32_t b = aml_int(&p, end);

        if (a < 0 || b < 0)
            continue;
        *typa = (uint8_t) (a & 7);
        *typb = (uint8_t) (b & 7);
        return true;
    }
    return false;
}

bool acpi_power_off(void)
{
    if (sdt == NULL)
        return false;
    acpi_sdt_t *fadt = acpi_get_sdt("FACP");

    if (fadt == NULL || fadt->hdr.length < 72)
        return false;
    uint32_t pm1a = acpi_rd32((const uint8_t *) fadt + 64);
    uint32_t pm1b = acpi_rd32((const uint8_t *) fadt + 68);

    if (pm1a == 0 && pm1b == 0)
        return false;
    uint8_t typa, typb;

    (void) acpi_s5_types(fadt, &typa, &typb);
    asm volatile ("cli":::"memory");
    if (pm1a != 0)
        port_outw((uint16_t) pm1a, (uint16_t) (0x2000 | (typa << 10)));
    if (pm1b != 0)
        port_outw((uint16_t) pm1b, (uint16_t) (0x2000 | (typb << 10)));
    for (;;)
        asm volatile ("hlt");
}

void acpi_init(struct limine_rsdp_response *rsdp_info)
{
    /* RSDP (Root System Description Pointer) is a data structure used in the
     * ACPI programming interface.
     */
    rsdp_t *rsdp = (rsdp_t *) rsdp_info->address;

    /* The ACPI Version can be detected using the Revision field in the RSDP.
     * If this field contains 0, then ACPI Version 1.0 is used. For subsequent
     * versions (ACPI version 2.0 to 6.1), the value 2 is used
     */
    uint64_t sdt_phys;

    if (rsdp->revision == 2) {
        klogi("ACPI: v2.0 detected\n");
        sdt_phys = rsdp->xsdt_addr;
        use_xsdt = true;
    } else {
        klogi("ACPI: v1.0 (revision %ld) detected\n", rsdp->revision);
        sdt_phys = rsdp->rsdt_addr;
        use_xsdt = false;
    }

    acpi_map(sdt_phys, sizeof(acpi_sdt_hdr_t));
    sdt = (acpi_sdt_t *) PHYS_TO_VIRT(sdt_phys);
    acpi_map(sdt_phys, sdt->hdr.length);

    madt_init();
}
