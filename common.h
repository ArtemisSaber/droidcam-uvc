/* Shared between the two halves of droidcam-uvc.
 *
 *   USB side   (usb.c)   holds the virtual USB port. Anyone controlling that port can plug any
 *                        device into this PC, so this side never parses data from outside:
 *                        it copies finished pictures of a checked length and nothing else.
 *   phone side (phone.c) talks to the phone and the settings window, decodes JPEGs and finds faces.
 *                        It never has a descriptor for the USB port.
 *
 * They are separate processes with separate users and separate seccomp filters (sandbox.c),
 * connected by two sockets: jobs (what is wanted, and which sizes to offer) and frames (pictures).
 *
 * droidcam-pipewire (pipewire.c) runs the same phone side without root: it offers a PipeWire camera
 * in place of the USB one, so there is no port to protect and both processes run as the user.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum { FMT_MJPEG = 1, FMT_YUYV = 2 };
#define NWIDE 3
#define NSIZES (2 * NWIDE)       /* each also upright, in the same order, for a picture turned a quarter turn */
#define NYUYV 2                  /* uncompressed is offered for the first two of each only */
static const struct { int w, h; } sizes[NSIZES] = { {1280, 720}, {640, 480}, {1920, 1080}, {720, 1280}, {480, 640}, {1080, 1920} };
#define LARGEST 2

struct job_msg { uint32_t gen; uint8_t streaming, fmt, size, fps; };
#define NRATES 4
static const int rates[NRATES] = { 60, 30, 24, 15 };      /* frames per second, fastest first */
#ifndef VHCI
#define VHCI "/sys/devices/platform/vhci_hcd.0/"
#endif
#define ANY_SIZE -1              /* offer every size and let the application choose */
#define UP_TO_720P -2            /* every size but the largest, for center stage */
static inline bool offered(int only, bool tall, int size)
{
    const int s = size % NWIDE;
    return tall == (size >= NWIDE) && (only == ANY_SIZE || only == s || (only == UP_TO_720P && s != LARGEST));
}
/* The offered size most like this one. */
static inline int like_size(int only, bool tall, int size)
{
    const int s = size % NWIDE + tall * NWIDE;
    return offered(only, tall, s) ? s : (only < 0 ? 0 : only) + tall * NWIDE;
}
/* phone -> USB side: offer just sizes[only] (or ANY_SIZE, UP_TO_720P), upright if tall, and just this frame
 * rate (or 0 for any) */
struct mode_msg { int32_t only, fps, tall; };
struct frame_hdr { uint32_t gen, len; };       /* followed by len bytes of picture */

void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
__attribute__((noreturn)) void die(const char *what);
bool recv_all(int fd, void *buf, size_t n);

void usb_open(void);                           /* open the virtual port; needs access to it */
void usb_prepare(int jobs);                    /* attach the camera to it */
__attribute__((noreturn)) void usb_run(int jobs, int frames);
int control_socket(const char *dir, uid_t owner);
__attribute__((noreturn)) void phone_run(int jobs, int frames, int control, const char *conf, int port);

/* Center stage: face.cpp finds the faces, center.c decides what part of the picture to show.
 * All in fractions of the upright picture. */
struct box { double x, y, w, h; };
struct framing {                               /* where the view is, how fast it moves, where it goes */
    double x, y, h, vx, vy, vh, gx, gy, gh, closer; bool started;
};
int find_faces(uint8_t *bgr, int w, int h, struct box *out, int max, double *sure);
struct box frame_faces(const struct box *faces, int n, double src_aspect, double out_aspect);
struct box follow(struct framing *f, struct box want, double src_aspect, double out_aspect, double dt);

/* Auto-rotate: faces are also found sideways and upside down, but with less certainty than upright. */
struct turning { double sum[4]; int to, times; };      /* what the last checks said */
int better_turn(struct turning *t, const double sure[4], int now);

/* Stabilization: steady.c measures how the picture shakes and shifts the view along with it. */
#define STEADY_MARGIN .05        /* of the picture, on every side */
#define STEADY_ROLL .04          /* radians, a bit over 2 degrees */
struct motion { double x, y, roll; };
bool picture_moved(const uint8_t *before, const uint8_t *now, int w, int h,
                   bool (*skip)(void *, double, double), void *arg, struct motion *out);
void steady_shift(struct motion *s, struct motion m, double dt);
struct box steady_view(struct box v, struct motion *s, double src_aspect);

struct ids { uid_t uid; gid_t gid; };
struct ids lookup_user(const char *name);
void drop_to(struct ids id);
void lock_down(void);                          /* the part of drop_to that needs no root */
void sandbox_usb(void);
void sandbox_phone(void);
