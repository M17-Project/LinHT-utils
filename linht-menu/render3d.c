/* SPDX-License-Identifier: GPL-3.0-or-later */
/* render3d.c: see render3d.h */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "render3d.h"

#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#define AA 2 /* antialiasing: AA x AA points for a pixel, then their mean */
#define NV 2600 /* corners and triangles of the biggest scene */
#define NT 3900

typedef struct {
    float x, y, z;
} v3;

static inline v3 add(v3 a, v3 b) { return (v3){ a.x + b.x, a.y + b.y, a.z + b.z }; }
static inline v3 sub(v3 a, v3 b) { return (v3){ a.x - b.x, a.y - b.y, a.z - b.z }; }
static inline v3 mul(v3 a, float k) { return (v3){ a.x * k, a.y * k, a.z * k }; }
static inline float dot(v3 a, v3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline v3 cross(v3 a, v3 b)
{
    return (v3){ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}
static inline v3 unit(v3 a) { return mul(a, 1 / sqrtf(dot(a, a) + 1e-20f)); }

struct mesh {
    int nv, nt;
    v3 p[NV], n[NV];
    float u[NV], v[NV];
    uint16_t t[NT][3];
};
static struct mesh cube, torus, knot;

/* what is drawn now: corners in front of the camera and on the screen */
static struct {
    float x, y, iz; /* the screen, 1 / distance */
    v3 p, n;
    float u, v, light;
} V[NV];
static struct {
    uint16_t a, b, c;
    uint8_t col;
} Tri[NT];
static int n_v, n_t;

static int W = R3_W, H = R3_H;  /* the picture that is drawn, AA times as big with antialiasing */
static float focal = 110;
static bool aa;
static struct r3_rgb *out, *shown; /* shown: what the caller gets */
static struct r3_rgb big[AA * R3_H * AA * R3_W];
static float zbuf[AA * R3_H][AA * R3_W];
static enum mode { M_WIRE, M_FLAT, M_GOURAUD, M_TEX, M_PHONG, M_MARCH } mode;
static float now; /* seconds */

static const v3 sun = { -0.45f, 0.65f, -0.61f }; /* towards the light */
static const v3 palette[7] = { { 80, 200, 255 }, { 255, 150, 40 }, { 120, 255, 120 }, { 255, 90, 110 },
                               { 250, 220, 70 }, { 190, 120, 255 }, { 235, 235, 235 } };

/* ---- the shapes -------------------------------------------------------- */

static void make_cube(void)
{
    static const v3 side[6] = { { 0, 0, -1 }, { 0, 0, 1 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 } };

    cube.nv = cube.nt = 0;
    for (int f = 0; f < 6; f++) {
        v3 n = side[f], a = fabsf(n.y) > 0.5f ? (v3){ 1, 0, 0 } : (v3){ 0, 1, 0 };
        v3 r = cross(a, n), up = cross(n, r);
        for (int i = 0; i < 4; i++) {
            float s = i & 1 ? 1.0f : -1.0f, t = i & 2 ? 1.0f : -1.0f;
            cube.p[cube.nv] = add(n, add(mul(r, s), mul(up, t)));
            cube.n[cube.nv] = n;
            cube.u[cube.nv] = (s + 1) / 4; /* 2 x 2 tiles */
            cube.v[cube.nv++] = (t + 1) / 4;
        }
        const uint16_t b = (uint16_t)(4 * f);
        const uint16_t q[2][3] = { { b, (uint16_t)(b + 2), (uint16_t)(b + 1) },
                                   { (uint16_t)(b + 1), (uint16_t)(b + 2), (uint16_t)(b + 3) } };
        memcpy(cube.t[cube.nt], q, sizeof(q));
        cube.nt += 2;
    }
}

/* a tube of radius r along a closed curve, nu x nv corners */
static void make_tube(struct mesh *m, int nu, int nv, float r, v3 (*curve)(float), float ru, float rv)
{
    m->nv = m->nt = 0;
    for (int i = 0; i <= nu; i++) {
        float a = (float)i / (float)nu;
        v3 c = curve(a), d = unit(sub(curve(a + 0.002f), curve(a - 0.002f)));
        v3 s = unit(cross(d, unit(add(c, (v3){ 0.01f, 0.02f, 0.03f })))), q = cross(d, s);
        for (int j = 0; j <= nv; j++) {
            float b = 2 * (float)M_PI * (float)j / (float)nv;
            v3 n = add(mul(s, cosf(b)), mul(q, sinf(b)));
            m->p[m->nv] = add(c, mul(n, r));
            m->n[m->nv] = n;
            m->u[m->nv] = a * ru;
            m->v[m->nv++] = (float)j / (float)nv * rv;
        }
    }
    for (int i = 0; i < nu; i++)
        for (int j = 0; j < nv; j++) {
            uint16_t a = (uint16_t)(i * (nv + 1) + j), b = (uint16_t)(a + nv + 1);
            const uint16_t q[2][3] = { { a, b, (uint16_t)(a + 1) }, { b, (uint16_t)(b + 1), (uint16_t)(a + 1) } };
            memcpy(m->t[m->nt], q, sizeof(q));
            m->nt += 2;
        }
}

static v3 ring(float a)
{
    a *= 2 * (float)M_PI;
    return (v3){ 1.15f * cosf(a), 1.15f * sinf(a), 0 };
}

static v3 knot_curve(float a) /* a (2, 3) torus knot */
{
    a *= 2 * (float)M_PI;
    float r = 1.0f + 0.45f * cosf(3 * a);
    return (v3){ r * cosf(2 * a), r * sinf(2 * a), 0.6f * sinf(3 * a) };
}

/* ---- corners ----------------------------------------------------------- */

struct turn {
    v3 x, y, z;
};

static struct turn turned(float a, float b)
{
    float ca = cosf(a), sa = sinf(a), cb = cosf(b), sb = sinf(b);
    return (struct turn){ { ca, 0, sa }, { sa * sb, cb, -ca * sb }, { -sa * cb, sb, ca * cb } };
}

static v3 apply(const struct turn *r, v3 p)
{
    return (v3){ dot(r->x, p), dot(r->y, p), dot(r->z, p) };
}

static void put(const struct mesh *m, const struct turn *r, float size, v3 at, int col)
{
    const int base = n_v;

    for (int i = 0; i < m->nv; i++) {
        v3 p = add(apply(r, mul(m->p[i], size)), at), n = apply(r, m->n[i]);
        V[n_v].p = p;
        V[n_v].n = n;
        V[n_v].iz = 1 / p.z;
        V[n_v].x = W / 2 + focal * p.x / p.z;
        V[n_v].y = H / 2 - focal * p.y / p.z;
        V[n_v].u = m->u[i];
        V[n_v].v = m->v[i];
        float l = dot(n, sun);
        V[n_v++].light = 0.18f + 0.82f * (l > 0 ? l : 0);
    }
    for (int i = 0; i < m->nt; i++) {
        Tri[n_t].a = (uint16_t)(base + m->t[i][0]);
        Tri[n_t].b = (uint16_t)(base + m->t[i][1]);
        Tri[n_t].c = (uint16_t)(base + m->t[i][2]);
        Tri[n_t++].col = (uint8_t)(col >= 0 ? col : i / 2 % 6);
    }
}

/* ---- triangles ---------------------------------------------------------- */

static inline uint8_t byte(float v)
{
    return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)v;
}

static inline void dot_at(int x, int y, v3 c)
{
    out[y * W + x] = (struct r3_rgb){ byte(c.x), byte(c.y), byte(c.z), 255 };
}

static void triangle(int i, int y0, int y1)
{
    const int a = Tri[i].a, b = Tri[i].b, c = Tri[i].c;
    const float ax = V[a].x, ay = V[a].y, bx = V[b].x, by = V[b].y, cx = V[c].x, cy = V[c].y;
    const float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);

    if (area >= 0) /* from behind (y goes down on the screen) */
        return;
    int x0 = (int)floorf(fminf(ax, fminf(bx, cx))), x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, cx)));
    int t0 = (int)floorf(fminf(ay, fminf(by, cy))), t1 = (int)ceilf(fmaxf(ay, fmaxf(by, cy)));
    x0 = x0 < 0 ? 0 : x0;
    x1 = x1 > W - 1 ? W - 1 : x1;
    t0 = t0 < y0 ? y0 : t0;
    t1 = t1 > y1 - 1 ? y1 - 1 : t1;
    const float k = 1 / area;
    const v3 base = palette[Tri[i].col];
    const float flat = (V[a].light + V[b].light + V[c].light) / 3;

    for (int y = t0; y <= t1; y++) {
        for (int x = x0; x <= x1; x++) {
            const float px = (float)x + 0.5f, py = (float)y + 0.5f;
            const float wa = ((cx - bx) * (py - by) - (cy - by) * (px - bx)) * k;
            const float wb = ((ax - cx) * (py - cy) - (ay - cy) * (px - cx)) * k;
            const float wc = 1 - wa - wb;
            if (wa < 0 || wb < 0 || wc < 0)
                continue;
            const float iz = wa * V[a].iz + wb * V[b].iz + wc * V[c].iz;
            if (iz <= zbuf[y][x])
                continue;
            zbuf[y][x] = iz;
            if (mode == M_FLAT) {
                dot_at(x, y, mul(base, flat));
                continue;
            }
            /* the true weights in space */
            const float z = 1 / iz, pa = wa * V[a].iz * z, pb = wb * V[b].iz * z, pc = wc * V[c].iz * z;
            const float light = pa * V[a].light + pb * V[b].light + pc * V[c].light;
            if (mode == M_GOURAUD) {
                dot_at(x, y, mul(base, light));
            } else if (mode == M_TEX) {
                const float u = pa * V[a].u + pb * V[b].u + pc * V[c].u, v = pa * V[a].v + pb * V[b].v + pc * V[c].v;
                const int s = ((int)floorf(u * 4) + (int)floorf(v * 4)) & 1;
                const float fu = u * 4 - floorf(u * 4), fv = v * 4 - floorf(v * 4);
                const float seam = fu < 0.08f || fv < 0.08f ? 0.45f : 1; /* tiles with joints */
                dot_at(x, y, mul(s ? base : (v3){ 240, 240, 235 }, light * seam));
            } else {
                const v3 n = unit(add(add(mul(V[a].n, pa), mul(V[b].n, pb)), mul(V[c].n, pc)));
                const v3 p = add(add(mul(V[a].p, pa), mul(V[b].p, pb)), mul(V[c].p, pc));
                const v3 h = unit(sub(sun, unit(p)));
                const float d = dot(n, sun), g = dot(n, h);
                const float spec = g > 0 ? powf(g, 40) * 230 : 0;
                /* the colour runs along the knot */
                const float q = V[a].u * 0.5f + now * 0.1f;
                const v3 col = { 140 + 110 * sinf(6.28f * q), 140 + 110 * sinf(6.28f * (q + 0.33f)),
                                 140 + 110 * sinf(6.28f * (q + 0.67f)) };
                dot_at(x, y, add(mul(col, 0.15f + 0.85f * (d > 0 ? d : 0)), (v3){ spec, spec, spec }));
            }
        }
    }
}

static void line(int a, int b, v3 c, int y0, int y1)
{
    float dx = V[b].x - V[a].x, dy = V[b].y - V[a].y, n = fmaxf(fabsf(dx), fabsf(dy));

    for (int i = 0; i <= (int)n; i++) {
        float f = n > 0 ? (float)i / n : 0;
        int x = (int)(V[a].x + dx * f), y = (int)(V[a].y + dy * f);
        const int wide = aa ? AA : 1; /* else the mean makes it dark */
        for (int k = 0; k < wide * wide; k++) {
            const int px = x + k % wide, py = y + k / wide;
            if (px >= 0 && px < W && py >= y0 && py < y1)
                dot_at(px, py, c);
        }
    }
}

/* ---- ray marching: no triangles, a formula for the distance -------------- */

static v3 ball_at, ring_at;
static struct turn ring_turn;

static float smin(float a, float b, float k) /* runs together like drops */
{
    float h = fmaxf(k - fabsf(a - b), 0) / k;
    return fminf(a, b) - h * h * k / 4;
}

static float dist(v3 p)
{
    v3 b = sub(p, ball_at), q = apply(&ring_turn, sub(p, ring_at));
    float db = sqrtf(dot(b, b)) - 0.55f;
    float l = sqrtf(q.x * q.x + q.y * q.y) - 0.95f;
    float dr = sqrtf(l * l + q.z * q.z) - 0.27f;
    return fminf(smin(db, dr, 0.5f), p.y + 1.2f);
}

static float march(v3 from, v3 dir, float max)
{
    float t = 0.02f;

    for (int i = 0; i < 64 && t < max; i++) {
        float d = dist(add(from, mul(dir, t)));
        if (d < 0.004f)
            return t;
        t += d;
    }
    return -1;
}

static v3 sky(v3 d)
{
    float f = d.y > 0 ? d.y : 0;
    return (v3){ 120 - 90 * f, 160 - 80 * f, 210 - 40 * f };
}

static v3 shade(v3 p, v3 dir, v3 *normal, float *mirror)
{
    const float e = 0.01f, d0 = dist(p);
    v3 n = unit((v3){ dist((v3){ p.x + e, p.y, p.z }) - d0, dist((v3){ p.x, p.y + e, p.z }) - d0,
                      dist((v3){ p.x, p.y, p.z + e }) - d0 });
    bool floor_ = p.y < -1.19f;
    v3 c = floor_ ? (((int)floorf(p.x) + (int)floorf(p.z)) & 1 ? (v3){ 70, 75, 90 } : (v3){ 205, 205, 210 })
                  : (v3){ 255, 120, 60 };
    float l = dot(n, sun);

    if (l > 0 && march(add(p, mul(n, 0.06f)), sun, 6) > 0)
        l *= 0.15f; /* in the shadow */
    float g = dot(n, unit(sub(sun, dir)));
    float spec = !floor_ && l > 0.2f && g > 0 ? powf(g, 50) * 200 : 0;
    *normal = n;
    *mirror = floor_ ? 0.25f : 0.3f;
    return add(mul(c, 0.2f + 0.8f * (l > 0 ? l : 0)), (v3){ spec, spec, spec });
}

static void march_row(int y)
{
    const v3 eye = { 0, 0.25f, -4.0f };

    for (int x = 0; x < W; x++) {
        v3 dir = unit((v3){ ((float)x - W / 2 + 0.5f) / focal, (H / 2 - (float)y - 0.5f) / focal, 1 });
        v3 c = sky(dir), n;
        float m, t = march(eye, dir, 14);
        if (t > 0) {
            v3 p = add(eye, mul(dir, t));
            v3 s = shade(p, dir, &n, &m);
            /* one reflection */
            v3 r = sub(dir, mul(n, 2 * dot(dir, n))), from = add(p, mul(n, 0.02f)), rc = sky(r), n2;
            float m2, t2 = march(from, r, 8);
            if (t2 > 0)
                rc = shade(add(from, mul(r, t2)), r, &n2, &m2);
            s = add(mul(s, 1 - m), mul(rc, m));
            float fog = t / 14;
            c = add(mul(s, 1 - fog * fog), mul(c, fog * fog));
        }
        dot_at(x, y, c);
    }
}

/* ---- one half of the picture -------------------------------------------- */

static void draw_rows(int y0, int y1)
{
    if (mode == M_MARCH) {
        for (int y = y0; y < y1; y++)
            march_row(y);
        return;
    }
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < W; x++) {
            out[y * W + x] = (struct r3_rgb){ 6, (uint8_t)(8 + 12 * y / H), (uint8_t)(22 + 31 * y / H), 255 };
            zbuf[y][x] = 0;
        }
    if (mode == M_WIRE) {
        for (int i = 0; i < n_t; i += 2) { /* a side of the cube is two triangles */
            const v3 c = palette[i / 2 % 6];
            line(Tri[i].a, Tri[i].b, c, y0, y1);
            line(Tri[i].a, Tri[i].c, c, y0, y1);
            line(Tri[i + 1].c, Tri[i + 1].a, c, y0, y1);
            line(Tri[i + 1].c, Tri[i + 1].b, c, y0, y1);
        }
        return;
    }
    for (int i = 0; i < n_t; i++)
        triangle(i, y0, y1);
}

/* lines y0 to y1 of the picture that is shown */
static void half(int y0, int y1)
{
    if (!aa) {
        draw_rows(y0, y1);
        return;
    }
    draw_rows(AA * y0, AA * y1);
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < R3_W; x++) {
            unsigned a[3] = { 0, 0, 0 };
            for (int j = 0; j < AA; j++)
                for (int i = 0; i < AA; i++) {
                    const struct r3_rgb *q = &big[(AA * y + j) * AA * R3_W + AA * x + i];
                    a[0] += q->r;
                    a[1] += q->g;
                    a[2] += q->b;
                }
            shown[y * R3_W + x] = (struct r3_rgb){ (uint8_t)(a[0] / (AA * AA)), (uint8_t)(a[1] / (AA * AA)),
                                                   (uint8_t)(a[2] / (AA * AA)), 255 };
        }
}

/* ---- threads ------------------------------------------------------------- */

static pthread_t thr[3];
static int n_thr;
static pthread_barrier_t go, ready;
static atomic_bool run;

static void *second_half(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_barrier_wait(&go);
        if (!atomic_load(&run))
            return NULL;
        half(R3_H / 2, R3_H);
        pthread_barrier_wait(&ready);
    }
}

/* only when a core has nothing else to do */
static void *burn(void *arg)
{
    struct sched_param sp = { 0 };
    float a[1024];

    (void)arg;
    pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
    for (int i = 0; i < 1024; i++)
        a[i] = 1.0f + (float)i * 1e-4f;
    while (atomic_load_explicit(&run, memory_order_relaxed))
        for (int r = 0; r < 200; r++)
            for (int i = 0; i < 1024; i++)
                a[i] = a[i] * 0.999f + 0.0011f;
    volatile float sink = a[5]; /* so that the loop stays */
    (void)sink;
    return NULL;
}

bool r3_start(void)
{
    if (!cube.nv) {
        make_cube();
        make_tube(&torus, 40, 16, 0.5f, ring, 4, 1);
        make_tube(&knot, 150, 12, 0.24f, knot_curve, 6, 1);
    }
    pthread_barrier_init(&go, NULL, 2);
    pthread_barrier_init(&ready, NULL, 2);
    atomic_store(&run, true);
    n_thr = 0;
    if (pthread_create(&thr[0], NULL, second_half, NULL) != 0)
        return false;
    n_thr = 1;
    for (int i = 0; i < 2; i++)
        if (pthread_create(&thr[n_thr], NULL, burn, NULL) == 0)
            n_thr++;
    return true;
}

void r3_stop(void)
{
    if (!n_thr)
        return;
    atomic_store(&run, false);
    pthread_barrier_wait(&go);
    for (int i = 0; i < n_thr; i++)
        pthread_join(thr[i], NULL);
    n_thr = 0;
    pthread_barrier_destroy(&go);
    pthread_barrier_destroy(&ready);
}

const char *r3_name(int scene)
{
    static const char *const n[R3_SCENES] = { "wire", "flat", "smooth", "tiles", "27 cubes", "knot", "rays" };
    return n[scene];
}

double r3_draw(int scene, bool smooth, double t, struct r3_rgb *o)
{
    struct timespec a, b;

    clock_gettime(CLOCK_MONOTONIC, &a);
    now = (float)fmod(t, 3600);
    aa = smooth;
    W = (aa ? AA : 1) * R3_W;
    H = (aa ? AA : 1) * R3_H;
    focal = aa ? AA * 110.0f : 110;
    shown = o;
    out = aa ? big : o;
    n_v = n_t = 0;
    const struct turn r = turned(now * 0.9f, now * 0.6f);
    const v3 mid = { 0, 0, 4.6f };
    switch (scene) {
    case 0: mode = M_WIRE; put(&cube, &r, 1.05f, mid, -1); break;
    case 1: mode = M_FLAT; put(&cube, &r, 1.05f, mid, -1); break;
    case 2: mode = M_GOURAUD; put(&torus, &r, 1, mid, 0); break;
    case 3: mode = M_TEX; put(&torus, &r, 1, mid, 1); break;
    case 4:
        mode = M_TEX;
        for (int i = 0; i < 27; i++) {
            v3 p = { (float)(i % 3 - 1), (float)(i / 3 % 3 - 1), (float)(i / 9 - 1) };
            float s = 1.0f + 0.25f * sinf(now * 1.5f);
            put(&cube, &r, 0.3f, add(apply(&r, mul(p, s)), (v3){ 0, 0, 5.2f }), i % 6);
        }
        break;
    case 5: mode = M_PHONG; put(&knot, &r, 0.95f, mid, 0); break;
    default:
        mode = M_MARCH;
        ring_turn = turned(now * 0.8f, now * 0.5f);
        ring_at = (v3){ 0, 0.05f, 0 };
        ball_at = (v3){ 1.1f * sinf(now * 1.1f), 0.5f * sinf(now * 1.7f), 1.1f * cosf(now * 1.1f) };
        break;
    }
    pthread_barrier_wait(&go);
    half(0, R3_H / 2);
    pthread_barrier_wait(&ready);
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) * 1e-6;
}
