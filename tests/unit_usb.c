/* USB descriptors, UVC negotiation and the picture hand-over. Includes the source to reach its statics. */
#include "../usb.c"
#include "check.h"
#include <sys/wait.h>

static struct job_msg last_job(int fd)
{
    struct job_msg m = {0}; while (recv(fd, &m, sizeof m, MSG_DONTWAIT) == sizeof m) { }
    return m;
}

static void check_descriptors(int mjpeg, int yuyv, int nrates)
{
    choose_sizes(); build_config();
    CHECK((cfg[2] | cfg[3] << 8) == cfg_len); CHECK(cfg_len <= (int)sizeof cfg);
    int off = 0, frames[8] = {0}; bool vs = false;
    while (off < cfg_len) {
        const uint8_t *d = cfg + off;
        if (d[0] < 2 || off + d[0] > cfg_len) { CHECK(!"descriptor length"); return; }
        if (d[1] == 4) vs = d[2] == 1;
        if (vs && d[1] == 0x24 && (d[2] == 7 || d[2] == 5)) {
            frames[d[2]]++;
            CHECK(d[3] == frames[d[2]]); CHECK(d[25] == nrates); CHECK(d[0] == 26 + 4 * nrates);
        }
        off += d[0];
    }
    CHECK(off == cfg_len); CHECK(frames[7] == mjpeg); CHECK(frames[5] == yuyv);
}

static void test_descriptors(void)
{
    only = ANY_SIZE; only_fps = 0; check_descriptors(3, 2, 4);
    only = 2; only_fps = 60; check_descriptors(1, 0, 1);   /* 1080p has no uncompressed format */
    only = 1; only_fps = 0; check_descriptors(1, 1, 4);
    only = UP_TO_720P; check_descriptors(2, 2, 4);         /* center stage */
    tall = true; only = ANY_SIZE; check_descriptors(3, 2, 4);
    for (int i = 0; i < 3; i++) CHECK(sizes[offer[FMT_MJPEG][i]].h > sizes[offer[FMT_MJPEG][i]].w);
    only = UP_TO_720P; check_descriptors(2, 2, 4); CHECK(like_size(only, tall, 2) == 3 && like_size(only, tall, 1) == 4);
    tall = false; only = ANY_SIZE; only_fps = 0; choose_sizes(); build_config();
    CHECK(like_size(only, tall, 5) == 2);
}

static int set_cur(int cs, int fmt, int frame, uint32_t interval)
{
    struct uvc_streaming_control c = { .bFormatIndex = fmt, .bFrameIndex = frame, .dwFrameInterval = htole32(interval) };
    const uint8_t setup[8] = { 0x21, UVC_SET_CUR, 0, cs, 1, 0, PROBE_LEN, 0 };
    return control(setup, (uint8_t *)&c, PROBE_LEN);
}

static void test_negotiation(int jobs)
{
    memset(&probe, 0, sizeof probe); fix_probe(&probe);
    CHECK(probe.bFormatIndex == FMT_MJPEG); CHECK(probe.bFrameIndex == 1);
    CHECK(set_cur(UVC_VS_PROBE_CONTROL, 9, 99, 1) == 0);     /* nonsense becomes something we offer */
    CHECK(probe.bFormatIndex == FMT_MJPEG); CHECK(probe.bFrameIndex == 1); CHECK(le32toh(probe.dwFrameInterval) == INTERVAL(60));
    CHECK(want_size == 0);
    CHECK(set_cur(UVC_VS_COMMIT_CONTROL, FMT_YUYV, 2, INTERVAL(15)) == 0);
    CHECK(want_fmt == FMT_YUYV); CHECK(sizes[want_size].w == 640); CHECK(want_fps == 15);
    set_streaming(true);
    struct job_msg m = last_job(jobs);
    CHECK(m.streaming && m.fmt == FMT_YUYV && m.size == 1 && m.fps == 15 && m.gen == gen);

    uint8_t buf[512];
    CHECK(control((const uint8_t[8]){ 0x80, 6, 0, 1, 0, 0, 18, 0 }, buf, 0) == 18);
    CHECK(control((const uint8_t[8]){ 0x80, 6, 2, 3, 0, 0, 255, 0 }, buf, 0) == buf[0]);
    CHECK(control((const uint8_t[8]){ 0x80, 6, 9, 3, 0, 0, 255, 0 }, buf, 0) == -EPIPE);
    CHECK(control((const uint8_t[8]){ 0xC0, 0x55, 0, 0, 0, 0, 1, 0 }, buf, 0) == -EPIPE);
}

static void frame(int fd, uint32_t g, uint32_t len)
{
    struct frame_hdr h = { g, len }; uint8_t *p = calloc(1, len);
    if (write(fd, &h, sizeof h) != sizeof h || write(fd, p, len) != (ssize_t)len) die("write");
    free(p);
}

static void test_frames(void)
{
    int s[2], sz = 4 << 20, st; if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) die("socketpair");
    setsockopt(s[1], SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
    want_fmt = FMT_MJPEG; want_size = 1; streaming = true;
    frame(s[1], gen, 100); read_frames(s[0]); CHECK(slot && slot_len == 100);
    frame(s[1], gen - 1, 50); read_frames(s[0]); CHECK(slot_len == 100);      /* made for an earlier application */
    want_fmt = FMT_YUYV;
    frame(s[1], gen, 60); read_frames(s[0]); CHECK(slot_len == 100);          /* uncompressed must be exactly full size */
    pid_t p = fork();                                                         /* an absurd length ends the program */
    if (!p) { struct frame_hdr h = { gen, MAX_FRAME + 1 }; if (write(s[1], &h, sizeof h) < 0) _exit(9); read_frames(s[0]); _exit(0); }
    waitpid(p, &st, 0); CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 1);
}

int main(void)
{
    int j[2]; if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, j)) die("socketpair");
    jobs_fd = j[0];
    test_descriptors(); test_negotiation(j[1]); test_frames();
    return finish("usb");
}
