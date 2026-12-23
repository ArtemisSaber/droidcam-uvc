/* Phone side: DroidCam connection, picture conversion, settings window. See common.h. */
#define _GNU_SOURCE
#include "common.h"
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <turbojpeg.h>
#include <unistd.h>
#include <usbmuxd.h>

#define MAX_JPEG (8u << 20)

static int default_port, frames_fd;

/* ---------- settings, re-read live from the config file by the control thread ---------- */
static const char *g_conf;
struct view { int rot; bool mirror, fill; };
struct settings { char host[256]; int port; struct view view; int only, fps; };   /* fps 0 = any */
static struct settings g_set = { .only = ANY_SIZE };         /* guarded by mtx */
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER, start_gate = PTHREAD_MUTEX_INITIALIZER;
static sem_t started;

/* First thing in every thread. The sandbox must not close before libc has finished setting the
 * thread up, since libc aborts if a call it needs there is refused. */
static void wait_for_sandbox(void)
{
    sem_post(&started);
    pthread_mutex_lock(&start_gate); pthread_mutex_unlock(&start_gate);
}

static struct settings get_settings(void)
{
    pthread_mutex_lock(&mtx); struct settings s = g_set; pthread_mutex_unlock(&mtx); return s;
}

static int64_t now_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}
static bool yes(const char *v) { return !strcasecmp(v, "yes") || !strcasecmp(v, "true") || !strcmp(v, "1"); }

static void load_settings(void)
{
    static struct timespec seen; static ino_t ino; static int64_t checked;
    int64_t now = now_ms();
    if (checked && now - checked < 100) return;
    checked = now;
    struct stat st;
    if (stat(g_conf, &st) < 0) return;
    if (st.st_ino == ino && st.st_mtim.tv_sec == seen.tv_sec && st.st_mtim.tv_nsec == seen.tv_nsec) return;
    FILE *f = fopen(g_conf, "re"); if (!f) return;
    ino = st.st_ino; seen = st.st_mtim;
    struct settings n = { .only = ANY_SIZE, .port = default_port }; char line[512], key[32], val[256];
    while (fgets(line, sizeof line, f)) {
        val[0] = 0;
        if (sscanf(line, " %31[A-Z_] = %255s", key, val) < 1) continue;
        if (!strcmp(key, "PHONE_IP")) strcpy(n.host, val);
        else if (!strcmp(key, "PORT")) {
            int v = atoi(val);
            if (v >= 1024 && v <= 65535) n.port = v; else logmsg("PORT must be 1024 to 65535, ignoring \"%s\"", val);
        } else if (!strcmp(key, "FPS")) {
            for (int i = 0; i < NRATES; i++) if (atoi(val) == rates[i]) n.fps = rates[i];            /* else auto */
        } else if (!strcmp(key, "ROTATE")) {
            int r = atoi(val);
            if (r % 90) logmsg("ROTATE must be 0, 90, 180 or 270, ignoring \"%s\"", val);
            else n.view.rot = ((r % 360) + 360) % 360;
        } else if (!strcmp(key, "MIRROR")) n.view.mirror = yes(val);
        else if (!strcmp(key, "FILL")) n.view.fill = yes(val);
        else if (!strcmp(key, "RESOLUTION"))
            for (int i = 0; i < NSIZES; i++) if (atoi(val) == sizes[i].h) n.only = i;      /* "1080p"; else auto */
    }
    fclose(f);
    pthread_mutex_lock(&mtx); g_set = n; pthread_mutex_unlock(&mtx);
    char res[16] = "auto"; if (n.only != ANY_SIZE) snprintf(res, sizeof res, "%dp", sizes[n.only].h);
    char fps[16] = "auto"; if (n.fps) snprintf(fps, sizeof fps, "%d", n.fps);
    logmsg("settings: phone %s, port %d, rotate %d, mirror %s, fill %s, resolution %s, fps %s", *n.host ? n.host : "USB only",
           n.port, n.view.rot, n.view.mirror ? "yes" : "no", n.view.fill ? "yes" : "no", res, fps);
}

/* ---------- state shared between the two threads ---------- */
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static struct job_msg want;      /* latest word from the USB side */
static int previewing;           /* width of the picture the settings window shows, 0 = none */
static uint8_t *pv_slot; static size_t pv_len;
static struct { const char *phone, *via; int w, h, fps; } status = { "idle", "", 0, 0, 0 };
static int ctl_evfd;

static void wake_control(void)
{
    uint64_t one = 1; if (write(ctl_evfd, &one, 8) < 0) { /* already awake */ }
}
static void set_status(const char *phone, const char *via, int w, int h, int fps)
{
    pthread_mutex_lock(&mtx);
    status.phone = phone; status.via = via; status.w = w; status.h = h; status.fps = fps;
    pthread_mutex_unlock(&mtx);
    wake_control();
}

static int want_preview(void)
{
    pthread_mutex_lock(&mtx); int r = previewing; pthread_mutex_unlock(&mtx); return r;
}
static void publish_preview(uint8_t *buf, size_t len)         /* takes ownership */
{
    pthread_mutex_lock(&mtx); free(pv_slot); pv_slot = buf; pv_len = len; pthread_mutex_unlock(&mtx);
    wake_control();
}
static void publish(uint32_t gen, uint8_t *buf, size_t len)   /* takes ownership */
{
    /* If the application has stopped meanwhile, the USB side drops this by its gen. */
    struct frame_hdr h = { gen, len };
    struct iovec v[2] = { { &h, sizeof h }, { buf, len } };
    for (int i = 0; i < 2;) {
        struct msghdr m = { .msg_iov = v + i, .msg_iovlen = 2 - i };
        ssize_t r = sendmsg(frames_fd, &m, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) _exit(0);                           /* the USB side is gone */
        while (i < 2 && (size_t)r >= v[i].iov_len) r -= v[i++].iov_len;
        if (i < 2) { v[i].iov_base = (uint8_t *)v[i].iov_base + r; v[i].iov_len -= r; }
    }
    free(buf);
}

/* ---------- picture conversion ---------- */
extern const uint8_t waiting_jpg[], waiting_jpg_end[], switching_jpg[], switching_jpg_end[];
__asm__(".section .rodata\n"
        "waiting_jpg: .incbin \"waiting.jpg\"\nwaiting_jpg_end: .byte 0\n"
        "switching_jpg: .incbin \"switching.jpg\"\nswitching_jpg_end: .byte 0\n.previous\n");

static inline uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* Turn clockwise by rot degrees, then optionally mirror left-right. */
static void orient(const uint8_t *src, int sw, int sh, uint8_t *dst, int rot, bool mirror)
{
    int dw = rot % 180 ? sh : sw, dh = rot % 180 ? sw : sh;
    ptrdiff_t dx, dy, o;         /* steps in src for one step right / down in dst */
    switch (rot) {
    case 90:  dx = -(ptrdiff_t)sw; dy = 1;   o = (ptrdiff_t)sw * (sh - 1); break;
    case 180: dx = -1; dy = -(ptrdiff_t)sw;  o = (ptrdiff_t)sw * sh - 1; break;
    case 270: dx = sw; dy = -1;              o = sw - 1; break;
    default:  dx = 1;  dy = sw;              o = 0;
    }
    if (mirror) { o += dx * (dw - 1); dx = -dx; }
    for (int by = 0; by < dh; by += 32)                 /* blocks keep this cache friendly */
        for (int bx = 0; bx < dw; bx += 32)
            for (int y = by; y < dh && y < by + 32; y++) {
                const uint8_t *s = src + (o + dy * y + dx * bx) * 3;
                uint8_t *d = dst + ((size_t)y * dw + bx) * 3;
                for (int x = bx; x < dw && x < bx + 32; x++, s += dx * 3, d += 3) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                }
            }
}

/* Size the picture takes in a dw x dh frame: inside it, or covering it when fill is set. */
static void fit_size(int sw, int sh, int dw, int dh, bool fill, int *w, int *h)
{
    *w = dw; *h = (int)((int64_t)sh * dw / sw);
    if (fill ? *h < dh : *h > dh) { *h = dh; *w = (int)((int64_t)sw * dh / sh); }
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
}

/* Scale src to w x h and centre it in dst: black borders if smaller, cropped if larger. */
static bool place(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh, int w, int h)
{
    int ox = (dw - w) / 2, oy = (dh - h) / 2;
    int x0 = ox < 0 ? 0 : ox, x1 = ox + w > dw ? dw : ox + w;
    int y0 = oy < 0 ? 0 : oy, y1 = oy + h > dh ? dh : oy + h;
    struct { int a, b, f; } *m = malloc(sizeof *m * (x1 - x0));
    if (!m) return false;
    for (int x = x0; x < x1; x++) {
        int64_t f = (int64_t)(x - ox) * (sw - 1) * 256 / (w > 1 ? w - 1 : 1);
        int i = f >> 8; m[x - x0].a = i * 3; m[x - x0].b = (i + 1 < sw ? i + 1 : i) * 3; m[x - x0].f = f & 255;
    }
    if (w < dw || h < dh) memset(dst, 0, (size_t)dw * dh * 3);
    for (int y = y0; y < y1; y++) {
        int64_t f = (int64_t)(y - oy) * (sh - 1) * 256 / (h > 1 ? h - 1 : 1);
        int i = f >> 8, v = f & 255;
        const uint8_t *r0 = src + (size_t)i * sw * 3, *r1 = i + 1 < sh ? r0 + (size_t)sw * 3 : r0;
        uint8_t *d = dst + ((size_t)y * dw + x0) * 3;
        for (int x = 0; x < x1 - x0; x++) {
            int a = m[x].a, b = m[x].b, u = m[x].f;
            for (int c = 0; c < 3; c++)
                *d++ = ((r0[a+c] * (256 - u) + r0[b+c] * u) * (256 - v)
                      + (r1[a+c] * (256 - u) + r1[b+c] * u) * v) >> 16;
        }
    }
    free(m);
    return true;
}

static uint8_t *rgb_to_yuyv(const uint8_t *s, int w, int h)
{
    uint8_t *out = malloc((size_t)w * h * 2), *d = out;
    if (!out) return NULL;
    for (int i = 0; i < w * h / 2; i++, s += 6, d += 4) {
        int r = (s[0] + s[3]) / 2, g = (s[1] + s[4]) / 2, b = (s[2] + s[5]) / 2;
        d[0] = ((66*s[0] + 129*s[1] + 25*s[2] + 128) >> 8) + 16;
        d[2] = ((66*s[3] + 129*s[4] + 25*s[5] + 128) >> 8) + 16;
        d[1] = clamp8(((-38*r - 74*g + 112*b + 128) >> 8) + 128);
        d[3] = clamp8(((112*r - 94*g - 18*b + 128) >> 8) + 128);
    }
    return out;
}

/* Turn a JPEG from the phone into exactly what the application negotiated. With reencode set the
 * result is always made by our own encoder, so a malformed JPEG can't reach other programs. */
static uint8_t *convert(const uint8_t *jpg, size_t len, int fmt, int w, int h, struct view v,
                        bool reencode, size_t *outlen)
{
    static _Thread_local tjhandle dec, enc;
    if (!dec) dec = tjInitDecompress();
    if (!enc) enc = tjInitCompress();
    int sw, sh, sub, cs;
    if (!dec || !enc || tjDecompressHeader3(dec, jpg, len, &sw, &sh, &sub, &cs) < 0) return NULL;
    if (sw < 2 || sh < 2 || sw > 4096 || sh > 4096) return NULL;

    if (!reencode && fmt == FMT_MJPEG && sw == w && sh == h && !v.rot && !v.mirror) {
        uint8_t *o = malloc(len); if (!o) return NULL;
        memcpy(o, jpg, len); *outlen = len; return o;
    }
    bool side = v.rot % 180; int fw, fh;
    fit_size(side ? sh : sw, side ? sw : sh, w, h, v.fill, &fw, &fh);

    /* Let the JPEG decoder do most of the shrinking: smallest size that still covers fw x fh. */
    int nf, dw = sw, dh = sh; tjscalingfactor *sf = tjGetScalingFactors(&nf);
    for (int i = 0; sf && i < nf; i++) {
        int cw = TJSCALED(sw, sf[i]), ch = TJSCALED(sh, sf[i]);
        if (cw < dw && (side ? ch : cw) >= fw && (side ? cw : ch) >= fh) { dw = cw; dh = ch; }
    }
    uint8_t *pic = malloc((size_t)dw * dh * 3), *tmp, *out = NULL;
    if (!pic) return NULL;
    if (tjDecompress2(dec, jpg, len, pic, dw, 0, dh, TJPF_RGB, TJFLAG_FASTDCT) < 0
        && tjGetErrorCode(dec) != TJERR_WARNING) goto done;
    if (v.rot || v.mirror) {
        if (!(tmp = malloc((size_t)dw * dh * 3))) goto done;
        orient(pic, dw, dh, tmp, v.rot, v.mirror);
        free(pic); pic = tmp;
        if (side) { int s = dw; dw = dh; dh = s; }
    }
    if (dw != w || dh != h) {
        if (!(tmp = malloc((size_t)w * h * 3))) goto done;
        if (!place(pic, dw, dh, tmp, w, h, fw, fh)) { free(tmp); goto done; }
        free(pic); pic = tmp;
    }
    if (fmt == FMT_YUYV) {
        out = rgb_to_yuyv(pic, w, h); *outlen = (size_t)w * h * 2;
    } else {
        unsigned char *j = NULL; unsigned long jl = 0;
        if (tjCompress2(enc, pic, w, 0, h, TJPF_RGB, &j, &jl, TJSAMP_420, 88, TJFLAG_FASTDCT) == 0
            && (out = malloc(jl))) { memcpy(out, j, jl); *outlen = jl; }
        tjFree(j);
    }
done:
    free(pic); return out;
}

/* ---------- DroidCam connection ---------- */
/* Both return a connected socket, or -1 and the reason in *why. */
static int connect_usb(int port, const char **why)
{
    usbmuxd_device_info_t *list = NULL;
    int n = usbmuxd_get_device_list(&list), fd = -1;
    for (int i = 0; i < n && fd < 0; i++)
        if (list[i].conn_type == CONNECTION_TYPE_USB) {
            fd = usbmuxd_connect(list[i].handle, port); *why = "usb-app-closed";
        }
    if (list) usbmuxd_device_list_free(&list);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    return fd;
}

static int connect_wifi(const char *host, int portno, const char **why)
{
    char port[8]; snprintf(port, sizeof port, "%d", portno);
    struct addrinfo hint = { .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV }, *ai;
    if (getaddrinfo(host, port, &hint, &ai)) { *why = "bad-address"; return -1; }
    int fd = socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), err = 0;
    if (fd >= 0 && connect(fd, ai->ai_addr, ai->ai_addrlen) < 0 && (err = errno) == EINPROGRESS) {
        struct pollfd p = { fd, POLLOUT, 0 }; socklen_t l = sizeof err;
        if (poll(&p, 1, 2000) != 1) err = ETIMEDOUT;
        else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l)) err = errno;
    }
    freeaddrinfo(ai);
    if (fd < 0 || err) {
        if (fd >= 0) close(fd);
        *why = err == ECONNREFUSED ? "app-closed" : "unreachable";
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    return fd;
}

struct job {
    uint32_t gen; bool app;
    int fmt, w, h;               /* what the application gets */
    int cw, ch;                  /* what the phone is asked for: the chosen resolution, else the same */
    int fps;                     /* the rate the application asked for */
};

/* What is wanted right now; false if nobody wants pictures. The preview follows the size the last
 * application used, so opening or closing one seldom needs a new connection to the phone. */
static bool current_job(struct job *j)
{
    pthread_mutex_lock(&mtx);
    bool any = want.streaming || previewing;
    const int c = g_set.only == ANY_SIZE ? want.size : g_set.only;
    *j = (struct job){ want.gen, want.streaming, want.streaming ? want.fmt : FMT_MJPEG,
                       sizes[want.size].w, sizes[want.size].h, sizes[c].w, sizes[c].h, want.fps };
    pthread_mutex_unlock(&mtx);
    return any;
}

/* ---------- preview, in its own thread so it never delays the application's picture ---------- */
#define PREVIEW_FPS 30                                 /* more only if chosen, and no application is running */
static struct { uint8_t *jpg; size_t len; int w, h; struct view view; } raw;         /* newest, guarded by mtx */
static pthread_cond_t raw_cond = PTHREAD_COND_INITIALIZER;

static void offer_preview(const uint8_t *jpg, size_t len, const struct job *j, struct view view)
{
    uint8_t *c = malloc(len); if (!c) return;
    memcpy(c, jpg, len);
    pthread_mutex_lock(&mtx);
    free(raw.jpg); raw.jpg = c; raw.len = len; raw.w = j->w; raw.h = j->h; raw.view = view;
    pthread_cond_signal(&raw_cond); pthread_mutex_unlock(&mtx);
}

static void *preview_thread(void *arg)
{
    (void)arg;
    wait_for_sandbox();
    for (;;) {
        pthread_mutex_lock(&mtx);
        while (!raw.jpg) pthread_cond_wait(&raw_cond, &mtx);
        __typeof__(raw) r = raw; raw.jpg = NULL;
        int w = previewing < r.w ? previewing : r.w;
        pthread_mutex_unlock(&mtx);
        size_t ol; uint8_t *o;
        if (w && (o = convert(r.jpg, r.len, FMT_MJPEG, w, (w * r.h / r.w) & ~1, r.view, true, &ol))) publish_preview(o, ol);
        free(r.jpg);
    }
    return NULL;
}

/* Thin the phone's frames out evenly to fps. rate is what the phone sends (0 = not known yet);
 * if that isn't clearly more, nothing is dropped, however unevenly Wi-Fi delivers it. */
static bool take(int64_t *due, int rate, int fps)
{
    if (!fps || (rate && rate * 100 <= fps * 115)) return true;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const int64_t now = t.tv_sec * 1000000LL + t.tv_nsec / 1000, step = 1000000 / fps;
    if (now + step / 4 < *due) return false;
    *due += step;
    if (*due < now - step) *due = now + step;
    return true;
}

/* DroidCam has two ways to ask for video. The newer one (v5) sends up to the phone's Target FPS, the
 * older one (v3) never more than 30. v3 starts with a 9-byte header; v5 puts a timestamp before each length. */
static bool read_length(int fd, bool v5, uint32_t *len, bool *picture)
{
    uint8_t h[12]; *picture = true;
    if (!v5) { if (!recv_all(fd, len, 4)) return false; *len = le32toh(*len); return true; }
    if (!recv_all(fd, h, sizeof h)) return false;
    static const uint8_t none[8] = { 255, 255, 255, 255, 255, 255, 255, 255 };
    *picture = memcmp(h, none, 8);                     /* no timestamp: codec setup, not a picture */
    *len = (uint32_t)h[8] << 24 | h[9] << 16 | h[10] << 8 | h[11];
    return true;
}

static void picture_size(const uint8_t *jpg, size_t len, int *w, int *h)
{
    static tjhandle d; int sub, cs, sw, sh;
    if (!d) d = tjInitDecompress();
    if (d && !tjDecompressHeader3(d, jpg, len, &sw, &sh, &sub, &cs) && sw <= 4096 && sh <= 4096) { *w = sw; *h = sh; }
}

/* Streams until the phone goes away, another size is needed, or nobody has wanted pictures for a
 * moment (applications often close and reopen a camera). Updates *j. Returns frames received. */
#define LINGER_MS 700
static long stream_phone(int fd, bool v5, struct job *j, int rw, int rh, const char *via, const struct settings *from)
{
    struct timeval tv = { .tv_sec = 4 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char req[128]; int n = snprintf(req, sizeof req, v5 ? "GET /v5/video/jpg/%dx%d/port/0/os/linux/obs//client/251/hdr/0/nonce/5912/"
                                                        : "CMD /v3/video/jpg/%dx%d", rw, rh);
    uint8_t hdr[9]; long frames = 0; int pw = 0, ph = 0;
    bool unchecked = strcmp(via, "USB");   /* Wi-Fi is unauthenticated: hand on nothing as received */
    if (send(fd, req, n, MSG_NOSIGNAL) != n || (!v5 && !recv_all(fd, hdr, sizeof hdr))) return 0;
    uint8_t *jpg = NULL; size_t cap = 0;
    int64_t t0 = now_ms(), due_app = 0, due_pv = 0; int count = 0, rate = 0;
    int64_t unwanted = 0;
    for (;;) {
        struct job k;
        if (current_job(&k)) {
            unwanted = 0;
            if (k.cw != j->cw || k.ch != j->ch) break;
            *j = k;
        } else if (!unwanted) unwanted = now_ms();
        else if (now_ms() - unwanted > LINGER_MS) break;
        uint32_t len; bool picture;
        if (!read_length(fd, v5, &len, &picture)) break;
        if (!len || len > MAX_JPEG) { if (frames) logmsg("bad frame length %u from phone", len); break; }
        if (len > cap) { uint8_t *q = realloc(jpg, len); if (!q) break; jpg = q; cap = len; }
        if (!recv_all(fd, jpg, len)) break;
        if (!picture) continue;
        if (!pw) {
            picture_size(jpg, len, &pw, &ph);
            if (pw) logmsg("phone connected over %s: asked for %dx%d, got %dx%d%s", via, rw, rh, pw, ph,
                           v5 ? "" : " (older DroidCam, at most 30 fps)");
        }
        if (unwanted) continue;
        const struct settings s = get_settings();
        if (s.port != from->port || (unchecked && strcmp(s.host, from->host))) break;    /* connect to the new one */
        const int limit = s.fps && s.fps < j->fps ? s.fps : j->fps;       /* a lower choice applies at once */
        size_t ol; uint8_t *o;
        const int smooth = s.fps && (s.fps < PREVIEW_FPS || !j->app) ? s.fps : PREVIEW_FPS;
        if (want_preview() && take(&due_pv, rate, smooth)) offer_preview(jpg, len, j, s.view);
        if (j->app && take(&due_app, rate, limit) && (o = convert(jpg, len, j->fmt, j->w, j->h, s.view, unchecked, &ol)))
            publish(j->gen, o, ol);
        if (!frames++) set_status("streaming", via, pw, ph, 0);
        count++;
        int64_t dt = now_ms() - t0;
        if (dt >= 1000) { rate = (count * 1000 + dt / 2) / dt; set_status("streaming", via, pw, ph, rate); t0 += dt; count = 0; }
    }
    free(jpg);
    return frames;
}

static void publish_copy(const struct job *j, const uint8_t *pic, size_t len)
{
    uint8_t *c = pic && j->app ? malloc(len) : NULL;
    if (c) { memcpy(c, pic, len); publish(j->gen, c, len); }
}

/* Is this still exactly what is wanted? */
static bool same_job(const struct job *j)
{
    struct job k; return current_job(&k) && k.gen == j->gen && k.cw == j->cw && k.ch == j->ch;
}

/* What the application sees while there is no picture from the phone. */
static uint8_t *placeholder(const struct job *j, bool switching, size_t *len)
{
    const uint8_t *a = switching ? switching_jpg : waiting_jpg, *b = switching ? switching_jpg_end : waiting_jpg_end;
    return j->app ? convert(a, b - a, j->fmt, j->w, j->h, (struct view){0}, false, len) : NULL;
}

static void *phone_thread(void *arg)
{
    (void)arg; bool switching = false;
    int proto = 0;               /* 5 or 3 once the phone has sent video that way, 0 = not known */
    wait_for_sandbox();
    for (;;) {
        struct job j;
        pthread_mutex_lock(&mtx);
        while (!want.streaming && !previewing) pthread_cond_wait(&cond, &mtx);
        pthread_mutex_unlock(&mtx);
        if (!current_job(&j)) continue;
        const uint32_t started = j.gen;

        size_t wl = 0; uint8_t *wait_pic = placeholder(&j, switching, &wl);
        int rw = j.cw, rh = j.ch, refused = 0; const char *told = NULL;
        set_status(switching ? "switching" : "connecting", "", 0, 0, 0);
        while (same_job(&j)) {
            publish_copy(&j, wait_pic, wl);
            const struct settings cfg = get_settings();
            const char *why = "no-address", *via = "USB"; int fd = connect_usb(cfg.port, &why);
            if (fd < 0 && *cfg.host) { fd = connect_wifi(cfg.host, cfg.port, &why); via = "Wi-Fi"; }
            if (fd >= 0) {
                /* Not known yet: v5 five times, as DroidCam may just be busy, then v3 once. An older
                 * DroidCam is still asked for v5 first each time, as it may have been updated. */
                const bool v5 = proto == 5 || refused < (proto ? 1 : 5);
                const int64_t asked = now_ms();
                long n = stream_phone(fd, v5, &j, rw, rh, via, &cfg);
                close(fd);
                if (n > 0) { switching = false; proto = v5 ? 5 : 3; }
                else if (!proto && v5 && now_ms() - asked > 3000) refused = 4;      /* silence: it doesn't know v5 */
                struct job k;
                if (n > 0 && current_job(&k) && k.app == j.app && (k.cw != j.cw || k.ch != j.ch)) { switching = true; break; }
                if (j.gen != started || !same_job(&j)) break;             /* the request changed: start over */
                told = NULL;
                if (n == 0 && ++refused < (proto ? 5 : 6)) {     /* DroidCam needs a moment after the last connection */
                    for (int i = 0; i < 5 && same_job(&j); i++) { usleep(100000); publish_copy(&j, wait_pic, wl); }
                    continue;
                }
                if (n == 0 && proto) { proto = refused = 0; continue; }         /* another DroidCam than before? */
                if (n == 0) {     /* it really won't send this size: try 640x480 and scale, then this one again */
                    logmsg("phone answered on %s but sent no video at %dx%d", via, rw, rh);
                    if (rw == 640) { rw = j.cw; rh = j.ch; } else { rw = 640; rh = 480; }
                    set_status("no-video", via, 0, 0, 0);
                } else { logmsg("phone stream ended after %ld frames", n); set_status("connecting", "", 0, 0, 0); }
                refused = 0;
            } else {
                proto = 0;                             /* DroidCam was closed: it may come back updated */
                if (switching) { switching = false; free(wait_pic); wait_pic = placeholder(&j, false, &wl); }
                set_status(why, "", 0, 0, 0);
                if (told != why) logmsg("no phone yet (%s)", why);
                told = why;
            }
            for (int i = 0; i < 10 && same_job(&j); i++) {   /* ~1 s of placeholder */
                usleep(100000);
                publish_copy(&j, wait_pic, wl);
            }
        }
        free(wait_pic);
        if (!current_job(&j)) { switching = false; set_status("idle", "", 0, 0, 0); }
    }
    return NULL;
}

/* ---------- control socket for the settings window ----------
 * SOCK_SEQPACKET. To the client: "S" + key=value lines, or "P" + struct part + a piece of a JPEG.
 * From the client: "v" + uint16 width starts or resizes the preview, "x" stops it. Only the owner
 * of the config file can connect (socket mode 0600).
 */
struct part { uint32_t id, offset, total; };
#define PART_MAX 49152
#define NCLIENT 4
#define FIXED 3
int control_socket(const char *dir, uid_t owner)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    if ((size_t)snprintf(a.sun_path, sizeof a.sun_path, "%s/control.sock", dir) >= sizeof a.sun_path) return -1;
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    unlink(a.sun_path);
    mode_t old = umask(0177);
    bool ok = s >= 0 && !bind(s, (struct sockaddr *)&a, sizeof a) && !listen(s, NCLIENT);
    umask(old);
    if (!ok || (owner && chown(a.sun_path, owner, -1))) {
        logmsg("no settings window support: %s", strerror(errno)); if (s >= 0) close(s); return -1;
    }
    return s;
}

static void send_picture(int fd, uint32_t id, const uint8_t *pic, size_t len)
{
    for (size_t off = 0; off < len;) {
        struct part p = { id, off, len };
        size_t n = len - off < PART_MAX ? len - off : PART_MAX;
        struct iovec io[3] = { { "P", 1 }, { &p, sizeof p }, { (void *)(pic + off), n } };
        struct msghdr m = { .msg_iov = io, .msg_iovlen = 3 };
        if (sendmsg(fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT) >= 0) { off += n; continue; }
        struct pollfd w = { fd, POLLOUT, 0 };
        if (errno != EAGAIN || poll(&w, 1, 20) != 1 || !(w.revents & POLLOUT)) return;  /* too slow: it skips this one */
    }
}

void phone_run(int jobs, int frames, int ls, const char *conf, int port)
{
    g_conf = conf; default_port = g_set.port = port; frames_fd = frames;
    signal(SIGINT, SIG_IGN);                           /* the USB side decides when to stop */
    if ((ctl_evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) < 0) die("eventfd");
    pthread_t t; pthread_mutex_lock(&start_gate); sem_init(&started, 0, 0);
    if (pthread_create(&t, NULL, phone_thread, NULL) || pthread_create(&t, NULL, preview_thread, NULL)) die("pthread_create");
    for (int i = 0; i < 2; i++) while (sem_wait(&started) < 0) { }
    sandbox_phone();                                   /* covers all threads */
    pthread_mutex_unlock(&start_gate);

    int n = 0, pv[NCLIENT] = {0};                      /* pv: preview widths */
    struct mode_msg sent = { -2, 0 };                  /* -2: nothing sent yet */
    uint32_t pic_id = 0;
    struct pollfd pf[FIXED + NCLIENT] = { { ctl_evfd, POLLIN, 0 }, { ls, POLLIN, 0 }, { jobs, POLLIN, 0 } };
    for (;;) {
        load_settings();
        const struct settings now = get_settings();
        const struct mode_msg mode = { now.only, now.fps };
        if (memcmp(&mode, &sent, sizeof mode) && send(jobs, &mode, sizeof mode, MSG_NOSIGNAL | MSG_DONTWAIT) == sizeof mode) sent = mode;
        pf[1].events = n < NCLIENT ? POLLIN : 0;
        if (poll(pf, FIXED + n, n || want.streaming ? 200 : 1000) < 0 && errno != EINTR) die("poll");
        if (pf[2].revents) {
            struct job_msg m; ssize_t r = recv(jobs, &m, sizeof m, MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) _exit(0);      /* USB side is gone */
            if (r == sizeof m && m.size < NSIZES) {
                pthread_mutex_lock(&mtx); want = m; pthread_cond_signal(&cond); pthread_mutex_unlock(&mtx);
            }
        }
        uint64_t v; if (read(ctl_evfd, &v, 8) < 0) { /* timeout: just a heartbeat */ }
        int had = n;
        if (pf[1].revents & POLLIN) {
            int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
            int sz = 400000;
            if (c >= 0) { setsockopt(c, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz); pf[FIXED + n] = (struct pollfd){ c, POLLIN, 0 }; pv[n++] = 0; }
        }
        for (int i = had - 1; i >= 0; i--) {
            if (!pf[FIXED + i].revents) continue;
            uint8_t c[3]; ssize_t r = recv(pf[FIXED + i].fd, c, sizeof c, 0);
            if (r == 3 && c[0] == 'v') { int w = c[1] | c[2] << 8; pv[i] = w < 320 ? 320 : w > 1920 ? 1920 : w & ~1; }
            else if (r > 0) { if (c[0] == 'x') pv[i] = 0; }
            else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
                close(pf[FIXED + i].fd); n--; pf[FIXED + i] = pf[FIXED + n]; pv[i] = pv[n];
            }
        }
        int any = 0; for (int i = 0; i < n; i++) if (pv[i] > any) any = pv[i];

        char txt[256]; int tl; uint8_t *pic; size_t pl;
        pthread_mutex_lock(&mtx);
        if (any != previewing) { previewing = any; pthread_cond_signal(&cond); }
        tl = snprintf(txt, sizeof txt, "Sphone=%s\nvia=%s\nphone_size=%dx%d\nfps=%d\nin_use=%d\napp_size=%dx%d\napp_fps=%d\n",
                      status.phone, status.via, status.w, status.h, status.fps, want.streaming,
                      sizes[want.size].w, sizes[want.size].h, want.fps);
        pic = pv_slot; pl = pv_len; pv_slot = NULL;
        pthread_mutex_unlock(&mtx);

        for (int i = 0; i < n; i++) {        /* a client that is too slow simply misses pictures */
            send(pf[FIXED + i].fd, txt, tl, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (pic && pv[i]) send_picture(pf[FIXED + i].fd, pic_id, pic, pl);
        }
        pic_id++;
        free(pic);
    }
}
