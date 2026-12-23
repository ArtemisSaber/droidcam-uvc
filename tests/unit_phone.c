/* Settings, picture conversion and the DroidCam protocol. Includes the source to reach its statics. */
#include "../phone.c"
#include <math.h>
#include "check.h"

static void settings_from(const char *text)
{
    static char path[] = "/tmp/droidcam-unit-XXXXXX"; static bool made;
    if (!made) { close(mkstemp(path)); made = true; g_conf = path; }
    FILE *f = fopen(path, "w"); fputs(text, f); fclose(f);
    usleep(110000);                                    /* the file is looked at ten times a second */
    load_settings();
    if (!*text) unlink(path);
}

static void test_settings(void)
{
    default_port = 4747;
    settings_from("# comment\nPHONE_IP=10.0.0.5\nPORT=5000\nROTATE=-90\nAUTO_ROTATE=yes\nMIRROR=Yes\nFILL=1\nCENTER_STAGE=yes\nSTABILIZE=yes\nRESOLUTION=1080p\nFPS=24\nUNKNOWN=x\n");
    struct settings s = get_settings();
    CHECK(!strcmp(s.host, "10.0.0.5")); CHECK(s.port == 5000); CHECK(s.view.rot == 270);
    CHECK(s.auto_rot); CHECK(s.view.mirror); CHECK(s.view.fill); CHECK(s.view.center); CHECK(s.view.steady); CHECK(sizes[s.only].h == 1080); CHECK(s.fps == 24);
    g_set.view.rot = 90;                               /* found by itself: other settings don't undo it, a new ROTATE does */
    settings_from("ROTATE=-90\nAUTO_ROTATE=yes\nMIRROR=no\n"); CHECK(get_settings().view.rot == 90);
    settings_from("ROTATE=180\nAUTO_ROTATE=yes\n"); CHECK(get_settings().view.rot == 180);
    settings_from("PHONE_IP=\nPORT=80\nROTATE=45\nMIRROR=no\nRESOLUTION=auto\nFPS=61\n");
    s = get_settings();                                /* bad values fall back to the defaults */
    CHECK(!*s.host); CHECK(s.port == 4747); CHECK(s.view.rot == 0); CHECK(!s.view.mirror); CHECK(!s.view.center);
    CHECK(s.only == ANY_SIZE); CHECK(s.fps == 0);
    char longline[700]; memset(longline, 'a', sizeof longline); memcpy(longline, "PHONE_IP=", 9); longline[sizeof longline - 1] = 0;
    settings_from(longline);
    CHECK(strlen(get_settings().host) < sizeof s.host);
    settings_from("");
}

static void test_mode(void)
{
    struct settings s = { .only = ANY_SIZE, .fps = 24 };
    CHECK(mode_for(&s).only == ANY_SIZE && mode_for(&s).fps == 24);
    s.view.center = true; CHECK(mode_for(&s).only == UP_TO_720P && mode_for(&s).fps == 24);
    s.only = LARGEST; CHECK(sizes[mode_for(&s).only].h == 720);
    s.only = 1; CHECK(sizes[mode_for(&s).only].h == 480);
    CHECK(!mode_for(&s).tall); s.view.rot = 180; CHECK(!mode_for(&s).tall);
    s.view.rot = 270; CHECK(mode_for(&s).tall); s.view.fill = true; CHECK(!mode_for(&s).tall);
}

static void test_orient(void)
{
    /* 2 x 3 picture, one letter per pixel:  ab / cd / ef */
    const char *in = "aaabbbcccdddeeefff";
    const struct { int rot; bool mirror; const char *out; } t[] = {
        { 0, false, "abcdef" }, { 0, true, "badcfe" }, { 90, false, "ecafdb" }, { 180, false, "fedcba" },
        { 270, false, "bdface" }, { 90, true, "acebdf" } };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        uint8_t out[18]; char got[7] = "";
        orient((const uint8_t *)in, 2, 3, out, t[i].rot, t[i].mirror);
        for (int p = 0; p < 6; p++) got[p] = out[p * 3];
        CHECK(!strcmp(got, t[i].out));
    }
}

static void test_fit(void)
{
    int w, h;
    fit_size(1280, 720, 640, 480, false, &w, &h); CHECK(w == 640 && h == 360);
    fit_size(1280, 720, 640, 480, true, &w, &h);  CHECK(w == 853 && h == 480);
    fit_size(720, 1280, 1280, 720, false, &w, &h); CHECK(w == 405 && h == 720);
    fit_size(4096, 2, 640, 480, false, &w, &h);   CHECK(w >= 1 && h >= 1);
}

static uint8_t *file(const char *name, size_t *len)
{
    FILE *f = fopen(name, "rb"); if (!f) die(name);
    fseek(f, 0, SEEK_END); *len = ftell(f); rewind(f);
    uint8_t *b = malloc(*len); if (fread(b, 1, *len, f) != *len) die(name);
    fclose(f); return b;
}
static int luma(const uint8_t *yuyv, int w, int x, int y) { return yuyv[(y * w + x) * 2]; }
static bool near(int a, int b) { return abs(a - b) <= 6; }
enum { RED = 81, GREEN = 145, BLUE = 41, WHITE = 235, BLACK = 16 };     /* the fixture's quarters, as luma */

static void test_convert(void)
{
    size_t len, ol = 0; uint8_t *jpg = file("tests/fixtures/1280x720.jpg", &len), *o;

    o = convert(jpg, len, FMT_MJPEG, 1280, 720, (struct view){0}, false, &ol);      /* untouched over USB */
    CHECK(o && ol == len && !memcmp(o, jpg, len)); free(o);
    o = convert(jpg, len, FMT_MJPEG, 1280, 720, (struct view){0}, true, &ol);       /* encoded again over Wi-Fi */
    CHECK(o && !(ol == len && !memcmp(o, jpg, len)));
    int w = 0, h = 0; if (o) picture_size(o, ol, &w, &h); CHECK(w == 1280 && h == 720); free(o);

    o = convert(jpg, len, FMT_YUYV, 640, 480, (struct view){0}, true, &ol);         /* 4:3 gets black bars */
    CHECK(o && ol == 640 * 480 * 2);
    if (o) { CHECK(near(luma(o, 640, 320, 20), BLACK)); CHECK(near(luma(o, 640, 160, 150), RED)); CHECK(near(luma(o, 640, 480, 150), GREEN));
             CHECK(near(luma(o, 640, 160, 330), BLUE)); CHECK(near(luma(o, 640, 480, 330), WHITE)); }
    free(o);
    o = convert(jpg, len, FMT_YUYV, 640, 480, (struct view){ .fill = true }, true, &ol);
    if (o) { CHECK(near(luma(o, 640, 100, 20), RED)); CHECK(near(luma(o, 640, 540, 460), WHITE)); }
    free(o);
    o = convert(jpg, len, FMT_YUYV, 1280, 720, (struct view){ .rot = 180 }, true, &ol);
    if (o) { CHECK(near(luma(o, 1280, 320, 180), WHITE)); CHECK(near(luma(o, 1280, 960, 540), RED)); }
    free(o);

    CHECK(!convert((const uint8_t *)"not a jpeg", 10, FMT_YUYV, 640, 480, (struct view){0}, true, &ol));
    srand(1);                                          /* damaged pictures must never crash it */
    for (int i = 0; i < 200; i++) {
        uint8_t *bad = malloc(len); memcpy(bad, jpg, len);
        for (int k = 0; k < 20; k++) bad[rand() % len] = rand();
        free(convert(bad, 1 + rand() % len, i & 1 ? FMT_YUYV : FMT_MJPEG, 640, 480, (struct view){ .rot = 90 * (i % 4) }, true, &ol));
        free(bad);
    }
    free(jpg);
}

static void test_take(void)
{
    int64_t due = 0;
    CHECK(take(&due, 60, 0)); CHECK(take(&due, 60, 0));     /* no limit */
    CHECK(take(&due, 30, 30)); CHECK(take(&due, 30, 30));   /* the phone sends no more than wanted */
    due = 0; CHECK(take(&due, 60, 15)); CHECK(!take(&due, 60, 15));
    usleep(70000); CHECK(take(&due, 60, 15));
}

static void test_read_length(void)
{
    int s[2]; uint32_t len; bool pic;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) die("socketpair");
    const uint8_t v5[] = { 0,0,0,0,0,0,0,9, 0,1,2,3 }, setup[] = { 255,255,255,255,255,255,255,255, 0,0,0,7 }, v3[] = { 4,3,0,0 };
    CHECK(write(s[1], v5, 12) == 12 && read_length(s[0], true, &len, &pic) && len == 0x010203 && pic);
    CHECK(write(s[1], setup, 12) == 12 && read_length(s[0], true, &len, &pic) && len == 7 && !pic);
    CHECK(write(s[1], v3, 4) == 4 && read_length(s[0], false, &len, &pic) && len == 0x0304 && pic);
    close(s[1]); CHECK(!read_length(s[0], true, &len, &pic)); close(s[0]);
}

/* tests/fixtures/face.jpg: a drawn face, its middle at 0.70, 0.45 and about 0.2 high. */
static int faces_in(const uint8_t *jpg, size_t len, int rot, struct box *f, int max)
{
    static tjhandle d; int w, h; double sure; uint8_t *p = small_picture(&d, jpg, len, TJPF_BGR, true, &w, &h);
    const int n = p ? faces_turned(p, w, h, rot, f, max, &sure) : 0; free(p); return n;
}

static void test_turning(void)
{
    struct turning t = {0};
    const double up[4] = { .91, .37, .83, .80 }, close_call[4] = { .91, .45, .67, .85 }, side[4] = { .3, .72, .85, .92 }, none[4] = {0}, unsure[4] = { 0, .65, 0, 0 };
    for (int i = 0; i < 10; i++) CHECK(better_turn(&t, i & 1 ? up : close_call, 0) == 0);      /* measured with a real face */
    CHECK(better_turn(&t, side, 0) == 0); CHECK(better_turn(&t, side, 0) == 0); CHECK(better_turn(&t, side, 0) == 270);
    CHECK(better_turn(&t, side, 0) == 0); CHECK(better_turn(&t, side, 0) == 0);                /* interrupted: starts over */
    CHECK(better_turn(&t, up, 0) == 0); CHECK(better_turn(&t, side, 0) == 0); CHECK(better_turn(&t, side, 0) == 0);
    CHECK(better_turn(&t, none, 0) == 0);
    for (int i = 0; i < 10; i++) CHECK(better_turn(&t, i & 1 ? none : unsure, 180) == 180);
    for (int i = 0; i < 3; i++) CHECK(better_turn(&t, close_call, 270) == (i < 2 ? 270 : 0));  /* back from a turn that looks good too */
}

static void test_faces(void)
{
    size_t len; uint8_t *jpg = file("tests/fixtures/face.jpg", &len); struct box f[4];
    tjhandle d = tjInitDecompress(), e = tjInitCompress(); int w = 1920, h = 1080;
    uint8_t *up = malloc(w * h * 3), *turned = malloc(w * h * 3);
    CHECK(!tjDecompress2(d, jpg, len, up, w, 0, h, TJPF_RGB, 0));
    for (int rot = 0; rot < 360; rot += 90) {          /* a phone held each way round */
        const bool side = rot % 180; unsigned char *j = NULL; unsigned long jl = 0;
        orient(up, w, h, turned, (360 - rot) % 360, false);
        CHECK(!tjCompress2(e, turned, side ? h : w, 0, side ? w : h, TJPF_RGB, &j, &jl, TJSAMP_420, 90, 0));
        const int n = faces_in(j, jl, rot, f, 4);
        CHECK(n == 1);
        if (n) { CHECK(fabs(f[0].x + f[0].w / 2 - .70) < .02); CHECK(fabs(f[0].y + f[0].h / 2 - .45) < .03); CHECK(fabs(f[0].h - .2) < .04); }
        tjFree(j);
    }
    free(up); free(turned); free(jpg); tjDestroy(d); tjDestroy(e);
    jpg = file("tests/fixtures/1280x720.jpg", &len);
    CHECK(faces_in(jpg, len, 0, f, 4) == 0); CHECK(faces_in(jpg, 100, 0, f, 4) == 0); free(jpg);
}

static bool inside(struct box b) { return b.w > 0 && b.h > 0 && b.x >= 0 && b.y >= 0 && b.x + b.w <= 1.000001 && b.y + b.h <= 1.000001; }

static void test_framing(void)
{
    const double W = 16 / 9., T = 9 / 16., S = 4 / 3.;
    struct box v = frame_faces(NULL, 0, W, W);         /* nobody: everything */
    CHECK(fabs(v.w - 1) < 1e-9 && fabs(v.h - 1) < 1e-9);
    v = frame_faces(NULL, 0, W, S); CHECK(fabs(v.w - .75) < 1e-9 && fabs(v.h - 1) < 1e-9 && fabs(v.x - .125) < 1e-9);
    v = frame_faces(NULL, 0, T, W); CHECK(fabs(v.w - 1) < 1e-9 && fabs(v.w * T / v.h - W) < 1e-9);

    const struct box one = { .6, .35, .1, .2 }, corner = { .95, 0, .05, .1 };
    v = frame_faces(&one, 1, W, W);
    CHECK(inside(v)); CHECK(fabs(v.h - .5) < .01); CHECK(fabs(v.x + v.w / 2 - .65) < .01);
    /* Somebody at a desk, close to the phone: still zoomed in, and with room to follow both ways. */
    for (double x = .35; x < .7; x += .1) {
        const struct box near_by = { x - .07, .22, .14, .31 };
        v = frame_faces(&near_by, 1, W, W);
        CHECK(inside(v)); CHECK(v.h > .7 && v.h < .76); CHECK(fabs(v.x + v.w / 2 - fmin(fmax(x, v.w / 2), 1 - v.w / 2)) < .001);
        CHECK(v.y < near_by.y && v.y + v.h > near_by.y + near_by.h);
    }
    const struct box upright = { .4, .3, .25, .2 };    /* in an upright picture too */
    v = frame_faces(&upright, 1, T, T); CHECK(inside(v)); CHECK(v.h > .48 && v.h < .7 && v.x < .4 && v.x + v.w > .65);
    const struct box huge = { .3, .1, .4, .7 };
    v = frame_faces(&huge, 1, W, W); CHECK(v.y <= .1 && v.y + v.h >= .8);                      /* never cut off */
    v = frame_faces(&corner, 1, W, W); CHECK(inside(v)); CHECK(fabs(v.h - .5) < 1e-9);         /* never closer than 2x */
    struct box two[2] = { { .2, .4, .08, .16 }, { .7, .4, .08, .16 } };
    v = frame_faces(two, 2, W, W); CHECK(v.x < .2 && v.x + v.w > .78);                         /* both are in view */
    two[1].h = .05; two[1].w = .03;
    v = frame_faces(two, 2, W, W); CHECK(v.x + v.w < .7);                                      /* far in the background */

    struct framing f = {0}; const struct box face = { .7, .5, .05, .1 };
    const struct box goal = frame_faces(&face, 1, W, W), all = frame_faces(NULL, 0, W, W); struct box last = all;
    double fastest = 0;
    for (int i = 0; i < 150; i++) {                    /* 5 seconds at 30 fps */
        v = follow(&f, goal, W, W, 1 / 30.);
        CHECK(inside(v)); fastest = fmax(fastest, fabs(v.x - last.x)); last = v;
        if (i == 15) CHECK(v.h > .99);                 /* waits before zooming in */
    }
    CHECK(fabs(v.x - goal.x) < .01 && fabs(v.h - goal.h) < .01); CHECK(fastest < .03);         /* gets there, without a jump */
    struct box nod = goal; nod.y += .02; nod.x += .02;
    for (int i = 0; i < 60; i++) v = follow(&f, nod, W, W, 1 / 30.);
    CHECK(fabs(v.x - goal.x) < .01 && fabs(v.y - goal.y) < .01);                               /* small moves are ignored */
    v = follow(&f, all, W, W, 1000); CHECK(inside(v) && v.h > .99);                            /* a long pause */
}

static void test_crop(void)
{
    size_t len, ol = 0; uint8_t *jpg = file("tests/fixtures/1280x720.jpg", &len), *o;
    struct view v = { .fill = true, .crop = { .5, 0, .5, .5 } };     /* the green quarter */
    o = convert(jpg, len, FMT_YUYV, 640, 480, v, true, &ol);
    CHECK(o && near(luma(o, 640, 20, 20), GREEN) && near(luma(o, 640, 620, 460), GREEN)); free(o);
    v.mirror = true;                                   /* still the green one */
    o = convert(jpg, len, FMT_YUYV, 1280, 720, v, true, &ol);
    CHECK(o && near(luma(o, 1280, 20, 20), GREEN) && near(luma(o, 1280, 1260, 700), GREEN)); free(o);
    v = (struct view){ .rot = 180, .crop = { 0, 0, .5, .5 } };       /* of the turned picture: white */
    o = convert(jpg, len, FMT_YUYV, 640, 480, v, true, &ol);
    CHECK(o && near(luma(o, 640, 320, 240), WHITE)); free(o);
    v = (struct view){ .crop = { 0, 0, 1, 1 } };       /* everything: as if there were none */
    o = convert(jpg, len, FMT_MJPEG, 1280, 720, v, false, &ol);
    CHECK(o && ol == len); free(o);
    v.crop = (struct box){ .3, .3, .5, .5 };
    o = convert(jpg, len, FMT_MJPEG, 1280, 720, v, false, &ol);
    int w = 0, h = 0; if (o) picture_size(o, ol, &w, &h);
    CHECK(w == 1280 && h == 720 && ol != len); free(o); free(jpg);
}

/* A wall with detail, seen from a camera that is off by x, y pixels, and somebody plain-coloured but noisy in front. */
static double wall(double x, double y)
{
    return 128 + 30 * sin(x * .11) * cos(y * .13) + 25 * sin(x * .043 + y * .071) + 20 * cos(x * .19 - y * .17);
}
static void scene(uint8_t *grey, int w, int h, double x, double y, double person)
{
    for (int r = 0; r < h; r++) for (int c = 0; c < w; c++) {
        const bool body = person >= 0 && c > person && c < person + w * .4 && r > h * .25;
        grey[r * w + c] = body ? 90 + 60 * sin((c - person) * .3) * sin(r * .27) : wall(c - x, r - y);
    }
}

/* The same wall after the camera also rolled, around its middle. */
static void rolled(uint8_t *grey, int w, int h, double x, double y, double roll)
{
    const double c = cos(roll), s = sin(roll);
    for (int r = 0; r < h; r++) for (int k = 0; k < w; k++) {
        const double px = k - w / 2. - x, py = r - h / 2. - y;
        grey[r * w + k] = wall(c * px + s * py + w / 2., -s * px + c * py + h / 2.);
    }
}

static void test_moved(void)
{
    enum { W = 480, H = 270 }; static uint8_t a[W * H], b[W * H]; struct motion m;
    const double t[][3] = { { 0, 0, 0 }, { .3, -.2, 0 }, { 2.4, 1.7, 0 }, { -6.2, 5.5, 0 }, { 19.3, -14.6, 0 }, { 0, 0, .01 }, { 3.1, -9.4, -.015 } };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        rolled(a, W, H, 0, 0, 0); rolled(b, W, H, t[i][0], t[i][1], t[i][2]);
        CHECK(picture_moved(a, b, W, H, NULL, NULL, &m));
        CHECK(fabs(m.x - t[i][0]) < .08 && fabs(m.y - t[i][1]) < .08 && fabs(m.roll - t[i][2]) < .0004);
    }
    for (int i = 0; i < W * H; i++) b[i] = a[i] * .97;                        /* the light changes: no movement */
    CHECK(picture_moved(a, b, W, H, NULL, NULL, &m)); CHECK(fabs(m.x) < .1 && fabs(m.y) < .1);
    scene(a, W, H, 0, 0, 100); scene(b, W, H, 0, 0, 104);                     /* somebody moves, the camera doesn't */
    picture_moved(a, b, W, H, NULL, NULL, &m); CHECK(fabs(m.x) < .1 && fabs(m.y) < .1 && fabs(m.roll) < .001);
    memset(a, 120, sizeof a); memset(b, 120, sizeof b);                       /* a plain wall: nothing to go by */
    CHECK(!picture_moved(a, b, W, H, NULL, NULL, &m)); CHECK(m.x == 0 && m.y == 0 && m.roll == 0);
}

/* Where a place on the wall is in the view, as fractions of the view's height. */
static void seen_at(const struct view *v, double aspect, double x, double y, double *ox, double *oy)
{
    const double px = (x - v->crop.x - v->crop.w / 2) * aspect, py = y - v->crop.y - v->crop.h / 2, c = cos(v->roll), s = sin(v->roll);
    *ox = (c * px + s * py) / v->crop.h; *oy = (-s * px + c * py) / v->crop.h;
}

/* Shake a camera hard, with roll, and see how much of it is left in the view, each way round. */
static void test_steady(void)
{
    enum { W = 640, H = 360, N = 30 }; static uint8_t g[W * H]; tjhandle e = tjInitCompress();
    for (int rot = 0; rot < 360; rot += 90) {
        struct stage s = {0}; double raw = 0, left = 0, was[2][4] = {{0}};
        const double A = rot % 180 ? (double)H / W : (double)W / H;
        for (int i = 0; i < N; i++) {
            const double x = 11 * sin(i * .9), y = 7 * cos(i * 1.1), roll = .012 * sin(i * .7);      /* about 5 times a second */
            rolled(g, W, H, x, y, roll);
            unsigned char *j = NULL; unsigned long jl = 0;
            CHECK(!tjCompress2(e, g, W, 0, H, TJPF_GRAY, &j, &jl, TJSAMP_GRAY, 85, 0));
            const struct view plain = { .rot = rot, .crop = { .05, .05, .9, .9 } };
            const struct view v = choose_part(&s, j, jl, W, H, (struct view){ .rot = rot, .steady = true }, W, H, 1000000 + i * 33333LL);
            tjFree(j); CHECK(inside(v.crop)); CHECK(fabs(v.crop.w - .9) < 1e-6 && fabs(v.crop.h - .9) < 1e-6);
            for (int p = 0; p < 2; p++) {              /* two marks on the wall */
                const double qx = p ? 180 : -180, qy = p ? 90 : -90, c = cos(roll), k = sin(roll);
                double mx = (W / 2. + x + c * qx - k * qy) / W, my = (H / 2. + y + k * qx + c * qy) / H, to[4];
                turn(rot, &mx, &my);
                seen_at(&v, A, mx, my, &to[0], &to[1]); seen_at(&plain, A, mx, my, &to[2], &to[3]);
                if (i > 5) { left += hypot(to[0] - was[p][0], to[1] - was[p][1]); raw += hypot(to[2] - was[p][2], to[3] - was[p][3]); }
                memcpy(was[p], to, sizeof to);
            }
        }
        CHECK(left < raw * .15);
        end_stage(&s);
    }
    tjDestroy(e);
    struct motion k = {0}; const struct box all = { 0, 0, 1, 1 };             /* carried away: it gives in, and never leaves the picture */
    for (int i = 0; i < 100; i++) { steady_shift(&k, (struct motion){ .02, 0, .01 }, 1 / 30.); CHECK(inside(steady_view(all, &k, 16 / 9.))); CHECK(k.roll <= STEADY_ROLL); }
    CHECK(k.x < .051);
    for (int i = 0; i < 300; i++) { steady_shift(&k, (struct motion){0}, 1 / 30.); steady_view(all, &k, 16 / 9.); }
    CHECK(fabs(k.x) < .001 && fabs(k.roll) < .001);
}

/* Turned upside down and mirrored in one go must be what turning first gives. */
static void test_flips(void)
{
    enum { W = 64, H = 48, w = 40, h = 30 }; static uint8_t in[W * H * 3], up[W * H * 3], a[w * h * 3], b[w * h * 3];
    for (size_t i = 0; i < sizeof in; i++) in[i] = i * 7919 >> 3;
    const struct box r = { 5.3, 2.7, 50, 37.5 };
    orient(in, W, H, up, 0, true);
    for (int k = 0; k < 2; k++) {
        CHECK(place(up, W, H, false, r, k * .03, a, w, h, w, h) && place(in, W, H, true, r, k * .03, b, w, h, w, h)); CHECK(!memcmp(a, b, sizeof a));
    }
    /* Turning the part along with the picture gives the picture before it turned. */
    enum { PW = 480, PH = 270 }; static uint8_t g[2][PW * PH], c[2][PW * PH * 3], o[2][320 * 180 * 3]; const struct box part = { 80, 45, 320, 180 };
    rolled(g[0], PW, PH, 0, 0, 0); rolled(g[1], PW, PH, 0, 0, .03);
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < PW * PH * 3; i++) c[k][i] = g[k][i / 3];
        CHECK(place(c[k], PW, PH, false, part, k * .03, o[k], 320, 180, 320, 180));
    }
    int worst = 0; for (size_t i = 0; i < sizeof o[0]; i++) worst = abs(o[0][i] - o[1][i]) > worst ? abs(o[0][i] - o[1][i]) : worst;
    CHECK(worst < 8);
}

/* Turning only the shown part must give the same as turning everything first. */
static void test_turned_part(void)
{
    enum { W = 640, H = 360, w = 180, h = 320 }; size_t len = 0, ol; unsigned char *j = NULL; unsigned long jl = 0;
    static uint8_t g[W * H], full[W * H * 3], up[W * H * 3], want[w * h * 3]; tjhandle e = tjInitCompress(), d = tjInitDecompress();
    rolled(g, W, H, 0, 0, 0);
    CHECK(!tjCompress2(e, g, W, 0, H, TJPF_GRAY, &j, &jl, TJSAMP_GRAY, 90, 0)); len = jl;
    CHECK(!tjDecompress2(d, j, len, full, W, 0, H, TJPF_RGB, TJFLAG_FASTDCT));
    const struct box parts[] = { { .25, .25, .5, .5 }, { 0, 0, .5, .5 }, { .5, .5, .5, .5 } };
    for (int i = 0; i < 24; i++) {
        struct view v = { .rot = i & 1 ? 90 : 270, .mirror = i & 2, .roll = i & 4 ? .03 : 0, .crop = parts[i / 8] };
        orient(full, W, H, up, v.rot, v.mirror);
        struct box r = { v.crop.x * H, v.crop.y * W, v.crop.w * H, v.crop.h * W }; if (v.mirror) r.x = H - r.x - r.w;
        CHECK(place(up, H, W, false, r, v.mirror ? -v.roll : v.roll, want, w, h, w, h));
        uint8_t *a = convert(j, len, FMT_YUYV, w, h, v, true, &ol), *b = rgb_to_yuyv(want, w, h); int worst = 0;
        for (int k = 0; a && k < w * h * 2; k++) worst = abs(a[k] - b[k]) > worst ? abs(a[k] - b[k]) : worst;
        CHECK(a && worst <= 1); free(a); free(b);
    }
    tjFree(j); tjDestroy(e); tjDestroy(d);
}

int main(void)
{
    test_turned_part(); test_turning();
    test_moved(); test_steady(); test_flips();
    test_faces(); test_framing(); test_crop();
    test_settings(); test_mode(); test_orient(); test_fit(); test_convert(); test_take(); test_read_length();
    return finish("phone");
}
