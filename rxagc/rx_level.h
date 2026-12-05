/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rx_level.h: the receive level of the SX1255 for linht-rxagc. The programs
 * that read the I/Q samples (zmq_proxy, linht-tetra, the spectrum of
 * linht-menu) feed their raw blocks to rx_level_feed(). It keeps the peak
 * and the mean power and publishes them about 20 times a second in a small
 * shared file, /run/linht/rx-level. Only one program reads the sound card at
 * a time, so there is one writer. The reader checks the sequence number:
 * odd while a write is going on.
 *
 * Levels are dB of full scale, 0 dBFS is the largest sample. Header only,
 * no library to link.
 */
#ifndef LINHT_RX_LEVEL_H
#define LINHT_RX_LEVEL_H

#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef RX_LEVEL_DIR
#define RX_LEVEL_DIR "/run/linht"
#endif
#define RX_LEVEL_PATH RX_LEVEL_DIR "/rx-level"
#define RX_LEVEL_MAGIC 0x4c565852u /* "RXLV" */
#define RX_LEVEL_PERIOD_MS 50

struct rx_level {
    uint32_t magic;
    _Atomic uint32_t seq;  /* odd while being written */
    double mono;           /* CLOCK_MONOTONIC of the last publication, s */
    float peak_dbfs;       /* largest |I| or |Q| of the period */
    float mean_dbfs;       /* mean power of the period */
    uint32_t samples;      /* in the period */
    char who[16];          /* the writer, for the log */
};

static inline double rx_level_now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

/* the shared file, mapped once, NULL when it cannot be (no publication) */
static inline struct rx_level *rx_level_map(int writable)
{
    int fd;
    struct rx_level *p;

    if (writable)
        mkdir(RX_LEVEL_DIR, 0755);
    fd = open(RX_LEVEL_PATH, writable ? O_RDWR | O_CREAT | O_CLOEXEC : O_RDONLY | O_CLOEXEC, 0644);
    if (fd < 0)
        return NULL;
    if (writable && ftruncate(fd, sizeof(struct rx_level)) != 0) {
        close(fd);
        return NULL;
    }
    p = mmap(NULL, sizeof(struct rx_level), writable ? PROT_READ | PROT_WRITE : PROT_READ,
             MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

/*
 * A block of interleaved I/Q samples, 32 bit, as hw:SX1255 delivers them.
 * who names the program in the daemon's log.
 */
static inline void rx_level_feed(const char *who, const int32_t *iq, unsigned frames)
{
    static struct rx_level *p;
    static int tried;
    static double start, sum;
    static uint32_t peak, n;

    if (!p && !tried) {
        tried = 1;
        p = rx_level_map(1);
    }
    if (!p)
        return;
    for (unsigned i = 0; i < 2 * frames; i++) {
        int64_t v = iq[i];
        uint32_t a = (uint32_t)(v < 0 ? -v : v);
        if (a > peak)
            peak = a;
        sum += (double)v * v;
    }
    n += frames;
    double now = rx_level_now();
    if (start == 0)
        start = now;
    if (now - start < RX_LEVEL_PERIOD_MS / 1000.0)
        return;
    const double fs = 2147483648.0;
    uint32_t s = atomic_load(&p->seq);
    atomic_store(&p->seq, s | 1u);
    p->magic = RX_LEVEL_MAGIC;
    p->mono = now;
    p->peak_dbfs = (float)(20 * log10((peak + 1.0) / fs));
    p->mean_dbfs = (float)(10 * log10(sum / (2.0 * n) / (fs * fs) + 1e-30));
    p->samples = n;
    strncpy(p->who, who, sizeof(p->who) - 1);
    atomic_store(&p->seq, (s | 1u) + 1);
    start = now;
    sum = 0;
    peak = 0;
    n = 0;
}

/* a consistent copy for the reader, 0 or -1 (busy, try again later) */
static inline int rx_level_read(const struct rx_level *p, struct rx_level *out)
{
    uint32_t a = atomic_load((_Atomic uint32_t *)&p->seq);

    if (a & 1u)
        return -1;
    memcpy(out, p, sizeof(*out));
    return atomic_load((_Atomic uint32_t *)&p->seq) == a && out->magic == RX_LEVEL_MAGIC ? 0 : -1;
}

#endif
