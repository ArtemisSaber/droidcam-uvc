/* Shared between the two halves of droidcam-uvc.
 *
 *   USB side   (usb.c)   holds the virtual USB port. Anyone controlling that port can plug any
 *                        device into this PC, so this side never parses data from outside:
 *                        it copies finished pictures of a checked length and nothing else.
 *   phone side (phone.c) talks to the phone and the settings window and decodes JPEGs.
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
#define NSIZES 3
#define NYUYV 2                  /* uncompressed is offered for the first two only */
static const struct { int w, h; } sizes[NSIZES] = { {1280, 720}, {640, 480}, {1920, 1080} };

struct job_msg { uint32_t gen; uint8_t streaming, fmt, size, fps; };
#define NRATES 4
static const int rates[NRATES] = { 60, 30, 24, 15 };      /* frames per second, fastest first */
#ifndef VHCI
#define VHCI "/sys/devices/platform/vhci_hcd.0/"
#endif
#define ANY_SIZE -1              /* offer every size and let the application choose */
/* phone -> USB side: offer just sizes[only] (or ANY_SIZE), and just this frame rate (or 0 for any) */
struct mode_msg { int32_t only, fps; };
struct frame_hdr { uint32_t gen, len; };       /* followed by len bytes of picture */

void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
_Noreturn void die(const char *what);
bool recv_all(int fd, void *buf, size_t n);

void usb_open(void);                           /* open the virtual port; needs access to it */
void usb_prepare(int jobs);                    /* attach the camera to it */
_Noreturn void usb_run(int jobs, int frames);
int control_socket(const char *dir, uid_t owner);
_Noreturn void phone_run(int jobs, int frames, int control, const char *conf, int port);

struct ids { uid_t uid; gid_t gid; };
struct ids lookup_user(const char *name);
void drop_to(struct ids id);
void lock_down(void);                          /* the part of drop_to that needs no root */
void sandbox_usb(void);
void sandbox_phone(void);
