/* USB side: emulates a UVC camera over the kernel's USB/IP virtual host controller. See common.h. */
#define _GNU_SOURCE
#include "common.h"
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/video.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define PAYLOAD 16384            /* one URB of uvcvideo at high speed: 32 * 512 */
#define EP_IN 0x81
#define INTERVAL(fps) (10000000 / (fps))               /* in 100 ns units */
#define MAX_FRAME (1920u * 1080 * 2)

static bool streaming;
static int want_fmt = FMT_MJPEG, want_size, want_fps = 30;
static uint32_t gen;             /* changes whenever an application starts or stops */
static uint8_t *slot; static size_t slot_len;          /* newest complete picture */
static int jobs_fd, usb_fd, attach_fd, detach_fd, status_fd, vport;

/* Which sizes are offered, in descriptor order: frame index i + 1 is sizes[offer[fmt][i]]. */
static int only = ANY_SIZE, noffer[3], offer[3][NSIZES]; static bool tall;
static int only_fps, noffer_fps, offer_fps[NRATES];    /* the same for frame rates; 0 = any */
static struct mode_msg next = { ANY_SIZE, 0, 0 };         /* applied once no application uses the camera */
static int64_t stopped_at;                             /* when the last one stopped, in ms */
#define SETTLE_MS 1000                                 /* applications often stop and restart at once */

static int64_t now_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void choose_sizes(void)
{
    noffer[FMT_MJPEG] = noffer[FMT_YUYV] = 0;
    for (int i = 0; i < NSIZES; i++) {
        if (!offered(only, tall, i)) continue;
        offer[FMT_MJPEG][noffer[FMT_MJPEG]++] = i;
        if (i % NWIDE < NYUYV) offer[FMT_YUYV][noffer[FMT_YUYV]++] = i;
    }
    noffer_fps = 0;
    for (int i = 0; i < NRATES; i++) if (!only_fps || only_fps == rates[i]) offer_fps[noffer_fps++] = rates[i];
}

/* The offered rate nearest to a frame interval; 30 if the application has no wish. */
static int nearest_fps(uint32_t interval)
{
    if (!interval) interval = INTERVAL(30);
    int best = offer_fps[0];
    for (int i = 1; i < noffer_fps; i++)
        if (llabs((int64_t)INTERVAL(offer_fps[i]) - interval) < llabs((int64_t)INTERVAL(best) - interval)) best = offer_fps[i];
    return best;
}

static void send_job(void)
{
    struct job_msg m = { gen, streaming, want_fmt, want_size, want_fps };
    if (send(jobs_fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT) != sizeof m) die("phone side not responding");
}

static void set_streaming(bool on)
{
    if (streaming == on) return;
    streaming = on; gen++; free(slot); slot = NULL;
    if (!on) stopped_at = now_ms();
    logmsg("camera %s (%s %dx%d)", on ? "in use" : "idle", want_fmt == FMT_MJPEG ? "MJPEG" : "YUYV",
           sizes[want_size].w, sizes[want_size].h);
    send_job();
}

/* ---------- USB descriptors ---------- */
static const uint8_t dev_desc[18] = {
    18, 1, 0x00, 0x02, 0xEF, 0x02, 0x01, 64,
    0x6b, 0x1d, 0x02, 0x01,          /* Linux Foundation webcam gadget */
    0x00, 0x01, 1, 2, 3, 1 };
static const uint8_t qual_desc[10] = { 10, 6, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 1, 0 };
static uint8_t cfg[512]; static int cfg_len;

static void put(const void *p, int n) { memcpy(cfg + cfg_len, p, n); cfg_len += n; }
#define PUT(...) do { const uint8_t b_[] = { __VA_ARGS__ }; put(b_, sizeof b_); } while (0)
#define LE16(v) (uint8_t)(v), (uint8_t)((v) >> 8)
#define LE32(v) (uint8_t)(v), (uint8_t)((v) >> 8), (uint8_t)((v) >> 16), (uint8_t)((uint32_t)(v) >> 24)

static void put_frame(int subtype, int idx, int w, int h)
{
    const uint32_t size = w * h * 2, lo = size * 8u * offer_fps[noffer_fps - 1], hi = size * 8u * offer_fps[0];
    _Static_assert(1920ull * 1080 * 2 * 8 * 60 <= UINT32_MAX, "bit rate field");
    PUT(26 + 4 * noffer_fps, 0x24, subtype, idx, 0, LE16(w), LE16(h), LE32(lo), LE32(hi), LE32(size),
        LE32(INTERVAL(nearest_fps(0))), noffer_fps);
    for (int i = 0; i < noffer_fps; i++) PUT(LE32(INTERVAL(offer_fps[i])));
}

static void build_config(void)
{
    const int nm = noffer[FMT_MJPEG], ny = noffer[FMT_YUYV];
    cfg_len = 0;
    PUT(9, 2, 0, 0, 2, 1, 0, 0x80, 50);
    PUT(8, 0x0B, 0, 2, 0x0E, 0x03, 0x00, 0);
    PUT(9, 4, 0, 0, 0, 0x0E, 0x01, 0x00, 0);                       /* VideoControl */
    PUT(13, 0x24, 1, LE16(0x0110), LE16(13 + 18 + 9), LE32(48000000), 1, 1);
    PUT(18, 0x24, 2, 1, LE16(0x0201), 0, 0, LE16(0), LE16(0), LE16(0), 3, 0, 0, 0);
    PUT(9, 0x24, 3, 2, LE16(0x0101), 0, 1, 0);
    PUT(9, 4, 1, 0, 1, 0x0E, 0x02, 0x00, 0);                       /* VideoStreaming, bulk */
    int hdr = cfg_len;
    if (ny) PUT(15, 0x24, 1, 2, 0, 0, EP_IN, 0, 2, 0, 0, 0, 1, 0, 0);
    else PUT(14, 0x24, 1, 1, 0, 0, EP_IN, 0, 2, 0, 0, 0, 1, 0);
    PUT(11, 0x24, 6, FMT_MJPEG, nm, 1, 1, 0, 0, 0, 0);
    for (int i = 0; i < nm; i++) put_frame(7, i + 1, sizes[offer[FMT_MJPEG][i]].w, sizes[offer[FMT_MJPEG][i]].h);
    PUT(6, 0x24, 0x0D, 1, 1, 4);
    if (ny) {
        PUT(27, 0x24, 4, FMT_YUYV, ny, 'Y','U','Y','2',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71,
            16, 1, 0, 0, 0, 0);
        for (int i = 0; i < ny; i++) put_frame(5, i + 1, sizes[offer[FMT_YUYV][i]].w, sizes[offer[FMT_YUYV][i]].h);
        PUT(6, 0x24, 0x0D, 1, 1, 4);
    }
    int vs = cfg_len - hdr; cfg[hdr + 4] = vs; cfg[hdr + 5] = vs >> 8;
    PUT(7, 5, EP_IN, 2, LE16(512), 0);
    cfg[2] = cfg_len; cfg[3] = cfg_len >> 8;
}

/* ---------- UVC probe/commit ---------- */
static struct uvc_streaming_control probe;
#define PROBE_LEN 34             /* UVC 1.1 */

static void fix_probe(struct uvc_streaming_control *c)
{
    if (c->bFormatIndex != FMT_YUYV || !noffer[FMT_YUYV]) c->bFormatIndex = FMT_MJPEG;
    if (c->bFrameIndex < 1 || c->bFrameIndex > noffer[c->bFormatIndex]) c->bFrameIndex = 1;
    const int s = offer[c->bFormatIndex][c->bFrameIndex - 1];
    c->dwFrameInterval = htole32(INTERVAL(nearest_fps(le32toh(c->dwFrameInterval))));
    c->dwMaxVideoFrameSize = htole32(sizes[s].w * sizes[s].h * 2);
    c->dwMaxPayloadTransferSize = htole32(PAYLOAD);
    c->dwClockFrequency = htole32(48000000);
    c->bmFramingInfo = 3; c->bPreferedVersion = c->bMinVersion = c->bMaxVersion = 1;
}

static int string_desc(int idx, uint8_t *out)
{
    static const char *s[] = { NULL, "DroidCam", "DroidCam Phone Camera", "droidcam-uvc" };
    if (idx == 0) { memcpy(out, (uint8_t[]){ 4, 3, 0x09, 0x04 }, 4); return 4; }
    if (idx > 3) return -EPIPE;
    int n = strlen(s[idx]); out[0] = 2 + 2 * n; out[1] = 3;
    for (int i = 0; i < n; i++) { out[2 + 2*i] = s[idx][i]; out[3 + 2*i] = 0; }
    return 2 + 2 * n;
}

/* Returns bytes placed in buf (IN), 0 (OUT ok), or -EPIPE to stall. */
static int control(const uint8_t *s, uint8_t *buf, int outlen)
{
    int type = s[0], req = s[1], val = s[2] | s[3] << 8, idx = s[4] | s[5] << 8;
    switch (type << 8 | req) {
    case 0x8006:
        switch (val >> 8) {
        case 1: memcpy(buf, dev_desc, 18); return 18;
        case 2: memcpy(buf, cfg, cfg_len); return cfg_len;
        case 3: return string_desc(val & 255, buf);
        case 6: memcpy(buf, qual_desc, 10); return 10;
        }
        return -EPIPE;
    case 0x8008: buf[0] = 1; return 1;
    case 0x810A: buf[0] = 0; return 1;
    case 0x8000: case 0x8100: case 0x8200: buf[0] = buf[1] = 0; return 2;
    case 0x0005: case 0x0009: case 0x010B: case 0x0001: case 0x0003: return 0;
    case 0x0201: if ((idx & 255) == EP_IN) set_streaming(false); return 0;  /* uvcvideo's "stop" */
    }
    int iface = idx & 255, cs = val >> 8;
    if (iface == 1 && (cs == UVC_VS_PROBE_CONTROL || cs == UVC_VS_COMMIT_CONTROL)) {
        if (type == 0x21 && req == UVC_SET_CUR) {
            struct uvc_streaming_control c = probe;
            memcpy(&c, buf, outlen < PROBE_LEN ? outlen : PROBE_LEN);
            fix_probe(&c); probe = c;
            if (cs == UVC_VS_COMMIT_CONTROL) {
                set_streaming(false);
                want_fmt = c.bFormatIndex; want_size = offer[c.bFormatIndex][c.bFrameIndex - 1];
                want_fps = nearest_fps(le32toh(c.dwFrameInterval));
            }
            return 0;
        }
        if (type == 0xA1) switch (req) {
            case UVC_GET_INFO: buf[0] = 3; return 1;
            case UVC_GET_LEN: buf[0] = PROBE_LEN; buf[1] = 0; return 2;
            case UVC_GET_DEF: { struct uvc_streaming_control c = {0}; fix_probe(&c); memcpy(buf, &c, PROBE_LEN); return PROBE_LEN; }
            case UVC_GET_CUR: case UVC_GET_MIN: case UVC_GET_MAX: memcpy(buf, &probe, PROBE_LEN); return PROBE_LEN;
        }
    }
    if (type == 0xA1 && req == UVC_GET_CUR && iface == 0 && cs == UVC_VC_REQUEST_ERROR_CODE_CONTROL) {
        buf[0] = 6; return 1;    /* "invalid control" */
    }
    return -EPIPE;
}

/* ---------- USB/IP ---------- */
struct pdu {                     /* 48 bytes, big endian on the wire */
    uint32_t cmd, seq, devid, dir, ep;
    union {
        struct { uint32_t flags; int32_t len, start, npkt, interval; uint8_t setup[8]; } sub;
        struct { int32_t status, actual, start, npkt, errs; uint8_t pad[8]; } ret;
        struct { uint32_t seq; uint8_t pad[24]; } unl;
    } u;
} __attribute__((packed));
_Static_assert(sizeof(struct pdu) == 48, "usbip header size");

#define MAXPEND 64
static struct { uint32_t seq; int len; } pend[MAXPEND]; static int npend;

static void send_iov(int fd, struct iovec *v, int n)
{
    while (n) {
        struct msghdr m = { .msg_iov = v, .msg_iovlen = n };
        ssize_t r = sendmsg(fd, &m, MSG_NOSIGNAL);
        if (r < 0) { if (errno == EINTR) continue; die("virtual USB port closed"); }
        while (n && (size_t)r >= v->iov_len) { r -= v->iov_len; v++; n--; }
        if (n) { v->iov_base = (uint8_t *)v->iov_base + r; v->iov_len -= r; }
    }
}

static void reply(int fd, uint32_t seq, int status, int actual,
                  const void *a, size_t al, const void *b, size_t bl)
{
    struct pdu p = { .cmd = htobe32(3), .seq = htobe32(seq) };
    p.u.ret.status = htobe32(status); p.u.ret.actual = htobe32(actual);
    struct iovec v[3] = { { &p, sizeof p }, { (void *)a, al }, { (void *)b, bl } };
    send_iov(fd, v, 1 + (al > 0) + (bl > 0));
}

/* Hand queued URBs the next pieces of the current picture. One URB = one UVC payload. */
static void pump(int fd)
{
    static uint8_t *cur; static size_t len, off; static uint8_t fid; static uint32_t cur_gen;
    for (;;) {
        if (cur && (!streaming || cur_gen != gen)) { free(cur); cur = NULL; }
        if (streaming && !cur && slot && npend) {
            cur = slot; len = slot_len; off = 0; slot = NULL; cur_gen = gen; fid ^= 1;
        }
        if (!cur || !npend) return;
        int room = pend[0].len < PAYLOAD ? pend[0].len : PAYLOAD;
        uint32_t seq = pend[0].seq;
        memmove(pend, pend + 1, --npend * sizeof pend[0]);
        if (room < 3) { reply(fd, seq, 0, 0, NULL, 0, NULL, 0); continue; }
        size_t n = len - off; if (n > (size_t)room - 2) n = room - 2;
        bool eof = off + n == len;
        uint8_t h[2] = { 2, 0x80 | fid | (eof ? 2 : 0) };
        reply(fd, seq, 0, n + 2, h, 2, cur + off, n);
        off += n;
        if (eof) { free(cur); cur = NULL; }
    }
}

/* Take whatever the phone side has sent. Its data is only measured and copied, never interpreted. */
static void read_frames(int fd)
{
    static struct frame_hdr h; static size_t got; static uint8_t *buf;
    for (;;) {
        bool in_hdr = got < sizeof h;
        void *p = in_hdr ? (uint8_t *)&h + got : buf + (got - sizeof h);
        size_t want = in_hdr ? sizeof h - got : h.len - (got - sizeof h);
        ssize_t r = recv(fd, p, want, MSG_DONTWAIT);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) return;
        if (r <= 0) { logmsg("the phone side stopped"); exit(1); }
        got += r;
        if (got == sizeof h) {
            if (!h.len || h.len > MAX_FRAME) { logmsg("bad picture length %u from the phone side", h.len); exit(1); }
            if (!(buf = malloc(h.len))) die("malloc");
        }
        if (got < sizeof h || got < sizeof h + h.len) continue;
        size_t full = (size_t)sizes[want_size].w * sizes[want_size].h * 2;
        bool fits = want_fmt == FMT_YUYV ? h.len == full : h.len <= full;
        if (streaming && h.gen == gen && fits) { free(slot); slot = buf; slot_len = h.len; }
        else free(buf);
        buf = NULL; got = 0;
        return;                                        /* let the USB side have a turn */
    }
}

static void handle_pdu(int fd)
{
    struct pdu p; static uint8_t buf[65536];
    if (!recv_all(fd, &p, sizeof p)) { logmsg("virtual USB port was detached"); exit(1); }
    uint32_t seq = be32toh(p.seq), cmd = be32toh(p.cmd), ep = be32toh(p.ep);
    if (cmd == 2) {
        uint32_t victim = be32toh(p.u.unl.seq); int status = 0;
        for (int i = 0; i < npend; i++) if (pend[i].seq == victim) {
            memmove(pend + i, pend + i + 1, (--npend - i) * sizeof pend[0]); status = -ECONNRESET; break;
        }
        struct pdu r = { .cmd = htobe32(4), .seq = htobe32(seq) }; r.u.ret.status = htobe32(status);
        struct iovec v = { &r, sizeof r }; send_iov(fd, &v, 1);
        return;
    }
    if (cmd != 1) { logmsg("unexpected USB/IP command %u", cmd); exit(1); }
    int len = be32toh(p.u.sub.len); bool in = be32toh(p.dir) == 1;
    if (len < 0 || (!in && len > (int)sizeof buf)) { logmsg("bad transfer length %d", len); exit(1); }
    if (!in && len && !recv_all(fd, buf, len)) exit(1);
    if (ep == 0) {
        int r = control(p.u.sub.setup, buf, in ? 0 : len);
        if (r < 0) reply(fd, seq, r, 0, NULL, 0, NULL, 0);
        else if (in) { if (r > len) r = len; reply(fd, seq, 0, r, buf, r, NULL, 0); }
        else reply(fd, seq, 0, len, NULL, 0, NULL, 0);
    } else if (ep == (EP_IN & 15) && in && npend < MAXPEND) {
        pend[npend].seq = seq; pend[npend++].len = len;
        set_streaming(true);
    } else reply(fd, seq, -EPIPE, 0, NULL, 0, NULL, 0);
}

/* First free high-speed port, or -1. */
static int free_port(void)
{
    static char txt[4096];
    if (lseek(status_fd, 0, SEEK_SET) < 0) die("status");
    ssize_t n = read(status_fd, txt, sizeof txt - 1);
    if (n <= 0) die("status");
    txt[n] = 0;
    for (char *l = txt; l; l = strchr(l, '\n')) {
        int p, st; l += *l == '\n';
        if (sscanf(l, "hs %d %d", &p, &st) == 2 && st == 4) return p;
    }
    return -1;
}

static void plug_in(void)
{
    choose_sizes(); build_config(); memset(&probe, 0, sizeof probe); fix_probe(&probe);
    want_size = like_size(only, tall, want_size);      /* the preview follows the chosen size */
    int sv[2], bufsz = 1 << 20;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv)) die("socketpair");
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof bufsz);
    if ((vport = free_port()) < 0) { logmsg("no free virtual USB port"); exit(1); }
    char line[64]; int n = snprintf(line, sizeof line, "%d %d %d %d", vport, sv[1], 0x10002, 3 /* high speed */);
    if (write(attach_fd, line, n) != n) die("attach");
    close(sv[1]);
    usb_fd = sv[0];
}

static void unplug(void)
{
    char num[8]; int n = snprintf(num, sizeof num, "%d", vport);
    if (write(detach_fd, num, n) < 0) { /* port is already gone */ }
    close(usb_fd);
}

/* The phone side says which sizes and rates to offer from now on. */
static void read_mode(void)
{
    struct mode_msg m;
    ssize_t r = recv(jobs_fd, &m, sizeof m, MSG_DONTWAIT);
    if (r == 0) { logmsg("the phone side stopped"); exit(1); }
    if (r != sizeof m || m.only < UP_TO_720P || m.only >= NWIDE || (m.tall & ~1)) return;
    bool known = m.fps == 0;
    for (int i = 0; i < NRATES; i++) known |= m.fps == rates[i];
    if (known) next = m;
}

static void unplug_and_wait(void)
{
    unplug(); npend = 0;
    for (int i = 0, old = vport; i < 40 && free_port() != old; i++) poll(NULL, 0, 50);
}

/* Only called while no application is streaming. */
static void replug(void)
{
    only = next.only; only_fps = next.fps; tall = next.tall;
    unplug_and_wait();
    poll(NULL, 0, 200);                                /* let programs notice the unplugging */
    plug_in();
    gen++; send_job();
    char s[24] = "all sizes", f[24] = "all frame rates";
    if (only == UP_TO_720P) snprintf(s, sizeof s, "up to %s", tall ? "720x1280" : "1280x720");
    else if (only != ANY_SIZE) snprintf(s, sizeof s, "only %dx%d", sizes[only + tall * NWIDE].w, sizes[only + tall * NWIDE].h);
    else if (tall) snprintf(s, sizeof s, "all upright sizes");
    if (only_fps) snprintf(f, sizeof f, "only %d fps", only_fps);
    logmsg("virtual webcam plugged in again, offering %s, %s", s, f);
}

void usb_prepare(int jobs)
{
    jobs_fd = jobs;
    struct pollfd p = { jobs, POLLIN, 0 };
    if (poll(&p, 1, 5000) == 1) read_mode();           /* sent as soon as the settings are read */
    only = next.only; only_fps = next.fps; tall = next.tall;
    plug_in();
}

void usb_open(void)
{
    attach_fd = open(VHCI "attach", O_WRONLY | O_CLOEXEC);
    detach_fd = open(VHCI "detach", O_WRONLY | O_CLOEXEC);
    status_fd = open(VHCI "status", O_RDONLY | O_CLOEXEC);
    if (attach_fd < 0 || detach_fd < 0 || status_fd < 0) die(VHCI "attach (needs root and vhci_hcd)");
}

void usb_run(int jobs, int frames)
{
    (void)jobs;
    sigset_t ss; sigemptyset(&ss); sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT);
    sigaddset(&ss, SIGUSR1); sigaddset(&ss, SIGUSR2);  /* unplug before the PC sleeps, plug in again after */
    sigprocmask(SIG_BLOCK, &ss, NULL);
    int sfd = signalfd(-1, &ss, SFD_CLOEXEC);
    if (sfd < 0) die("signalfd");
    sandbox_usb();
    logmsg("virtual webcam plugged into port %d", vport);

    send_job();                                        /* tells the preview its size */
    for (;;) {
        struct pollfd pf[4] = { { sfd, POLLIN, 0 }, { usb_fd, POLLIN, 0 }, { frames, POLLIN, 0 }, { jobs_fd, POLLIN, 0 } };
        const bool waiting = usb_fd >= 0 && (next.only != only || next.fps != only_fps || next.tall != tall) && !streaming;
        if (waiting && now_ms() - stopped_at >= SETTLE_MS) { replug(); continue; }
        if (poll(pf, 4, waiting ? 100 : -1) < 0) { if (errno == EINTR) continue; die("poll"); }
        if (pf[0].revents) {
            struct signalfd_siginfo si;
            if (read(sfd, &si, sizeof si) != sizeof si) die("signalfd");
            if (si.ssi_signo == SIGUSR1 && usb_fd >= 0) {
                unplug_and_wait(); usb_fd = -1; set_streaming(false);
                logmsg("unplugged for sleep");
            } else if (si.ssi_signo == SIGUSR2 && usb_fd < 0) {
                only = next.only; only_fps = next.fps; tall = next.tall; plug_in(); gen++; send_job();
                logmsg("plugged in again after sleep");
            } else if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) break;
            continue;
        }
        if (pf[3].revents) read_mode();
        if (pf[1].revents) handle_pdu(usb_fd);
        if (pf[2].revents) read_frames(frames);
        pump(usb_fd);
    }
    if (usb_fd >= 0) unplug();
    logmsg("virtual webcam unplugged");
    exit(0);
}
