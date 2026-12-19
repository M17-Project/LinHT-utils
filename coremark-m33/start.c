/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * start.c: the start of the firmware, the faults, and the resource table that
 * tells Linux where the text buffer is: it appears as
 * /sys/kernel/debug/remoteproc/remoteproc0/trace0.
 */
#include "core_portme.h"

extern uint32_t __stack_top[], __data_load[], __data_start[], __data_end[];
int main(void);

__attribute__((used)) static void run(void)
{
    const uint32_t *s = __data_load;

    for (uint32_t *d = __data_start; d < __data_end;)
        *d++ = *s++;
    *(volatile uint32_t *)0xe000ed88 |= 0xfu << 20; /* CPACR: the FPU on */
    __asm__ volatile("dsb\nisb");
    trace_init();
    main();
    for (;;)
        __asm__ volatile("wfi");
}

/* The TCM has ECC, a word that was never written reads as an error: the whole
 * RAM is cleared before the first use of the stack */
__attribute__((naked)) void reset_handler(void)
{
    __asm__ volatile("cpsid i\n"
                     "ldr r0, =__ram_start\n"
                     "ldr r1, =__stack_top\n"
                     "msr msp, r1\n"
                     "movs r2, #0\n"
                     "movs r3, #0\n"
                     "1: strd r2, r3, [r0], #8\n"
                     "cmp r0, r1\n"
                     "blo 1b\n"
                     "b run\n"
                     ".ltorg\n");
}

static void fault(void)
{
    ee_printf("FAULT cfsr %x bfar %x\n", (unsigned)*(volatile uint32_t *)0xe000ed28,
              (unsigned)*(volatile uint32_t *)0xe000ed38);
    for (;;)
        __asm__ volatile("wfi");
}

/* no interrupts are used, so only the part of the processor itself */
__attribute__((section(".vectors"), used)) static const void *const vectors[16] = {
    __stack_top, reset_handler, fault, fault, fault, fault, fault, fault, fault, fault, fault,
    fault,       fault,         fault, fault, fault,
};

/*
 * struct resource_table with one struct fw_rsc_trace (linux/remoteproc.h).
 * Linux copies it into the TCM with memcpy(). The TCM is device memory there,
 * an access that is not aligned ends in a kernel oops: the size has to be a
 * multiple of 16.
 */
__attribute__((section(".resource_table"), used)) static const struct {
    uint32_t ver, num, reserved[2], offset[1];
    uint32_t type;
    const void *da;
    uint32_t len, reserved2;
    char name[32];
    uint32_t fill[3];
} table = { 1, 1, { 0, 0 }, { 20 }, 2, trace_buf, TRACE_SIZE, 0, "coremark", { 0 } };
_Static_assert(sizeof(table) % 16 == 0, "a kernel oops at the start");
