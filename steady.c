/* Stabilization: how far the whole picture moved since the last one, and the shift of the view that hides it.
 * Only arithmetic, on small grey pictures. It corrects shifts and roll (turning around the line of sight). */
#include "common.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK 16
#define COARSE 4                 /* a first look at the whole picture, this much smaller, */
#define REACH 7                  /* finds moves of up to this many of its pixels: 28 of about 480 across */
#define SEARCH 5                 /* then each block is looked for this far around it */
#define CLOSE .35                /* pixels within which two movements are the same */
#define STEP 32                  /* one block every so many pixels */
#define DETAIL 800               /* less than this is a plain wall, or a line that hides movement along it */
#define SETTLE 1.5               /* seconds in which the view gives in to a lasting move */

struct vec { double x, y; };
struct block { double x, y, dx, dy; };                 /* from the middle of the picture */

static int difference(const uint8_t *a, const uint8_t *b, int stride)
{
    int s = 0;
    for (int y = 0; y < BLOCK; y++, a += stride, b += stride) for (int x = 0; x < BLOCK; x++) s += abs(a[x] - b[x]);
    return s;
}

/* Where the block at a went in the picture of b: whole pixels by search, then the fraction from the slopes. */
static bool track(const uint8_t *a, const uint8_t *b, int stride, struct vec *out)
{
    float gx[BLOCK * BLOCK], gy[BLOCK * BLOCK], mx = 0, my = 0, xx = 0, yy = 0, xy = 0;
    for (int i = 0; i < BLOCK * BLOCK; i++) {
        const uint8_t *p = a + i / BLOCK * stride + i % BLOCK;
        mx += gx[i] = (p[1] - p[-1]) / 2.f; my += gy[i] = (p[stride] - p[-stride]) / 2.f;
    }
    mx /= BLOCK * BLOCK; my /= BLOCK * BLOCK;
    for (int i = 0; i < BLOCK * BLOCK; i++) {
        gx[i] -= mx; gy[i] -= my; xx += gx[i] * gx[i]; yy += gy[i] * gy[i]; xy += gx[i] * gy[i];
    }
    if ((xx + yy) / 2 - sqrtf((xx - yy) * (xx - yy) / 4 + xy * xy) < DETAIL) return false;

    int best = difference(a, b, stride), bx = 0, by = 0;
    for (int y = -SEARCH; y <= SEARCH; y++) for (int x = -SEARCH; x <= SEARCH; x++) {
        const int d = difference(a, b + y * stride + x, stride);
        if (d < best) { best = d; bx = x; by = y; }
    }
    if (abs(bx) == SEARCH || abs(by) == SEARCH) return false;
    double ex = 0, ey = 0; const double det = (double)xx * yy - (double)xy * xy;
    for (int round = 0; round < 3; round++) {
        const int fx = floor(ex), fy = floor(ey); const float u = ex - fx, v = ey - fy;
        const uint8_t *q = b + (by + fy) * stride + bx + fx; float sx = 0, sy = 0;
        for (int i = 0; i < BLOCK * BLOCK; i++) {      /* the slopes have no mean, so brightness doesn't matter */
            const uint8_t *p = q + i / BLOCK * stride + i % BLOCK;
            const float d = a[i / BLOCK * stride + i % BLOCK]
                - ((p[0] * (1 - u) + p[1] * u) * (1 - v) + (p[stride] * (1 - u) + p[stride + 1] * u) * v);
            sx += gx[i] * d; sy += gy[i] * d;
        }
        ex += (yy * sx - xy * sy) / det; ey += (xx * sy - xy * sx) / det;
        if (!(fabs(ex) < 1.5 && fabs(ey) < 1.5)) return false;
    }
    *out = (struct vec){ bx + ex, by + ey };
    return true;
}

/* How far the whole picture moved, roughly, in steps of COARSE pixels. */
static struct vec glance(const uint8_t *before, const uint8_t *now, int w, int h, bool (*skip)(void *, double, double), void *arg)
{
    const int cw = w / COARSE, ch = h / COARSE; struct vec best = { 0, 0 };
    uint8_t *a = malloc((size_t)cw * ch * 3), *b = a + (size_t)cw * ch, *use = b + (size_t)cw * ch;
    if (!a || cw <= 2 * REACH + 4 || ch <= 2 * REACH + 4) { free(a); return best; }
    for (int y = 0; y < ch; y++) for (int x = 0; x < cw; x++) {
        int p = 0, q = 0;
        for (int i = 0; i < COARSE; i++) for (int k = 0; k < COARSE; k++) {
            const size_t o = (size_t)(y * COARSE + i) * w + x * COARSE + k; p += before[o]; q += now[o];
        }
        const size_t o = (size_t)y * cw + x; a[o] = p / (COARSE * COARSE); b[o] = q / (COARSE * COARSE);
        if (x % 4 || y % 4) use[o] = use[(size_t)(y & ~3) * cw + (x & ~3)];
        else use[o] = skip && skip(arg, (x + 2.) / cw, (y + 2.) / ch) ? 0 : 255;
    }
    long least = -1;
    for (int my = -REACH; my <= REACH; my++) for (int mx = -REACH; mx <= REACH; mx++) {
        long d = 0;
        for (int y = REACH; y < ch - REACH; y++) {
            const uint8_t *p = a + (size_t)y * cw, *q = b + (size_t)(y + my) * cw + mx, *u = use + (size_t)y * cw; int r = 0;
            for (int x = REACH; x < cw - REACH; x++) r += abs(p[x] - q[x]) & u[x];
            d += r;
        }
        d += d / 200 * (abs(mx) + abs(my)) / 4;        /* when in doubt, it moved less */
        if (least < 0 || d < least) { least = d; best = (struct vec){ mx * COARSE, my * COARSE }; }
    }
    free(a);
    return best;
}

/* A movement of the whole picture: shift, roll and a little zoom (somebody walking towards it, or refocusing). */
struct model { double x, y, roll, zoom; };
static bool agrees(const struct model *m, const struct block *b)
{
    return fabs(m->x - m->roll * b->y + m->zoom * b->x - b->dx) < CLOSE && fabs(m->y + m->roll * b->x + m->zoom * b->y - b->dy) < CLOSE;
}
static int count(const struct model *m, const struct block *b, int n)
{
    int c = 0; for (int i = 0; i < n; i++) c += agrees(m, &b[i]); return c;
}

/* The one that fits these blocks best. */
static struct model fit(const struct model *like, const struct block *b, int n)
{
    double k = 0, x = 0, y = 0, dx = 0, dy = 0, rr = 0, roll = 0, zoom = 0;
    for (int i = 0; i < n; i++) if (agrees(like, &b[i])) { k++; x += b[i].x; y += b[i].y; dx += b[i].dx; dy += b[i].dy; }
    if (!k) return *like;
    x /= k; y /= k; dx /= k; dy /= k;
    for (int i = 0; i < n; i++) if (agrees(like, &b[i])) {
        const double px = b[i].x - x, py = b[i].y - y, qx = b[i].dx - dx, qy = b[i].dy - dy;
        rr += px * px + py * py; roll += px * qy - py * qx; zoom += px * qx + py * qy;
    }
    if (k < 8 || rr < k * 40 * 40) roll = zoom = 0; else { roll /= rr; zoom /= rr; }        /* too close together to tell */
    return (struct model){ dx + roll * y - zoom * x, dy - roll * x - zoom * y, roll, zoom };
}

static bool measure(const uint8_t *before, const uint8_t *now, int w, int h, struct vec from,
                    bool (*skip)(void *, double, double), void *arg, struct motion *out)
{
    enum { MAX = 512, EDGE = SEARCH + 3 }; static _Thread_local struct block b[MAX]; int n = 0;
    const int fx = from.x, fy = from.y;
    for (int y = EDGE; y + BLOCK + EDGE <= h; y += STEP)
        for (int x = EDGE; x + BLOCK + EDGE <= w && n < MAX; x += STEP) {
            if (x + fx < EDGE || y + fy < EDGE || x + fx + BLOCK + EDGE > w || y + fy + BLOCK + EDGE > h) continue;
            if (skip && skip(arg, (x + BLOCK / 2.) / w, (y + BLOCK / 2.) / h)) continue;
            struct vec v;
            if (track(before + (size_t)y * w + x, now + (size_t)(y + fy) * w + x + fx, w, &v))
                b[n++] = (struct block){ x + BLOCK / 2. - w / 2., y + BLOCK / 2. - h / 2., fx + v.x, fy + v.y };
        }
    /* Try what every block says by itself, and what pairs of them say, and keep what most agree with. */
    struct model best = {0}; int most = 0;
    for (int i = 0; i < n; i++) for (int t = 0; t < 5; t++) {
        struct model m = { b[i].dx, b[i].dy, 0, 0 };
        if (t) {
            const struct block *k = &b[(i + n * t / 5 + t) % n];
            const double px = k->x - b[i].x, py = k->y - b[i].y, qx = k->dx - b[i].dx, qy = k->dy - b[i].dy, rr = px * px + py * py;
            if (rr < 80 * 80) continue;
            m.roll = (px * qy - py * qx) / rr; m.zoom = (px * qx + py * qy) / rr;
            if (fabs(m.roll) > .05 || fabs(m.zoom) > .05) continue;
            m.x += m.roll * b[i].y - m.zoom * b[i].x; m.y -= m.roll * b[i].x + m.zoom * b[i].y;
        }
        const int c = count(&m, b, n);
        if (c > most) { most = c; best = m; }
    }
    if (most < 4 || most * 10 < n * 3) return false;
    best = fit(&best, b, n); best = fit(&best, b, n);
    /* A shaking camera moves everything. If much stands still against that, something large moved in front of it. */
    int still = 0;
    for (int i = 0; i < n; i++) still += fabs(b[i].dx) < .15 && fabs(b[i].dy) < .15 && !agrees(&best, &b[i]);
    if (still * 4 < n) *out = (struct motion){ best.x, best.y, best.roll };
    return true;
}

/* The movement most of the background shares: pixels at the middle, and roll in radians, clockwise.
 * skip says where people are: they move by themselves. */
bool picture_moved(const uint8_t *before, const uint8_t *now, int w, int h,
                   bool (*skip)(void *, double, double), void *arg, struct motion *out)
{
    *out = (struct motion){0};
    const struct vec g = glance(before, now, w, h, skip, arg);
    if (measure(before, now, w, h, g, skip, arg, out)) return true;
    return (g.x || g.y) && measure(before, now, w, h, (struct vec){ 0, 0 }, skip, arg, out);
}

/* Add a movement (in fractions of the picture) to the one that hides it; it fades, so real moves win. */
void steady_shift(struct motion *s, struct motion m, double dt)
{
    const double keep = exp(-dt / SETTLE);
    s->x = (s->x + m.x) * keep; s->y = (s->y + m.y) * keep;
    s->roll = fmax(-STEADY_ROLL, fmin(STEADY_ROLL, (s->roll + m.roll) * keep));
}

/* Leave a margin around the view to move in, and shift it as far as the picture goes. */
struct box steady_view(struct box v, struct motion *s, double src_aspect)
{
    const double m = STEADY_MARGIN, room = 1 - 2 * m, k = fmin(1, fmin(room / v.w, room / v.h));
    const double w = v.w * k, h = v.h * k;
    const double x = fmax(m, fmin(1 - m - w, v.x + (v.w - w) / 2)) + w / 2, y = fmax(m, fmin(1 - m - h, v.y + (v.h - h) / 2)) + h / 2;
    /* a turned view reaches a little further */
    const double t = fabs(sin(s->roll)), ex = fmin(.5, w / 2 + t * h / 2 / src_aspect), ey = fmin(.5, h / 2 + t * w / 2 * src_aspect);
    s->x = fmax(ex, fmin(1 - ex, x + s->x)) - x; s->y = fmax(ey, fmin(1 - ey, y + s->y)) - y;
    return (struct box){ x + s->x - w / 2, y + s->y - h / 2, w, h };
}
