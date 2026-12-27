/* SPDX-License-Identifier: GPL-3.0-or-later */
/* FT8 and FT4 reception with ft8_lib, see ftx_rx.h */
#include "ftx_rx.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define MIN_SCORE 10      /* sync score of a candidate (as ft8_lib's demo) */
#define MAX_CAND 140
#define LDPC_ITER 25
#define LATE_START 0.2    /* a slot joined later than this is not decoded */

/* ---- callsigns seen in full, for the messages that carry only a hash ---- */

#define HASH_SIZE 256
static struct {
    char call[12];
    uint32_t hash; /* the 22-bit hash, its age in the top 8 bits */
} calls[HASH_SIZE];
static pthread_mutex_t calls_lock = PTHREAD_MUTEX_INITIALIZER;

static void calls_age(void)
{
    for (int i = 0; i < HASH_SIZE; i++) {
        if (!calls[i].call[0])
            continue;
        uint8_t age = (uint8_t)(calls[i].hash >> 24);
        if (age > 10) /* not heard for ten slots: forgotten */
            calls[i].call[0] = '\0';
        else
            calls[i].hash = ((uint32_t)(age + 1) << 24) | (calls[i].hash & 0x3FFFFFu);
    }
}

static void calls_add(const char *call, uint32_t hash)
{
    int i = (int)(hash % HASH_SIZE);

    for (int n = 0; n < HASH_SIZE && calls[i].call[0]; n++) {
        if ((calls[i].hash & 0x3FFFFFu) == hash && !strcmp(calls[i].call, call)) {
            calls[i].hash &= 0x3FFFFFu; /* heard again: young */
            return;
        }
        i = (i + 1) % HASH_SIZE;
    }
    if (calls[i].call[0])
        return; /* full */
    strncpy(calls[i].call, call, sizeof(calls[i].call) - 1);
    calls[i].call[sizeof(calls[i].call) - 1] = '\0';
    calls[i].hash = hash;
}

static bool calls_find(ftx_callsign_hash_type_t type, uint32_t hash, char *call)
{
    int shift = type == FTX_CALLSIGN_HASH_10_BITS ? 12 : type == FTX_CALLSIGN_HASH_12_BITS ? 10 : 0;
    int i = (int)(hash % HASH_SIZE);

    call[0] = '\0';
    for (int n = 0; n < HASH_SIZE; n++, i = (i + 1) % HASH_SIZE)
        if (calls[i].call[0] && ((calls[i].hash & 0x3FFFFFu) >> shift) == hash) {
            strcpy(call, calls[i].call);
            return true;
        }
    return false;
}

static ftx_callsign_hash_interface_t hash_if = { .lookup_hash = calls_find, .save_hash = calls_add };

/* ---- slots ---- */

bool ftx_rx_init(struct ftx_rx *r, ftx_protocol_t proto)
{
    monitor_config_t c = { .f_min = 200, .f_max = 3000, .sample_rate = FTX_FS, .time_osr = 2,
                           .freq_osr = 2, .protocol = proto };

    memset(r, 0, sizeof(*r));
    r->proto = proto;
    r->slot_s = proto == FTX_PROTOCOL_FT4 ? FT4_SLOT_TIME : FT8_SLOT_TIME;
    r->decode_at = r->slot_s - 0.4f; /* as ft8_lib's live decoding */
    r->slot = -1;
    monitor_init(&r->mon, &c);
    r->block = calloc((size_t)r->mon.block_size, sizeof(*r->block));
    return r->block && r->mon.wf.mag;
}

void ftx_rx_free(struct ftx_rx *r)
{
    monitor_free(&r->mon);
    free(r->block);
    r->block = NULL;
}

static void snapshot(struct ftx_rx *r, struct ftx_snap *s)
{
    const ftx_waterfall_t *w = &r->mon.wf;
    size_t bytes = (size_t)w->num_blocks * (size_t)w->block_stride * sizeof(w->mag[0]);

    s->wf = *w;
    s->wf.mag = malloc(bytes ? bytes : 1);
    if (s->wf.mag)
        memcpy(s->wf.mag, w->mag, bytes);
    else
        s->wf.num_blocks = 0;
    s->wf.max_blocks = w->num_blocks;
    s->slot = r->slot;
    s->min_bin = r->mon.min_bin;
    s->symbol_period = r->mon.symbol_period;
}

bool ftx_rx_push(struct ftx_rx *r, const float *audio, int n, double t, struct ftx_snap *snap)
{
    bool made = false;

    for (int i = 0; i < n; i++) {
        double ts = t + (double)i / FTX_FS, slot = floor(ts / r->slot_s) * r->slot_s;
        if (slot != r->slot) { /* a new slot: from its start, else not at all */
            r->slot = slot;
            r->fill = 0;
            monitor_reset(&r->mon);
            r->taken = ts - slot > LATE_START;
        }
        if (r->taken)
            continue;
        r->block[r->fill++] = audio[i];
        if (r->fill == r->mon.block_size) {
            monitor_process(&r->mon, r->block);
            r->fill = 0;
        }
        if (ts - slot >= r->decode_at && !made) {
            snapshot(r, snap);
            r->taken = made = true;
        }
    }
    return made;
}

int ftx_decode(const struct ftx_snap *s, struct ftx_msg *out, int max)
{
    ftx_candidate_t cand[MAX_CAND];
    ftx_message_t got[64];
    int n = 0, ngot = 0;
    int nc = ftx_find_candidates(&s->wf, MAX_CAND, cand, MIN_SCORE);

    pthread_mutex_lock(&calls_lock);
    for (int k = 0; k < nc && n < max; k++) {
        const ftx_candidate_t *c = &cand[k];
        ftx_message_t m;
        ftx_decode_status_t st;
        bool dup = false;

        if (!ftx_decode_candidate(&s->wf, c, LDPC_ITER, &m, &st))
            continue;
        for (int j = 0; j < ngot && !dup; j++) /* the same message from a neighbour bin */
            dup = got[j].hash == m.hash && !memcmp(got[j].payload, m.payload, sizeof(m.payload));
        if (dup)
            continue;
        if (ngot < (int)(sizeof(got) / sizeof(got[0])))
            got[ngot++] = m;
        struct ftx_msg *o = &out[n++];
        ftx_message_offsets_t offs;
        if (ftx_message_decode(&m, &hash_if, o->text, &offs) != FTX_MESSAGE_RC_OK)
            snprintf(o->text, sizeof(o->text), "?");
        o->slot = s->slot;
        o->freq = (s->min_bin + c->freq_offset + (float)c->freq_sub / s->wf.freq_osr) / s->symbol_period;
        o->dt = (c->time_offset + (float)c->time_sub / s->wf.time_osr) * s->symbol_period - 0.5f;
        o->snr = c->score * 0.5f; /* rough, as ft8_lib's demo: it has no real SNR estimate yet */
    }
    calls_age();
    pthread_mutex_unlock(&calls_lock);
    return n;
}

void ftx_snap_free(struct ftx_snap *s)
{
    free(s->wf.mag);
    s->wf.mag = NULL;
}
