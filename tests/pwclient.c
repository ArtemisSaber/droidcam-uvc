/* A minimal application that uses a PipeWire camera. It links itself to the camera, so no session manager
 * is needed and it can never end up with another camera than the one it was told.
 * usage: pwclient NODE yuyv|mjpeg WIDTH HEIGHT FPS SECONDS OUTFILE
 * Overwrites OUTFILE with each picture for SECONDS, then prints how many there were. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

static struct pw_main_loop *loop; static struct pw_core *core; static struct pw_stream *stream;
static const char *want, *outfile; static uint32_t camera = SPA_ID_INVALID; static int frames; static bool linked;

static uint32_t ports[64][2]; static int nports;       /* port, its node */

static uint32_t port_of(uint32_t node)
{
    for (int i = 0; i < nports; i++) if (ports[i][1] == node) return ports[i][0];
    return SPA_ID_INVALID;
}
/* Once PipeWire has listed the ports of both sides. */
static void link_up(void)
{
    const uint32_t me = pw_stream_get_node_id(stream);
    if (linked || camera == SPA_ID_INVALID || me == SPA_ID_INVALID) return;
    const uint32_t out = port_of(camera), in = port_of(me);
    if (out == SPA_ID_INVALID || in == SPA_ID_INVALID) return;
    linked = true; char n[4][16]; const uint32_t v[4] = { camera, out, me, in };
    for (int i = 0; i < 4; i++) snprintf(n[i], sizeof n[i], "%u", v[i]);
    struct pw_properties *p = pw_properties_new(PW_KEY_LINK_OUTPUT_NODE, n[0], PW_KEY_LINK_OUTPUT_PORT, n[1],
                                                PW_KEY_LINK_INPUT_NODE, n[2], PW_KEY_LINK_INPUT_PORT, n[3], NULL);
    pw_core_create_object(core, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &p->dict, 0);
    pw_properties_free(p);
}
static void on_global(void *d, uint32_t id, uint32_t perm, const char *type, uint32_t ver, const struct spa_dict *props)
{
    (void)d; (void)perm; (void)ver; if (!props) return;
    const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME), *node = spa_dict_lookup(props, PW_KEY_NODE_ID);
    if (!strcmp(type, PW_TYPE_INTERFACE_Node) && name && !strcmp(name, want)) camera = id;
    if (!strcmp(type, PW_TYPE_INTERFACE_Port) && node && nports < 64) { ports[nports][0] = id; ports[nports++][1] = atoi(node); }
    link_up();
}
static void on_state(void *d, enum pw_stream_state o, enum pw_stream_state s, const char *e)
{
    (void)d; (void)o; if (e) fprintf(stderr, "stream: %s\n", e);
    if (s == PW_STREAM_STATE_PAUSED) link_up();
}
static void on_process(void *d)
{
    (void)d; struct pw_buffer *b = pw_stream_dequeue_buffer(stream); if (!b) return;
    struct spa_data *s = &b->buffer->datas[0]; FILE *f;
    if (s->data && s->chunk->size && (f = fopen(outfile, "wb"))) {
        fwrite((char *)s->data + s->chunk->offset, 1, s->chunk->size, f); fclose(f); frames++;
    }
    pw_stream_queue_buffer(stream, b);
}
static void on_end(void *d, uint64_t n) { (void)d; (void)n; pw_main_loop_quit(loop); }

int main(int argc, char **argv)
{
    if (argc != 8) return 2;
    want = argv[1]; outfile = argv[7];
    pw_init(NULL, NULL); loop = pw_main_loop_new(NULL); struct pw_loop *l = pw_main_loop_get_loop(loop);
    struct pw_context *ctx = pw_context_new(l, NULL, 0);
    if (!(core = pw_context_connect(ctx, NULL, 0))) { fprintf(stderr, "no PipeWire\n"); return 1; }
    static const struct pw_registry_events re = { PW_VERSION_REGISTRY_EVENTS, .global = on_global };
    static const struct pw_stream_events se = { PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .process = on_process };
    struct spa_hook rh = {0}, sh = {0};
    struct pw_registry *reg = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    stream = pw_stream_new(core, "test-app", pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CLASS, "Stream/Input/Video", NULL));
    pw_stream_add_listener(stream, &sh, &se, NULL);
    pw_registry_add_listener(reg, &rh, &re, NULL);
    uint8_t buf[1024]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    const struct spa_rectangle size = SPA_RECTANGLE(atoi(argv[3]), atoi(argv[4])); const struct spa_fraction rate = SPA_FRACTION(atoi(argv[5]), 1);
    const struct spa_pod *p = strcmp(argv[2], "yuyv")
        ? spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_mjpg), SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&rate))
        : spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_YUY2),
            SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&rate));
    if (pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS, &p, 1) < 0) return 1;
    struct timespec t = { atoi(argv[6]), 0 };
    pw_loop_update_timer(l, pw_loop_add_timer(l, on_end, NULL), &t, NULL, false);
    pw_main_loop_run(loop);
    printf("%d\n", frames);
    return frames ? 0 : 1;
}
