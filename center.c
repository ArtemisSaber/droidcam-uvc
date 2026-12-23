/* Center stage: which part of the picture to show, and how to move there without it being noticed.
 * Only arithmetic, on fractions of the upright picture. Heights are fractions of its height. */
#include "common.h"
#include <math.h>

#define HEADROOM 2.4             /* height of the view, in faces */
#define WIDEST .75               /* but no more than this for somebody close by: without some zoom it can't follow */
#define TIGHTEST 1.25            /* and never less than this, in faces */
#define MAX_ZOOM 2.0
#define SMALLEST 0.4             /* faces smaller than this part of the largest are people in the background */
#define EASE 3.5                 /* speed of the camera move, 1/s: it takes about a second */
#define EASE_ZOOM 2.5
#define ZOOM_IN_AFTER 2.0        /* seconds; zooming out to include somebody happens at once */

static double clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The view of height h around a centre, moved to lie inside the picture. */
static struct box view_at(double x, double y, double h, double src_aspect, double out_aspect)
{
    const double top = fmin(1, src_aspect / out_aspect);
    h = clamp(h, top / MAX_ZOOM, top);
    const double w = fmin(1, h * out_aspect / src_aspect);
    return (struct box){ clamp(x - w / 2, 0, 1 - w), clamp(y - h / 2, 0, 1 - h), w, h };
}

struct box frame_faces(const struct box *f, int n, double src_aspect, double out_aspect)
{
    double big = 0, x0 = 1, y0 = 1, x1 = 0, y1 = 0;
    for (int i = 0; i < n; i++) big = fmax(big, f[i].h);
    if (big <= 0) return view_at(.5, .5, 1, src_aspect, out_aspect);        /* nobody: everything */
    for (int i = 0; i < n; i++) {
        if (f[i].h < big * SMALLEST) continue;
        x0 = fmin(x0, f[i].x); x1 = fmax(x1, f[i].x + f[i].w);
        y0 = fmin(y0, f[i].y); y1 = fmax(y1, f[i].y + f[i].h);
    }
    const double side = big * fmin(1, out_aspect * .6);                     /* space on both sides: a face, less in an upright view */
    const double wide = ((x1 - x0) * src_aspect + 2 * side) / out_aspect;
    const double top = fmin(1, src_aspect / out_aspect);
    const double one = fmax(fmin(big * HEADROOM, top * WIDEST), big * TIGHTEST);
    const double h = fmax(wide, y1 - y0 - big + one);
    const struct box v = view_at(.5, .5, h, src_aspect, out_aspect);        /* for the height it really gets */
    return view_at((x0 + x1) / 2, (y0 + y1) / 2 + v.h * .08, h, src_aspect, out_aspect);     /* eyes above the middle */
}

/* A critically damped spring: starts and stops gently, never overshoots, and any dt is stable. */
static void ease(double *x, double *v, double goal, double speed, double dt)
{
    const double d = *x - goal, t = (*v + speed * d) * dt, e = exp(-speed * dt);
    *v = (*v - speed * t) * e; *x = goal + (d + t) * e;
}

struct box follow(struct framing *f, struct box want, double src_aspect, double out_aspect, double dt)
{
    const double wx = want.x + want.w / 2, wy = want.y + want.h / 2;
    if (!f->started) {                                 /* begin with everything, then move in */
        const struct box all = view_at(.5, .5, 1, src_aspect, out_aspect);
        *f = (struct framing){ .started = true, .x = .5, .y = .5, .h = all.h, .gx = .5, .gy = .5, .gh = all.h };
    }
    double wh = want.h;
    if (wh < f->gh * .8) { f->closer += dt; if (f->closer < ZOOM_IN_AFTER) wh = f->gh; } else f->closer = 0;
    /* Small movements are ignored, or the picture would sway along with every nod. */
    if (fabs(wx - f->gx) > want.w * .08 || fabs(wy - f->gy) > want.h * .1 || fabs(wh - f->gh) > f->gh * .2) {
        f->gx = wx; f->gy = wy; f->gh = wh;
    }
    ease(&f->x, &f->vx, f->gx, EASE, dt); ease(&f->y, &f->vy, f->gy, EASE, dt); ease(&f->h, &f->vh, f->gh, EASE_ZOOM, dt);
    return view_at(f->x, f->y, f->h, src_aspect, out_aspect);
}

/* Given how sure the detector is of a face with the picture turned by 0, 90, 180 and 270 degrees, the turn to use.
 * It only changes after several checks in a row agree, so a tilted head or one odd picture doesn't matter. */
#define TURN_CHECKS 3
#define TURN_SURE .7
#define TURN_MARGIN .06          /* a face that is upright scores about .9, turned at most .85 */
int better_turn(struct turning *t, const double sure[4], int now)
{
    int best = 0;
    for (int i = 1; i < 4; i++) if (sure[i] > sure[best]) best = i;
    if (best * 90 == now || sure[best] < TURN_SURE) { *t = (struct turning){0}; return now; }
    if (t->times && t->to != best) *t = (struct turning){0};
    t->to = best; t->times++;
    for (int i = 0; i < 4; i++) t->sum[i] += sure[i];
    if (t->times < TURN_CHECKS) return now;
    const bool clear = (t->sum[best] - t->sum[now / 90]) / t->times >= TURN_MARGIN;
    *t = (struct turning){0};
    return clear ? best * 90 : now;
}
