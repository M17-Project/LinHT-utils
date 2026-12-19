/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * core_portme.c: what CoreMark needs of the machine. The time is the system
 * counter of the i.MX93 (24 MHz, the one of the A55 cores too), so it does not
 * depend on the clock of the M33. That one belongs to Linux (m33_root, eDMA1
 * runs on it as well) and is only measured here. The text goes to trace_buf.
 */
#include "coremark.h"

#include <stdarg.h>

#define CNT_HZ 24000000u
#define CNTCV_LO (*(volatile uint32_t *)0x44290008)
#define SYST_CSR (*(volatile uint32_t *)0xe000e010)
#define SYST_RVR (*(volatile uint32_t *)0xe000e014)
#define SYST_CVR (*(volatile uint32_t *)0xe000e018)

/* a run for a score, which is not checked against known data */
volatile ee_s32 seed1_volatile = 0x0;
volatile ee_s32 seed2_volatile = 0x0;
volatile ee_s32 seed3_volatile = 0x66;
volatile ee_s32 seed4_volatile = ITERATIONS;
volatile ee_s32 seed5_volatile = 0;

ee_u32 default_num_contexts = 1;

static uint32_t t_start, t_stop;

void start_time(void)
{
    t_start = CNTCV_LO;
}

void stop_time(void)
{
    t_stop = CNTCV_LO;
}

CORE_TICKS get_time(void)
{
    return t_stop - t_start;
}

secs_ret time_in_secs(CORE_TICKS ticks)
{
    return (secs_ret)ticks / CNT_HZ;
}

/* ---- text ---------------------------------------------------------------- */

/*
 * The text has always the same length, filled up with spaces: Linux reads it
 * out of the TCM with functions that need aligned addresses, and the second
 * read() of cat would begin in the middle of a text that has grown meanwhile.
 */

__attribute__((section(".trace"), aligned(16))) char trace_buf[TRACE_SIZE];
static unsigned at;

void trace_init(void)
{
    for (int i = 0; i < TRACE_SIZE - 16; i++)
        trace_buf[i] = ' ';
}

static void put(char c)
{
    if (at < TRACE_SIZE - 16)
        trace_buf[at++] = c;
}

static void number(uint32_t v, unsigned base, int width, char pad)
{
    char t[12];
    int n = 0;

    do {
        t[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    while (width-- > n)
        put(pad);
    while (n)
        put(t[--n]);
}

/* %d %u %x %s %f (6 digits) with a width, "l" ignored: what CoreMark uses */
int ee_printf(const char *f, ...)
{
    va_list a;

    va_start(a, f);
    for (; *f; f++) {
        char pad = ' ';
        int width = 0;
        if (*f != '%') {
            put(*f);
            continue;
        }
        if (*++f == '0')
            pad = '0';
        for (; *f >= '0' && *f <= '9'; f++)
            width = 10 * width + *f - '0';
        while (*f == 'l')
            f++;
        if (*f == 's') {
            for (const char *s = va_arg(a, const char *); *s; s++)
                put(*s);
        } else if (*f == 'f') {
            double d = va_arg(a, double);
            uint32_t i = (uint32_t)d;
            number(i, 10, 0, ' ');
            put('.');
            number((uint32_t)((d - i) * 1e6), 10, 6, '0');
        } else if (*f == 'd' || *f == 'u' || *f == 'x') {
            uint32_t v = va_arg(a, uint32_t);
            if (*f == 'd' && (int32_t)v < 0) {
                put('-');
                v = -v;
            }
            number(v, *f == 'x' ? 16 : 10, width, pad);
        } else if (!*f) {
            break;
        } else {
            put(*f);
        }
    }
    va_end(a);
    return 0;
}

/* ---- start and end --------------------------------------------------------- */

/* the clock of the M33 in kHz: SysTick against the system counter, 20 ms */
static uint32_t clock_khz(void)
{
    SYST_RVR = 0xffffff;
    SYST_CVR = 0;
    SYST_CSR = 5; /* on, the processor's clock, no interrupt */
    const uint32_t t = CNTCV_LO, c = SYST_CVR;
    while (CNTCV_LO - t < CNT_HZ / 50)
        ;
    const uint32_t cycles = (c - SYST_CVR) & 0xffffff;
    SYST_CSR = 0;
    return cycles / 20;
}

void portable_init(core_portable *p, int *argc, char *argv[])
{
    ee_printf("Clock kHz        : %u\n", clock_khz());
    p->portable_id = 1;
}

/* the last line, also after a run that was not valid */
void portable_fini(core_portable *p)
{
    ee_printf("End\n");
    p->portable_id = 0;
}
