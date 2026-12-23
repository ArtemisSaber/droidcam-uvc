/* droidcam-pipewire: presents a phone running DroidCam as a PipeWire camera, without root.
 *
 * Takes the place of droidcam-uvc.c and usb.c. Only applications that use PipeWire cameras can see
 * it: there is no /dev/videoN, because making one needs root. The phone side is the same code, in
 * its own process with the same seccomp filter.
 */
#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

#define MAX_FRAME (1920u * 1080 * 2)
#define SETTLE_MS 1000           /* applications often stop and restart at once */

static struct pw_main_loop *loop;
static struct pw_core *core;
static struct pw_stream *stream;
static struct spa_hook stream_hook, core_hook;
static struct spa_source *timer;
static int jobs_fd, exit_code;

static bool streaming;
static int want_fmt = FMT_MJPEG, want_size, want_fps = 30;
static uint32_t gen;             /* changes whenever an application starts, stops or changes format */
static uint8_t *slot; static size_t slot_len;          /* newest complete picture */
static struct mode_msg cur = { ANY_SIZE, 0, 0 }, next = { ANY_SIZE, 0, 0 };   /* next is applied once nobody is watching */

static void stop(int code) { exit_code = code; pw_main_loop_quit(loop); }

static void send_job(void)
{
    struct job_msg m = { gen, streaming, want_fmt, want_size, want_fps };
    if (send(jobs_fd, &m, sizeof m, MSG_NOSIGNAL) != sizeof m) { logmsg("the phone side stopped"); stop(1); }
}

static void set_streaming(bool on)
{
    if (on == streaming) return;
    streaming = on; gen++;
    free(slot); slot = NULL;
    if (on) logmsg("application started the camera: %s %dx%d at %d fps", want_fmt == FMT_YUYV ? "YUYV" : "MJPEG",
                   sizes[want_size].w, sizes[want_size].h, want_fps);
    else logmsg("application stopped the camera");
    send_job();
}

/* ---------- the stream ---------- */
static const struct spa_pod *offer(struct spa_pod_builder *b, int fmt, int size)
{
    struct spa_pod_frame f, c;
    spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                        SPA_FORMAT_mediaSubtype, SPA_POD_Id(fmt == FMT_YUYV ? SPA_MEDIA_SUBTYPE_raw : SPA_MEDIA_SUBTYPE_mjpg), 0);
    if (fmt == FMT_YUYV) spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_YUY2), 0);
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&SPA_RECTANGLE(sizes[size].w, sizes[size].h)), 0);
    spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_framerate, 0);
    if (cur.fps) spa_pod_builder_fraction(b, cur.fps, 1);
    else {
        spa_pod_builder_push_choice(b, &c, SPA_CHOICE_Enum, 0);
        spa_pod_builder_fraction(b, 30, 1);            /* the default, then all choices */
        for (int i = 0; i < NRATES; i++) spa_pod_builder_fraction(b, rates[i], 1);
        spa_pod_builder_pop(b, &c);
    }
    return spa_pod_builder_pop(b, &f);
}

static void on_param(void *data, uint32_t id, const struct spa_pod *param)
{
    (void)data;
    struct spa_video_info info = {0};
    if (!param || id != SPA_PARAM_Format || spa_format_parse(param, &info.media_type, &info.media_subtype) < 0) return;
    struct spa_rectangle s; struct spa_fraction r; int fmt;
    if (info.media_subtype == SPA_MEDIA_SUBTYPE_raw) {
        if (spa_format_video_raw_parse(param, &info.info.raw) < 0) return;
        s = info.info.raw.size; r = info.info.raw.framerate; fmt = FMT_YUYV;
    } else {
        if (spa_format_video_mjpg_parse(param, &info.info.mjpg) < 0) return;
        s = info.info.mjpg.size; r = info.info.mjpg.framerate; fmt = FMT_MJPEG;
    }
    int size = -1;
    for (int i = 0; i < NSIZES; i++) if ((int)s.width == sizes[i].w && (int)s.height == sizes[i].h) size = i;
    if (size < 0) { pw_stream_set_error(stream, -EINVAL, "unknown size"); return; }
    want_fmt = fmt; want_size = size; want_fps = r.denom && r.num / r.denom ? r.num / r.denom : 30;
    if (want_fps > rates[0]) want_fps = rates[0];
    gen++; free(slot); slot = NULL;                    /* pictures in the old format are of no use */
    send_job();

    uint8_t buf[1024]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    const struct spa_pod *p[2];
    p[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 16),
        SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size, SPA_POD_Int(s.width * s.height * 2),
        SPA_PARAM_BUFFERS_stride, SPA_POD_Int(fmt == FMT_YUYV ? s.width * 2 : 0),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd | 1 << SPA_DATA_MemPtr));
    p[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    pw_stream_update_params(stream, p, 2);
}

static void on_process(void *data)
{
    (void)data;
    if (!slot) return;
    struct pw_buffer *pb = pw_stream_dequeue_buffer(stream);
    if (!pb) return;                                   /* the application is slow: a newer picture will do */
    struct spa_data *d = &pb->buffer->datas[0];
    const bool fits = d->data && slot_len <= d->maxsize;
    if (fits) memcpy(d->data, slot, slot_len);
    d->chunk->offset = 0; d->chunk->size = fits ? slot_len : 0;
    d->chunk->stride = want_fmt == FMT_YUYV ? sizes[want_size].w * 2 : 0;
    d->chunk->flags = fits ? 0 : SPA_CHUNK_FLAG_CORRUPTED;
    struct spa_meta_header *h = spa_buffer_find_meta_data(pb->buffer, SPA_META_Header, sizeof *h);
    if (h) {
        static uint64_t seq; struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        *h = (struct spa_meta_header){ .pts = SPA_TIMESPEC_TO_NSEC(&t), .seq = seq++ };
    }
    pw_stream_queue_buffer(stream, pb);
    free(slot); slot = NULL;
}

static void check_mode(void);
static void on_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    (void)data; (void)old;
    if (state == PW_STREAM_STATE_ERROR) logmsg("camera stream: %s", error ? error : "error");
    set_streaming(state == PW_STREAM_STATE_STREAMING);
    check_mode();
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .param_changed = on_param, .process = on_process,
};

static void plug_in(void)
{
    want_size = like_size(cur.only, cur.tall, want_size);    /* the preview follows the chosen size */
    stream = pw_stream_new(core, "droidcam", pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Camera",
        PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_NODE_NAME, "droidcam",
        PW_KEY_NODE_DESCRIPTION, "Phone Webcam", NULL));
    if (!stream) die("pw_stream_new");
    pw_stream_add_listener(stream, &stream_hook, &stream_events, NULL);
    uint8_t buf[8192]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    const struct spa_pod *p[2 * NSIZES]; int n = 0;
    for (int i = 0; i < NSIZES; i++)
        for (int f = FMT_YUYV; f >= FMT_MJPEG; f--)
            if (offered(cur.only, cur.tall, i)) p[n++] = offer(&b, f, i);
    int r = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                              PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS, p, n);
    if (r < 0) { errno = -r; die("pw_stream_connect"); }
}

/* ---------- the phone side ---------- */
static void replug(void *data, uint64_t expirations)
{
    (void)data; (void)expirations;
    if (streaming || !memcmp(&cur, &next, sizeof cur)) return;
    cur = next;
    spa_hook_remove(&stream_hook); pw_stream_destroy(stream);
    plug_in();
    gen++; send_job();
    logmsg("camera offered again with the new settings");
}
static void check_mode(void)
{
    struct timespec t = { SETTLE_MS / 1000, SETTLE_MS % 1000 * 1000000L };
    if (!streaming && memcmp(&cur, &next, sizeof cur))
        pw_loop_update_timer(pw_main_loop_get_loop(loop), timer, &t, NULL, false);
}

static bool read_mode(void)
{
    struct mode_msg m;
    ssize_t r = recv(jobs_fd, &m, sizeof m, MSG_DONTWAIT);
    if (r == sizeof m) next = m;
    return r != 0;
}
static void on_mode(void *data, int fd, uint32_t mask)
{
    (void)data; (void)fd; (void)mask;
    if (!read_mode()) { logmsg("the phone side stopped"); stop(1); return; }
    check_mode();
}

static void on_frame(void *data, int fd, uint32_t mask)
{
    (void)data; (void)mask;
    struct frame_hdr h; uint8_t *buf = NULL;           /* the phone side sends a picture in one go */
    if (!recv_all(fd, &h, sizeof h) || !h.len || h.len > MAX_FRAME || !(buf = malloc(h.len)) || !recv_all(fd, buf, h.len)) {
        logmsg("the phone side stopped"); free(buf); stop(1); return;
    }
    const size_t full = (size_t)sizes[want_size].w * sizes[want_size].h * 2;
    if (!streaming || h.gen != gen || (want_fmt == FMT_YUYV ? h.len != full : h.len > full)) { free(buf); return; }
    free(slot); slot = buf; slot_len = h.len;
    pw_stream_trigger_process(stream);
}

static void on_signal(void *data, int sig) { (void)data; (void)sig; stop(0); }
static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)data; (void)seq;
    logmsg("PipeWire: %s", message);
    if (id == PW_ID_CORE && res == -EPIPE) stop(1);    /* PipeWire went away */
}
static const struct pw_core_events core_events = { PW_VERSION_CORE_EVENTS, .error = on_core_error };

int main(int argc, char **argv)
{
    const char *conf = NULL, *dir = NULL; int port = 4747;
    for (int c; (c = getopt(argc, argv, "c:p:s:h")) != -1;) switch (c) {
        case 'c': conf = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 's': dir = optarg; break;
        default: conf = NULL; optind = argc;
    }
    if (!conf) { fprintf(stderr, "usage: %s -c CONFIG_FILE [-p PORT] [-s DIR_FOR_CONTROL_SOCKET]\n", argv[0]); return 1; }
    signal(SIGPIPE, SIG_IGN);

    int control = dir ? control_socket(dir, 0) : -1, jobs[2], frames[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, jobs)
        || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, frames)) die("socketpair");
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) die("fork");
    if (pid == 0) {
        close(jobs[0]); close(frames[0]);
        lock_down();
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(0);
        phone_run(jobs[1], frames[1], control, conf, port);
    }
    close(jobs[1]); close(frames[1]); if (control >= 0) close(control);
    jobs_fd = jobs[0];

    pw_init(NULL, NULL);
    if (!(loop = pw_main_loop_new(NULL))) die("pw_main_loop_new");
    struct pw_loop *l = pw_main_loop_get_loop(loop);
    pw_loop_add_signal(l, SIGINT, on_signal, NULL); pw_loop_add_signal(l, SIGTERM, on_signal, NULL);
    struct pw_context *ctx = pw_context_new(l, NULL, 0);
    if (!ctx || !(core = pw_context_connect(ctx, NULL, 0))) { logmsg("PipeWire isn't running: %s", strerror(errno)); return 1; }
    pw_core_add_listener(core, &core_hook, &core_events, NULL);
    timer = pw_loop_add_timer(l, replug, NULL);
    plug_in();
    pw_loop_add_io(l, jobs_fd, SPA_IO_IN, false, on_mode, NULL);
    pw_loop_add_io(l, frames[0], SPA_IO_IN, false, on_frame, NULL);
    send_job();                                        /* tells the preview its size */
    logmsg("PipeWire camera \"Phone Webcam\" is ready");
    pw_main_loop_run(loop);
    pw_stream_destroy(stream);
    pw_context_destroy(ctx);
    pw_main_loop_destroy(loop);
    return exit_code;
}
