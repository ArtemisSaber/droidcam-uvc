/* Settings, picture conversion and the DroidCam protocol. Includes the source to reach its statics. */
#include "../phone.c"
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
    settings_from("# comment\nPHONE_IP=10.0.0.5\nPORT=5000\nROTATE=-90\nMIRROR=Yes\nFILL=1\nRESOLUTION=1080p\nFPS=24\nUNKNOWN=x\n");
    struct settings s = get_settings();
    CHECK(!strcmp(s.host, "10.0.0.5")); CHECK(s.port == 5000); CHECK(s.view.rot == 270);
    CHECK(s.view.mirror); CHECK(s.view.fill); CHECK(sizes[s.only].h == 1080); CHECK(s.fps == 24);
    settings_from("PHONE_IP=\nPORT=80\nROTATE=45\nMIRROR=no\nRESOLUTION=auto\nFPS=61\n");
    s = get_settings();                                /* bad values fall back to the defaults */
    CHECK(!*s.host); CHECK(s.port == 4747); CHECK(s.view.rot == 0); CHECK(!s.view.mirror);
    CHECK(s.only == ANY_SIZE); CHECK(s.fps == 0);
    char longline[700]; memset(longline, 'a', sizeof longline); memcpy(longline, "PHONE_IP=", 9); longline[sizeof longline - 1] = 0;
    settings_from(longline);
    CHECK(strlen(get_settings().host) < sizeof s.host);
    settings_from("");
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

int main(void)
{
    test_settings(); test_orient(); test_fit(); test_convert(); test_take(); test_read_length();
    return finish("phone");
}
