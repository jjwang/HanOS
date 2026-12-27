/**-----------------------------------------------------------------------------

 @file    cpu.c
 @brief   Initialize CPUs including BSP and other cores for SMP arch.
 @details
 @verbatim

  This file provides the implementation for initializing the CPUs in the HanOS 
  kernel. It includes important CPU initializations such as enabling write 
  combining to speed up framebuffer read/write speeds and enabling SSE and SSE2 
  for x86-64 architecture. The file also contains functions for checking CPU 
  features, setting up control registers, and retrieving CPU model information.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <printf.h>
#include <string.h>

#include <arch/x64/cpu.h>
#include <lib/klog.h>

static uint32_t cpu_model = 0;
static uint32_t cpu_family = 0;
static char cpu_model_name[60] = { 0 }; /* Should no less than 48 */
static char cpu_manufacturer[60] = { 0 };

void cpuid(uint32_t func, uint32_t param, uint32_t * eax, uint32_t * ebx,
           uint32_t * ecx, uint32_t * edx)
{
    asm volatile ("mov %[func], %%eax;"
                  "mov %[param], %%ecx;"
                  "cpuid;"
                  "mov %%eax, %[ieax];"
                  "mov %%ebx, %[iebx];"
                  "mov %%ecx, %[iecx];"
                  "mov %%edx, %[iedx];":[ieax] "=g"(*eax),
                  [iebx] "=g"(*ebx),[iecx] "=g"(*ecx),[iedx] "=g"(*edx)
                  :[func] "g"(func),[param] "g"(param)
                  :"%eax", "%ebx", "%ecx", "%edx", "memory");
}

bool cpuid_check_feature(cpuid_feature_t feature)
{
    uint32_t regs[4];
    uint64_t maxleaf, maxhighleaf;

    /* get highest supported leaf */
    cpuid(0, 0, &regs[CPUID_REG_EAX], &regs[CPUID_REG_EBX],
          &regs[CPUID_REG_ECX], &regs[CPUID_REG_EDX]);
    maxleaf = regs[CPUID_REG_EAX];

    /* get highest supported extended leaf */
    cpuid(0x80000000, 0, &regs[CPUID_REG_EAX], &regs[CPUID_REG_EBX],
          &regs[CPUID_REG_ECX], &regs[CPUID_REG_EDX]);
    maxhighleaf = regs[CPUID_REG_EAX];

    /* is the leaf being requested supported? */
    if ((maxleaf < feature.func && feature.func < 0x80000000)
        || (maxhighleaf < feature.func && feature.func >= 0x80000000)) {
        klogi("CPUID leaf %016lx not supported\n", feature.func);
        return false;
    }

    /* is the feature supported? */
    cpuid(feature.func, feature.param, &regs[CPUID_REG_EAX],
          &regs[CPUID_REG_EBX], &regs[CPUID_REG_ECX],
          &regs[CPUID_REG_EDX]);

    if (regs[feature.reg] & feature.mask)
        return true;

    return false;
}

/* Request the highest available performance state so the firmware or HWP
 * defaults do not keep the core at a low duty frequency during CPU-bound
 * work. */
static void cpu_perf_init(uint64_t cpuno)
{
    uint32_t a, b, c, d;

    cpuid(1, 0, &a, &b, &c, &d);
    bool eist = (c & (1u << 7)) != 0;

    cpuid(6, 0, &a, &b, &c, &d);
    bool hwp = (a & (1u << 7)) != 0;

    if (!eist) {
        klogi("CPU %ld: perf control unavailable (hwp %d)\n", cpuno,
              (int) hwp);
        return;
    }

    uint64_t pi = read_msr(0xce);       /* MSR_PLATFORM_INFO */
    uint32_t max_ratio = (uint32_t) ((pi >> 8) & 0xff);

    if (max_ratio != 0)
        write_msr(0x199, (uint64_t) max_ratio << 8);    /* IA32_PERF_CTL */

    if (hwp) {                  /* HWP (hardware P-state control) */
        uint64_t pme = read_msr(0x770); /* IA32_PM_ENABLE */

        if (!(pme & 1))
            write_msr(0x770, pme | 1);
        uint64_t cap = read_msr(0x771); /* IA32_HWP_CAPABILITIES */
        uint32_t highest = (uint32_t) (cap & 0xff);

        if (highest != 0) {
            uint64_t req = (uint64_t) highest
                | ((uint64_t) highest << 8)
                | ((uint64_t) highest << 16);

            write_msr(0x774, req);      /* IA32_HWP_REQUEST */
        }
        klogi("CPU %ld: HWP highest %u max ratio %u\n", cpuno, highest,
              max_ratio);
    } else {
        klogi("CPU %ld: perf control max ratio %u\n", cpuno, max_ratio);
    }
}

void cpu_init(uint64_t cpuno)
{
    uint64_t patval, vcr0, vcr4;

    /* Page Attribute Table (PAT) allows for setting the memory attribute at
     * the page level granularity. PAT is complementary to the MTRR settings
     * which allows for setting of memory types over physical address ranges.
     * However, PAT is more flexible than MTRR due to its capability to set
     * attributes at page level and also due to the fact that there are no
     * hardware limitations on number of such attribute settings allowed.
     * Added flexibility comes with guidelines for not having memory type
     * aliasing for the same physical memory with multiple virtual addresses.
     */
    if (cpuid_check_feature(CPUID_FEATURE_PAT)) {
        klogi("CPU %ld: enable PAT with write-combining\n", cpuno);
        patval = read_msr(MSR_PAT);
        patval &= (uint64_t) (0xFFFFFFFF);
        patval |= (uint64_t) (0x01) << 32;
        write_msr(MSR_PAT, patval);
    }

    /* The EM and MP flags of CR0 control how the processor reacts to
     * coprocessor instructions.
     *
     * The EM bit indicates whether coprocessor functions are to be emulated.
     * If the processor finds EM set when executing an ESC instruction, it
     * signals exception 7, giving the exception handler an opportunity to
     * emulate the ESC instruction.
     *
     * The MP (monitor coprocessor) bit indicates whether a coprocessor is
     * actually attached. The MP flag controls the function of the WAIT
     * instruction. If, when executing a WAIT instruction, the CPU finds MP
     * set, then it tests the TS flag; it does not otherwise test TS during
     * a WAIT instruction. If it finds TS set under these conditions, the CPU
     * signals exception 7.
     *
     * clear the CR0.EM bit (BIT2) and set the CR0.MP bit (BIT1)
     *
     * clear the CR0.NW bit (Not-write through, BIT29) and CR0.CD bit (Cache
     * disable, BIT30) to speed up writing framebuffer.
     */
    read_cr("cr0", &vcr0);
    vcr0 &= ~(1 << 2);
    vcr0 |= 1 << 1;
    vcr0 &= ~(1 << 28);
    vcr0 &= ~(1 << 29);
    /* Supervisor writes must honor read-only page-protection bits. */
    vcr0 |= 1 << 16;
    write_cr("cr0", vcr0);

    /* OSFXSR: Enables 128-bit SSE support.
     * OSXMMEXCPT: Enables the #XF exception.
     *
     * set the CR4.OSFXSR and CR4.OSXMMEXCPT bit
     */
    read_cr("cr4", &vcr4);
    vcr4 |= 1 << 9;
    vcr4 |= 1 << 10;
    write_cr("cr4", vcr4);

    /* Set NE (Numeric Error) in CR0 and reset x87 FPU */
    asm volatile ("fninit;"
                  "mov %%cr0, %%rax;"
                  "or $0b100000, %%rax;" "mov %%rax, %%cr0;":::"rax");

    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid(1, 0, &a, &b, &c, &d);

    if (c & CPUID_XSAVE) {
        klogi("CPU %ld: detect XSAVE flag\n", cpuno);
    }

    cpuid(0x1, 0, &a, &b, &c, &d);
    if (!(c & CPUID_TSC_DEADLINE)) {
        klogw("CPU %ld: No TSC-deadline mode!!!\n", cpuno);
    }

    cpuid(0x80000007, 0, &a, &b, &c, &d);
    if (!(d & CPUID_INVARIANT_TSC)) {
        klogw("CPU %ld: No invariant TSC!!!\n", cpuno);
    }

    uint32_t x, y, na;
    cpuid(0, 0, &na, &y, &na, &na);

    snprintf(cpu_manufacturer, sizeof(cpu_manufacturer), "%s", "Unknown");

    if (y == 0x756e6547) {
        cpuid(1, 0, &x, &y, &na, &na);
        snprintf(cpu_manufacturer, sizeof(cpu_manufacturer), "%s", "Intel");
        cpu_model = (x >> 4) & 0x0F;
        cpu_family = (x >> 8) & 0x0F;
    } else if (y == 0x68747541) {
        cpuid(1, 0, &x, &na, &na, &na);
        snprintf(cpu_manufacturer, sizeof(cpu_manufacturer), "%s", "AMD");
        cpu_model = (x >> 4) & 0x0F;
        cpu_family = (x >> 8) & 0x0F;
    }

    klogi("CPU %ld: model 0x%x, family 0x%x, manufacturer %s\n",
          cpuno, cpu_model, cpu_family, cpu_manufacturer);

    cpuid(0x80000000, 0, &x, &na, &na, &na);
    if (x >= 0x80000004) {
        uint32_t brand[12];
        cpuid(0x80000002, 0, &(brand[0]), &(brand[1]), &(brand[2]),
              &(brand[3]));
        cpuid(0x80000003, 0, &(brand[4]), &(brand[5]), &(brand[6]),
              &(brand[7]));
        cpuid(0x80000004, 0, &(brand[8]), &(brand[9]), &(brand[10]),
              &(brand[11]));
        memcpy(cpu_model_name, brand, 48);
        cpu_model_name[48] = '\0';
        klogi("CPU %ld: %s\n", cpuno, cpu_model_name);
    }
    cpu_perf_init(cpuno);
}

char *cpu_get_model_name()
{
    return cpu_model_name;
}

char *cpu_get_vendor(void)
{
    return cpu_manufacturer;
}

uint32_t cpu_get_family(void)
{
    return cpu_family;
}

uint32_t cpu_get_model(void)
{
    return cpu_model;
}

/* Threads per core from the extended topology leaves. Leaf 0x1F supersedes
 * 0xB; each subleaf names its level in ECX[15:8] (1 = SMT, 2 = core) and the
 * logical processors at that level in EBX[15:0]. The SMT level's count is the
 * number of threads that share one physical core. */
uint32_t cpu_get_smt_threads(void)
{
    uint32_t a, b, c, d;
    uint32_t maxleaf;

    cpuid(0, 0, &maxleaf, &b, &c, &d);

    uint32_t leaf = 0;

    if (maxleaf >= 0x1f)
        leaf = 0x1f;
    else if (maxleaf >= 0xb)
        leaf = 0xb;

    if (leaf == 0)
        return 1;

    for (uint32_t sub = 0; sub < 8; sub++) {
        cpuid(leaf, sub, &a, &b, &c, &d);

        if ((c & 0xff00) == 0)
            break;
        if ((c & 0xff00) == 0x0100) {
            uint32_t threads = b & 0xffff;

            return threads > 0 ? threads : 1;
        }
    }

    return 1;
}
