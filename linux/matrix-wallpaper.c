#define _GNU_SOURCE
#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "matrix-faces.h"

#define MAX_FACE_PTS 320

#define MAX_OUTPUTS 8
#define NUM_STREAMS 165
#define BALANCED_STREAMS 95
#define TAIL_LEN 14
#define SPRITE_SIZE 48
#define FRAME_MS 42 /* ~24 FPS cinematic & cool */

#define WORLD_X 3.4
#define WORLD_Y 2.4
#define Z_NEAR 0.30
#define Z_FAR 8.0

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_reload_colors = 0;

static int g_frame_ms = FRAME_MS;
static bool g_paused = false;
static int g_quality = 1; /* 1 = full, 0 = balanced/light */

static void on_signal(int sig) {
    if (sig == SIGUSR1) {
        g_reload_colors = 1;
    } else {
        g_running = 0;
    }
}

struct theme_palette {
    double tier[5][3];    /* 0=shadow, 1=deep, 2=primary, 3=bright, 4=glitch */
    double halo[3];       /* neon glow around glyphs */
    double void_c[3];     /* radial bg center */
    double void_m[3];     /* radial bg mid */
    double void_e[3];     /* radial bg edge */
};

static struct theme_palette g_theme;

static bool parse_hex_rgb(const char *hex, double out[3]) {
    if (!hex) return false;
    if (hex[0] == '#') hex++;
    if (strlen(hex) < 6) return false;
    unsigned int r = 0, g = 0, b = 0;
    if (sscanf(hex, "%2x%2x%2x", &r, &g, &b) != 3) return false;
    out[0] = r / 255.0;
    out[1] = g / 255.0;
    out[2] = b / 255.0;
    return true;
}

static void load_theme_colors(void) {
    /* Default purple Matrix palette */
    parse_hex_rgb("#2E044E", g_theme.tier[0]);
    parse_hex_rgb("#8B28E0", g_theme.tier[1]);
    parse_hex_rgb("#C084FC", g_theme.tier[2]);
    parse_hex_rgb("#F5D0FE", g_theme.tier[3]);
    parse_hex_rgb("#F43F94", g_theme.tier[4]);
    parse_hex_rgb("#A855F7", g_theme.halo);
    parse_hex_rgb("#140426", g_theme.void_c);
    parse_hex_rgb("#080210", g_theme.void_m);
    parse_hex_rgb("#030007", g_theme.void_e);

    const char *home = getenv("HOME");
    if (!home) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/.config/matrix-theme/colors.conf", home);
    FILE *fp = fopen(path, "r");
    if (!fp) return;

    /* Reset performance defaults before reading config */
    g_frame_ms = FRAME_MS;
    g_paused = false;
    g_quality = 1;

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char key[64], val[64];
        if (sscanf(line, "%63[^=]=%63s", key, val) == 2) {
            if (strcmp(key, "dark") == 0)        parse_hex_rgb(val, g_theme.tier[0]);
            else if (strcmp(key, "deep") == 0)   parse_hex_rgb(val, g_theme.tier[1]);
            else if (strcmp(key, "primary") == 0) parse_hex_rgb(val, g_theme.tier[2]);
            else if (strcmp(key, "bright") == 0) parse_hex_rgb(val, g_theme.tier[3]);
            else if (strcmp(key, "glitch") == 0) parse_hex_rgb(val, g_theme.tier[4]);
            else if (strcmp(key, "mid") == 0)    parse_hex_rgb(val, g_theme.halo);
            else if (strcmp(key, "void_center") == 0) parse_hex_rgb(val, g_theme.void_c);
            else if (strcmp(key, "void_mid") == 0)    parse_hex_rgb(val, g_theme.void_m);
            else if (strcmp(key, "void_edge") == 0)   parse_hex_rgb(val, g_theme.void_e);
            else if (strcmp(key, "frame_ms") == 0) {
                int ms = atoi(val);
                if (ms < 16) ms = 16;
                if (ms > 1000) ms = 1000;
                g_frame_ms = ms;
            } else if (strcmp(key, "paused") == 0) {
                g_paused = (atoi(val) != 0);
            } else if (strcmp(key, "quality") == 0) {
                g_quality = (atoi(val) != 0) ? 1 : 0;
            }
        }
    }
    fclose(fp);
}

/* Authentic Matrix film character set:
 * Indices 0..46 are Katakana + 日 (horizontally mirrored during sprite bake just like the films!)
 * Indices 47..69 are Matrix numerals, Latin, and geometric symbols.
 */
#define KATAKANA_MIRROR_COUNT 47
static const char *GLYPHS[] = {
    "ｱ","ｲ","ｳ","ｴ","ｵ","ｶ","ｷ","ｸ","ｹ","ｺ",
    "ｻ","ｼ","ｽ","ｾ","ｿ","ﾀ","ﾁ","ﾂ","ﾃ","ﾄ",
    "ﾅ","ﾆ","ﾇ","ﾈ","ﾉ","ﾊ","ﾋ","ﾌ","ﾍ","ﾎ",
    "ﾏ","ﾐ","ﾑ","ﾒ","ﾓ","ﾔ","ﾕ","ﾖ","ﾗ","ﾘ",
    "ﾙ","ﾚ","ﾛ","ﾜ","ｦ","ﾝ","日",
    "0","1","2","3","4","5","7","8","9","Z",
    ":",".","\"","=","*","+","-","<",">","¦","|","ｰ"
};
#define NUM_GLYPHS ((int)(sizeof(GLYPHS) / sizeof(GLYPHS[0])))

/* 5 pre-rendered color tiers:
 * 0 = 3D extrusion shadow (#3b0764)
 * 1 = deep violet tail   (#7e22ce)
 * 2 = neon purple body   (#c084fc)
 * 3 = bright head        (#f5d0fe)
 * 4 = haunted glitch echo (#fb7185 crimson-violet corruption)
 */
static cairo_surface_t *g_sprites[5][NUM_GLYPHS];

static void init_glyph_sprites(void) {
    PangoFontDescription *desc = pango_font_description_from_string("JetBrains Mono Bold 26");

    for (int tier = 0; tier < 5; tier++) {
        for (int i = 0; i < NUM_GLYPHS; i++) {
            if (g_sprites[tier][i]) {
                cairo_surface_destroy(g_sprites[tier][i]);
                g_sprites[tier][i] = NULL;
            }
            cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, SPRITE_SIZE, SPRITE_SIZE);
            cairo_t *cr = cairo_create(surf);
            PangoLayout *layout = pango_cairo_create_layout(cr);
            pango_layout_set_font_description(layout, desc);
            pango_layout_set_text(layout, GLYPHS[i], -1);

            int tw = 0, th = 0;
            pango_layout_get_pixel_size(layout, &tw, &th);
            double ox = (SPRITE_SIZE - tw) * 0.5;
            double oy = (SPRITE_SIZE - th) * 0.5;

            /* Mirror Katakana horizontally just like the original Matrix film digital rain */
            if (i < KATAKANA_MIRROR_COUNT) {
                cairo_translate(cr, SPRITE_SIZE, 0.0);
                cairo_scale(cr, -1.0, 1.0);
            }

            /* Subtle neon halo for bright head, neon body, and glitch */
            if (tier >= 2) {
                const double *hc = (tier == 4) ? g_theme.tier[4] : g_theme.halo;
                cairo_set_source_rgba(cr, hc[0], hc[1], hc[2], tier == 3 ? 0.45 : 0.22);
                for (int dx = -2; dx <= 2; dx += 2) {
                    for (int dy = -2; dy <= 2; dy += 2) {
                        if (dx == 0 && dy == 0) continue;
                        cairo_move_to(cr, ox + dx, oy + dy);
                        pango_cairo_show_layout(cr, layout);
                    }
                }
            }

            cairo_set_source_rgb(cr, g_theme.tier[tier][0], g_theme.tier[tier][1], g_theme.tier[tier][2]);
            cairo_move_to(cr, ox, oy);
            pango_cairo_show_layout(cr, layout);

            g_object_unref(layout);
            cairo_destroy(cr);
            g_sprites[tier][i] = surf;
        }
    }

    pango_font_description_free(desc);
}

static void destroy_glyph_sprites(void) {
    for (int tier = 0; tier < 5; tier++) {
        for (int i = 0; i < NUM_GLYPHS; i++) {
            if (g_sprites[tier][i]) {
                cairo_surface_destroy(g_sprites[tier][i]);
                g_sprites[tier][i] = NULL;
            }
        }
    }
}

static double rand01(void) {
    return (double)rand() / (double)RAND_MAX;
}

struct stream3d {
    double x, y, z;
    double fall_speed;
    double spacing;
    int glyphs[TAIL_LEN];
    double mut_timer;
    double cam_z; /* sorted depth in camera space */
};

struct shm_buf {
    struct wl_buffer *wl_buf;
    void *data;
    size_t size;
    int width;
    int height;
    int stride;
    bool busy;
};

static const char *GHOST_WHISPERS[] = {
    "WAKE UP",
    "WE ARE STILL HERE",
    "DO NOT LOOK AWAY",
    "SIGNAL CORRUPTED",
    "WHO IS WATCHING",
    "GHOST IN THE MACHINE",
    "TRACE DETECTED",
    "THERE IS NO SPOON",
    "SYSTEM POSSESSED",
    "IT SEES YOU"
};
#define NUM_WHISPERS ((int)(sizeof(GHOST_WHISPERS) / sizeof(GHOST_WHISPERS[0])))

struct face_particle {
    double start_x, start_y, start_z;
    double fall_v;
    int glyph;
    double mut_timer;
};

struct face_event {
    bool active;
    bool subliminal;    /* brief peripheral phantom flash */
    int face_idx;
    int last_face_idx;
    double timer;       /* elapsed in current event, or countdown if !active */
    double anchor_x;
    double anchor_y;
    double anchor_z;
    struct face_particle parts[MAX_FACE_PTS];
};

struct whisper_event {
    bool active;
    int text_idx;
    double timer;
    double duration;
    double nx, ny;      /* normalized screen coords */
};

struct glitch_state {
    double timer;       /* countdown to next glitch burst */
    double active_time; /* remaining burst duration */
    double slice_y;
    double slice_h;
    double shear_x;
    bool blackout;
};

struct output_state {
    bool in_use;
    bool needs_recreate;
    uint32_t global_name;
    struct wl_output *wl_output;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    int width;
    int height;
    bool configured;

    struct shm_buf bufs[2];
    cairo_surface_t *canvas;
    cairo_surface_t *bg_cache;
    cairo_t *cr;
    PangoLayout *whisper_layout;

    struct stream3d streams[NUM_STREAMS];
    int order[NUM_STREAMS];
    struct face_event face;
    struct whisper_event whisper;
    struct glitch_state glitch;
    double elapsed;
};

struct app_state {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct output_state outputs[MAX_OUTPUTS];
    int output_count;
};

static struct app_state g_app;

static void reset_stream(struct stream3d *s, double z_min, double z_max) {
    s->x = (rand01() * 2.0 - 1.0) * WORLD_X;
    s->y = (rand01() * 2.0 - 1.0) * WORLD_Y - 0.6;
    s->z = z_min + rand01() * (z_max - z_min);
    s->fall_speed = 0.45 + rand01() * 0.70;
    s->spacing = 0.115 + rand01() * 0.035;
    s->mut_timer = rand01() * 0.09;
    for (int k = 0; k < TAIL_LEN; k++) {
        s->glyphs[k] = rand() % NUM_GLYPHS;
    }
}

static void shm_buf_release(void *data, struct wl_buffer *wl_buffer) {
    (void)wl_buffer;
    struct shm_buf *b = data;
    b->busy = false;
}

static const struct wl_buffer_listener shm_buf_listener = {
    .release = shm_buf_release,
};

static void destroy_shm_buf(struct shm_buf *b) {
    if (b->wl_buf) { wl_buffer_destroy(b->wl_buf); b->wl_buf = NULL; }
    if (b->data && b->data != MAP_FAILED) { munmap(b->data, b->size); b->data = NULL; }
    b->size = 0;
    b->busy = false;
}

static bool create_shm_buf(struct wl_shm *shm, struct shm_buf *b, int width, int height) {
    destroy_shm_buf(b);
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width);
    size_t size = (size_t)stride * (size_t)height;

    int fd = memfd_create("matrix-wallpaper", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return false; }

    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return false; }

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int)size);
    b->wl_buf = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    wl_buffer_add_listener(b->wl_buf, &shm_buf_listener, b);
    b->data = data;
    b->size = size;
    b->width = width;
    b->height = height;
    b->stride = stride;
    b->busy = false;
    return true;
}

static void rebuild_output_bg(struct output_state *out) {
    if (!out->width || !out->height) return;
    if (out->bg_cache) { cairo_surface_destroy(out->bg_cache); out->bg_cache = NULL; }
    out->bg_cache = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, out->width, out->height);
    cairo_t *bcr = cairo_create(out->bg_cache);
    cairo_pattern_t *bg = cairo_pattern_create_radial(
        out->width * 0.5, out->height * 0.5, 16.0,
        out->width * 0.5, out->height * 0.5, out->width * 0.68
    );
    cairo_pattern_add_color_stop_rgb(bg, 0.0,  g_theme.void_c[0], g_theme.void_c[1], g_theme.void_c[2]);
    cairo_pattern_add_color_stop_rgb(bg, 0.55, g_theme.void_m[0], g_theme.void_m[1], g_theme.void_m[2]);
    cairo_pattern_add_color_stop_rgb(bg, 1.0,  g_theme.void_e[0], g_theme.void_e[1], g_theme.void_e[2]);
    cairo_set_source(bcr, bg);
    cairo_paint(bcr);
    cairo_pattern_destroy(bg);

    /* Subtle CRT scanlines (baked once = 0 runtime CPU cost) */
    cairo_set_source_rgba(bcr, 0.0, 0.0, 0.0, 0.22);
    for (int y = 0; y < out->height; y += 3) {
        cairo_rectangle(bcr, 0, y, out->width, 1);
    }
    cairo_fill(bcr);

    cairo_destroy(bcr);
    cairo_surface_flush(out->bg_cache);
}

static void init_output_canvas(struct app_state *app, struct output_state *out, int width, int height) {
    if (out->width == width && out->height == height && out->canvas) return;

    if (out->whisper_layout) { g_object_unref(out->whisper_layout); out->whisper_layout = NULL; }
    if (out->cr) { cairo_destroy(out->cr); out->cr = NULL; }
    if (out->canvas) { cairo_surface_destroy(out->canvas); out->canvas = NULL; }
    if (out->bg_cache) { cairo_surface_destroy(out->bg_cache); out->bg_cache = NULL; }

    out->width = width;
    out->height = height;
    create_shm_buf(app->shm, &out->bufs[0], width, height);
    create_shm_buf(app->shm, &out->bufs[1], width, height);

    out->canvas = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    out->cr = cairo_create(out->canvas);

    out->whisper_layout = pango_cairo_create_layout(out->cr);
    PangoFontDescription *wdesc = pango_font_description_from_string("JetBrains Mono Bold 18");
    pango_layout_set_font_description(out->whisper_layout, wdesc);
    pango_font_description_free(wdesc);

    rebuild_output_bg(out);

    for (int i = 0; i < NUM_STREAMS; i++) {
        reset_stream(&out->streams[i], Z_NEAR + 0.2, Z_FAR);
        out->order[i] = i;
    }
    out->face.active = false;
    out->face.subliminal = false;
    out->face.last_face_idx = -1;
    out->face.timer = 3.5; /* first Matrix face coalesces ~3.5s after start */
    out->whisper.active = false;
    out->whisper.timer = 6.0;
    out->glitch.timer = 2.8;
    out->glitch.active_time = 0.0;
    out->elapsed = 0.0;
}

static void start_face_event(struct output_state *out, double cam_x, double cam_y, bool subliminal) {
    struct face_event *fe = &out->face;
    int idx = rand() % NUM_MATRIX_FACES;
    if (NUM_MATRIX_FACES > 1 && idx == fe->last_face_idx) {
        idx = (idx + 1 + rand() % (NUM_MATRIX_FACES - 1)) % NUM_MATRIX_FACES;
    }
    fe->active = true;
    fe->subliminal = subliminal;
    fe->face_idx = idx;
    fe->last_face_idx = idx;
    fe->timer = 0.0;
    if (subliminal) {
        /* Peripheral phantom flash off to left or right */
        double side = (rand() % 2 == 0) ? -1.0 : 1.0;
        fe->anchor_x = cam_x + side * (0.65 + rand01() * 0.45);
        fe->anchor_y = cam_y + (rand01() * 2.0 - 1.0) * 0.25;
        fe->anchor_z = 2.35;
    } else {
        fe->anchor_x = cam_x + (rand01() * 2.0 - 1.0) * 0.30;
        fe->anchor_y = cam_y - 0.05;
        fe->anchor_z = 2.35; /* creeps closer toward the user while staring! */
    }

    const struct face_def *fd = &MATRIX_FACES[idx];
    int n = fd->count < MAX_FACE_PTS ? fd->count : MAX_FACE_PTS;
    for (int i = 0; i < n; i++) {
        /* Start scattered in the rain above & around the face */
        fe->parts[i].start_x = fd->pts[i].x * 1.15 + (rand01() * 2.0 - 1.0) * 1.1;
        fe->parts[i].start_y = fd->pts[i].y * 1.15 - 1.2 - rand01() * 1.6;
        fe->parts[i].start_z = (rand01() * 2.0 - 1.0) * 1.4;
        fe->parts[i].fall_v  = 0.75 + rand01() * 0.95;
        fe->parts[i].glyph   = rand() % NUM_GLYPHS;
        fe->parts[i].mut_timer = rand01() * 0.10;
    }
}

static double smoothstep(double x) {
    if (x <= 0.0) return 0.0;
    if (x >= 1.0) return 1.0;
    return x * x * (3.0 - 2.0 * x);
}

static inline void draw_sprite(cairo_t *cr, cairo_surface_t *spr,
                               double sx, double sy, double px_size, double alpha) {
    if (alpha <= 0.02 || px_size < 3.0) return;
    double sc = px_size / (double)SPRITE_SIZE;
    cairo_save(cr);
    cairo_translate(cr, sx - px_size * 0.5, sy - px_size * 0.5);
    cairo_scale(cr, sc, sc);
    cairo_set_source_surface(cr, spr, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_FAST);
    cairo_paint_with_alpha(cr, alpha);
    cairo_restore(cr);
}

static void render_output(struct output_state *out, double dt) {
    if (!out->configured || !out->canvas || !out->cr) return;

    struct shm_buf *b = NULL;
    if (!out->bufs[0].busy) b = &out->bufs[0];
    else if (!out->bufs[1].busy) b = &out->bufs[1];
    if (!b || !b->wl_buf) return;

    out->elapsed += dt;
    double t = out->elapsed;

    /* Smooth cinematic flight path: weaving, banking, and flying forward through the 3D glyphs */
    double fly_speed = 0.72 + 0.18 * sin(t * 0.23);
    double cam_x = sin(t * 0.27) * 0.75 + sin(t * 0.11) * 0.35;
    double cam_y = cos(t * 0.19) * 0.28;
    double yaw   = sin(t * 0.21) * 0.26;   /* ~±15 deg left/right look-around */
    double pitch = sin(t * 0.15) * 0.10;   /* ~±6 deg gentle pitch */
    double roll  = sin(t * 0.27) * 0.065;  /* banking into turns */

    double cy_yaw = cos(yaw),   sy_yaw = sin(yaw);
    double cp_pit = cos(pitch), sp_pit = sin(pitch);
    double cr_rol = cos(roll),  sr_rol = sin(roll);

    int active_streams = (g_quality <= 0) ? BALANCED_STREAMS : NUM_STREAMS;

    /* Update 3D streams (move forward relative to camera + fall downward + mutate glyphs) */
    for (int i = 0; i < active_streams; i++) {
        struct stream3d *s = &out->streams[i];
        s->z -= fly_speed * dt;
        s->y += s->fall_speed * dt;

        s->mut_timer -= dt;
        if (s->mut_timer <= 0.0) {
            s->mut_timer = 0.04 + rand01() * 0.08;
            /* Constantly morph leading head + 2 random glyphs in the falling trail */
            s->glyphs[0] = rand() % NUM_GLYPHS;
            s->glyphs[rand() % TAIL_LEN] = rand() % NUM_GLYPHS;
            s->glyphs[rand() % TAIL_LEN] = rand() % NUM_GLYPHS;
        }

        if (s->z < Z_NEAR) {
            reset_stream(s, Z_FAR - 0.8, Z_FAR + 0.6);
        }
        if (s->y - TAIL_LEN * s->spacing > WORLD_Y + 0.8) {
            s->y = -WORLD_Y - rand01() * 0.8;
        }

        /* Compute camera-space Z for back-to-front painter sorting */
        double dx = s->x - cam_x;
        double dy = s->y - cam_y;
        double dz = s->z;
        double zx = -dx * sy_yaw + dz * cy_yaw;
        s->cam_z = -dy * sp_pit + zx * cp_pit;
    }

    /* Insertion sort indices back-to-front (far -> near) — super fast on nearly-sorted data */
    for (int i = 1; i < active_streams; i++) {
        int key = out->order[i];
        double key_z = out->streams[key].cam_z;
        int j = i - 1;
        while (j >= 0 && out->streams[out->order[j]].cam_z < key_z) {
            out->order[j + 1] = out->order[j];
            j--;
        }
        out->order[j + 1] = key;
    }

    /* Fast memcpy of pre-rendered cosmic purple void */
    cairo_t *cr = out->cr;
    double cx = out->width * 0.5;
    double cy = out->height * 0.5;
    double fov = (double)(out->width < out->height ? out->width : out->height) * 0.82;

    cairo_surface_flush(out->canvas);
    memcpy(cairo_image_surface_get_data(out->canvas),
           cairo_image_surface_get_data(out->bg_cache),
           b->size);
    cairo_surface_mark_dirty(out->canvas);

    /* Render 3D streams back-to-front with radial 3D extrusion that intensifies as you fly past */
    for (int idx = 0; idx < active_streams; idx++) {
        struct stream3d *s = &out->streams[out->order[idx]];
        if (s->cam_z < Z_NEAR || s->cam_z > Z_FAR + 1.0) continue;

        /* Depth fog & 3D prominence factor (0 = distant flat, 1 = close deep 3D) */
        double depth_norm = 1.0 - (s->cam_z - Z_NEAR) / (Z_FAR - Z_NEAR);
        if (depth_norm < 0.0) depth_norm = 0.0;
        if (depth_norm > 1.0) depth_norm = 1.0;

        for (int k = TAIL_LEN - 1; k >= 0; k--) {
            double wx = s->x - cam_x;
            double wy = (s->y - k * s->spacing) - cam_y;
            double wz = s->z;

            /* Yaw around Y */
            double x1 =  wx * cy_yaw + wz * sy_yaw;
            double z1 = -wx * sy_yaw + wz * cy_yaw;
            /* Pitch around X */
            double y2 =  wy * cp_pit + z1 * sp_pit;
            double z2 = -wy * sp_pit + z1 * cp_pit;
            if (z2 < Z_NEAR) continue;

            /* Roll around Z */
            double x3 = x1 * cr_rol - y2 * sr_rol;
            double y3 = x1 * sr_rol + y2 * cr_rol;

            double inv_z = 1.0 / z2;
            double sx = cx + x3 * fov * inv_z;
            double sy = cy + y3 * fov * inv_z;
            double px_size = 0.145 * fov * inv_z;

            if (sx < -px_size || sx > out->width + px_size ||
                sy < -px_size || sy > out->height + px_size) {
                continue;
            }

            double tail_fade = 1.0 - (double)k / (double)TAIL_LEN;
            double alpha = tail_fade * (0.22 + 0.78 * depth_norm);
            if (alpha > 1.0) alpha = 1.0;

            int gidx = s->glyphs[k];

            /* Dynamic 3D extrusion layers: as glyphs approach and shift off-center,
             * rear bevel slices pull toward the vanishing point, giving true 3D volume! */
            double ext_min_px = (g_quality <= 0) ? 24.0 : 16.0;
            if (px_size > ext_min_px && alpha > 0.18) {
                int layers = (g_quality <= 0) ? 1 : (px_size > 38.0 ? 3 : 2);
                double vx = (sx - cx) * 0.015 * depth_norm;
                double vy = (sy - cy) * 0.015 * depth_norm;
                for (int l = layers; l >= 1; l--) {
                    double frac = (double)l / (double)layers;
                    double ex = sx - vx * l;
                    double ey = sy - vy * l;
                    double esize = px_size * (1.0 - 0.045 * l);
                    draw_sprite(cr, g_sprites[0][gidx], ex, ey, esize, alpha * (0.58 - 0.14 * frac));
                }
            }

            int tier = (k == 0) ? 3 : ((k <= 3 && depth_norm > 0.35) ? 2 : 1);
            draw_sprite(cr, g_sprites[tier][gidx], sx, sy, px_size, alpha);
        }
    }

    /* Update haunted glitch state (signal tears, chromatic echoes, micro-blackouts) */
    struct glitch_state *gl = &out->glitch;
    if (gl->active_time > 0.0) {
        gl->active_time -= dt;
        if (rand01() > 0.55) {
            gl->shear_x = (rand01() * 2.0 - 1.0) * 34.0;
        }
    } else {
        gl->timer -= dt;
        if (gl->timer <= 0.0) {
            gl->active_time = 0.09 + rand01() * 0.19;
            gl->timer = 2.2 + rand01() * 5.2;
            gl->slice_y = rand01() * out->height;
            gl->slice_h = 35.0 + rand01() * 140.0;
            gl->shear_x = (rand01() * 2.0 - 1.0) * 36.0;
            gl->blackout = (rand01() < 0.18);
        }
    }
    bool glitching = (gl->active_time > 0.0);

    /* Update & render 3D coalescing Matrix actor face (with haunted creep + phantom flashes) */
    struct face_event *fe = &out->face;
    if (!fe->active) {
        fe->timer -= dt;
        if (fe->timer <= 0.0) {
            bool sub = (fe->last_face_idx != -1) && (rand01() < 0.30);
            start_face_event(out, cam_x, cam_y, sub);
        }
    } else {
        fe->timer += dt;
        const double t_form = fe->subliminal ? 0.08 : 2.4;
        const double t_hold = fe->subliminal ? 0.34 : 7.6;
        const double t_end  = fe->subliminal ? 0.55 : 10.4;

        if (fe->timer >= t_end) {
            fe->active = false;
            fe->timer = fe->subliminal ? (5.0 + rand01() * 6.0) : (10.0 + rand01() * 9.0);
        } else {
            const struct face_def *fd = &MATRIX_FACES[fe->face_idx];
            int n = fd->count < MAX_FACE_PTS ? fd->count : MAX_FACE_PTS;
            double face_scale = fe->subliminal ? 0.85 : 0.96;
            double breathe = 1.0 + 0.03 * sin(fe->timer * 2.4);

            /* Eerily creep closer toward the user while staring! */
            double creep_z = fe->subliminal ? 0.0 : (0.78 * smoothstep(fe->timer / t_hold));

            double form_u = smoothstep(fe->timer / t_form);
            double dissolve_t = fe->timer > t_hold ? (fe->timer - t_hold) / (t_end - t_hold) : 0.0;
            double global_alpha;
            if (fe->subliminal) {
                global_alpha = 0.42 * (1.0 - dissolve_t);
            } else {
                global_alpha = (fe->timer < 0.6) ? (fe->timer / 0.6)
                             : (dissolve_t > 0.0 ? (1.0 - smoothstep(dissolve_t)) : 1.0);
            }

            /* Transform face center into camera space, then orient the 3D sculpted face
             * to continuously turn and look directly at the viewer (0, 0, 0). */
            double cwx = fe->anchor_x - cam_x;
            double cwy = fe->anchor_y - cam_y;
            double cwz = fe->anchor_z - creep_z;
            double cx1 =  cwx * cy_yaw + cwz * sy_yaw;
            double cz1 = -cwx * sy_yaw + cwz * cy_yaw;
            double cy2 =  cwy * cp_pit + cz1 * sp_pit;
            double cz2 = -cwy * sp_pit + cz1 * cp_pit;
            double fcx = cx1 * cr_rol - cy2 * sr_rol;
            double fcy = cx1 * sr_rol + cy2 * cr_rol;
            double fcz = cz2;

            if (fcz < Z_NEAR + 0.45) fcz = Z_NEAR + 0.45;
            double jitter_yaw = (glitching || rand01() < 0.035) ? (rand01() * 2.0 - 1.0) * 0.09 : 0.0;
            double jitter_pit = (glitching || rand01() < 0.035) ? (rand01() * 2.0 - 1.0) * 0.06 : 0.0;
            double look_yaw   = atan2(fcx, fcz) + jitter_yaw;
            double look_pitch = -atan2(fcy, hypot(fcx, fcz)) + jitter_pit;
            double c_ly = cos(look_yaw),   s_ly = sin(look_yaw);
            double c_lp = cos(look_pitch), s_lp = sin(look_pitch);

            for (int i = 0; i < n; i++) {
                struct face_particle *p = &fe->parts[i];
                p->mut_timer -= dt;
                if (p->mut_timer <= 0.0) {
                    p->mut_timer = 0.04 + rand01() * 0.09;
                    p->glyph = rand() % NUM_GLYPHS;
                }

                /* Target 3D sculpted position (nose & sunglasses jut toward viewer = smaller Z) */
                double tx = fd->pts[i].x * face_scale * breathe;
                double ty = fd->pts[i].y * face_scale * breathe;
                double tz = -fd->pts[i].z * face_scale;

                double lx, ly, lz;
                if (fe->timer < t_form && !fe->subliminal) {
                    lx = p->start_x + (tx - p->start_x) * form_u;
                    ly = p->start_y + (ty - p->start_y) * form_u;
                    lz = p->start_z + (tz - p->start_z) * form_u;
                } else if (fe->timer <= t_hold) {
                    lx = tx;
                    ly = ty;
                    lz = tz;
                } else {
                    double dt_fall = fe->timer - t_hold;
                    lx = tx + sin(i * 2.3 + dt_fall * 5.0) * 0.14 * dt_fall;
                    ly = ty + p->fall_v * dt_fall * dt_fall * 0.65;
                    lz = tz + 0.25 * dt_fall;
                }

                /* Rotate local 3D face point to always face the viewer directly */
                double py1 =  ly * c_lp - lz * s_lp;
                double pz1 =  ly * s_lp + lz * c_lp;
                double px2 =  lx * c_ly + pz1 * s_ly;
                double pz2 = -lx * s_ly + pz1 * c_ly;

                double x3 = fcx + px2;
                double y3 = fcy + py1;
                double z2 = fcz + pz2;
                if (z2 < Z_NEAR) continue;

                double inv_z = 1.0 / z2;
                double sx = cx + x3 * fov * inv_z;
                double sy = cy + y3 * fov * inv_z;
                double px_size = 0.078 * fov * inv_z;

                /* Horizontal glitch tear across the face during corruption bursts */
                bool in_tear = glitching && (sy >= gl->slice_y && sy <= gl->slice_y + gl->slice_h);
                if (in_tear) {
                    sx += gl->shear_x;
                }

                if (sx < -px_size || sx > out->width + px_size ||
                    sy < -px_size || sy > out->height + px_size) {
                    continue;
                }

                double a = global_alpha * (fd->pts[i].tier == 3 ? 0.98 : (fd->pts[i].tier == 2 ? 0.78 : 0.50));
                if (fd->pts[i].tier >= 2 && px_size > 14.0) {
                    double vx = (sx - cx) * 0.015;
                    double vy = (sy - cy) * 0.015;
                    draw_sprite(cr, g_sprites[0][p->glyph], sx - vx, sy - vy, px_size * 0.96, a * 0.55);
                }
                /* Haunted crimson-magenta chromatic ghost echo during glitch bursts */
                if ((glitching || fe->subliminal) && fd->pts[i].tier == 3) {
                    draw_sprite(cr, g_sprites[4][p->glyph], sx + 9.0, sy - 2.0, px_size * 1.03, a * 0.50);
                }
                int draw_tier = (in_tear && rand01() < 0.35) ? 4 : fd->pts[i].tier;
                draw_sprite(cr, g_sprites[draw_tier][p->glyph], sx, sy, px_size, a);
            }
        }
    }

    /* Subliminal "ghost in the machine" text whispers bleeding through the rain */
    struct whisper_event *wh = &out->whisper;
    if (!wh->active) {
        wh->timer -= dt;
        if (wh->timer <= 0.0) {
            wh->active = true;
            wh->text_idx = rand() % NUM_WHISPERS;
            wh->timer = 0.0;
            wh->duration = 1.6 + rand01() * 1.4;
            wh->nx = 0.14 + rand01() * 0.56;
            wh->ny = 0.18 + rand01() * 0.64;
        }
    } else {
        wh->timer += dt;
        if (wh->timer >= wh->duration) {
            wh->active = false;
            wh->timer = 9.0 + rand01() * 11.0;
        } else if (out->whisper_layout) {
            double u = wh->timer / wh->duration;
            double wa = (u < 0.2 ? u / 0.2 : (u > 0.75 ? (1.0 - u) / 0.25 : 1.0)) * 0.42;
            if (glitching) wa *= 1.5;
            double wx_px = wh->nx * out->width + (glitching ? gl->shear_x * 0.5 : 0.0);
            double wy_px = wh->ny * out->height;
            const char *msg = GHOST_WHISPERS[wh->text_idx];

            /* Corrupt 1 random character briefly for eerie haunted-terminal feel */
            char buf[64];
            snprintf(buf, sizeof(buf), "%s", msg);
            size_t len = strlen(buf);
            if (len > 2 && (glitching || rand01() < 0.22)) {
                size_t pos = (size_t)rand() % len;
                if (buf[pos] != ' ') buf[pos] = (char)('0' + (rand() % 10));
            }
            pango_layout_set_text(out->whisper_layout, buf, -1);

            /* Glitch ghost shadow */
            cairo_set_source_rgba(cr, g_theme.tier[4][0], g_theme.tier[4][1], g_theme.tier[4][2], wa * 0.55);
            cairo_move_to(cr, wx_px + 3.0, wy_px + 1.0);
            pango_cairo_show_layout(cr, out->whisper_layout);

            /* Bright theme foreground */
            cairo_set_source_rgba(cr, g_theme.tier[3][0], g_theme.tier[3][1], g_theme.tier[3][2], wa);
            cairo_move_to(cr, wx_px, wy_px);
            pango_cairo_show_layout(cr, out->whisper_layout);
        }
    }

    /* Full-frame haunted signal tear / micro-blackout overlay */
    if (glitching) {
        if (gl->blackout) {
            cairo_set_source_rgba(cr, g_theme.void_e[0], g_theme.void_e[1], g_theme.void_e[2], 0.55);
            cairo_rectangle(cr, 0, 0, out->width, out->height);
            cairo_fill(cr);
        }
        /* Thin corrupted glitch/bright static tear lines */
        cairo_set_source_rgba(cr, g_theme.tier[4][0], g_theme.tier[4][1], g_theme.tier[4][2], 0.16);
        cairo_rectangle(cr, 0, gl->slice_y, out->width, 3.0);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, g_theme.tier[3][0], g_theme.tier[3][1], g_theme.tier[3][2], 0.12);
        cairo_rectangle(cr, 0, gl->slice_y + gl->slice_h, out->width, 2.0);
        cairo_fill(cr);
    }

    cairo_surface_flush(out->canvas);
    unsigned char *src = cairo_image_surface_get_data(out->canvas);
    memcpy(b->data, src, b->size);

    b->busy = true;
    wl_surface_attach(out->surface, b->wl_buf, 0, 0);
    wl_surface_damage_buffer(out->surface, 0, 0, out->width, out->height);
    wl_surface_commit(out->surface);
}

static void layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                                    uint32_t serial, uint32_t width, uint32_t height) {
    struct output_state *out = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (width > 0 && height > 0) {
        init_output_canvas(&g_app, out, (int)width, (int)height);
        out->configured = true;
        render_output(out, 0.016);
    }
}

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)ls;
    struct output_state *out = data;
    out->configured = false;
    if (out->layer_surface) { zwlr_layer_surface_v1_destroy(out->layer_surface); out->layer_surface = NULL; }
    if (out->surface) { wl_surface_destroy(out->surface); out->surface = NULL; }
    if (out->in_use && out->wl_output) {
        out->needs_recreate = true;
    }
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

static void setup_output_layer(struct app_state *app, struct output_state *out) {
    if (!app->compositor || !app->layer_shell || !out->wl_output || out->layer_surface) return;

    out->surface = wl_compositor_create_surface(app->compositor);
    struct wl_region *empty = wl_compositor_create_region(app->compositor);
    wl_surface_set_input_region(out->surface, empty);
    wl_region_destroy(empty);

    out->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        app->layer_shell, out->surface, out->wl_output,
        ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "matrix-wallpaper"
    );
    zwlr_layer_surface_v1_set_anchor(
        out->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT
    );
    zwlr_layer_surface_v1_set_size(out->layer_surface, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(out->layer_surface, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        out->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE
    );
    zwlr_layer_surface_v1_add_listener(out->layer_surface, &layer_surface_listener, out);
    wl_surface_commit(out->surface);
}

static void destroy_output_state(struct output_state *out) {
    destroy_shm_buf(&out->bufs[0]);
    destroy_shm_buf(&out->bufs[1]);
    if (out->whisper_layout) { g_object_unref(out->whisper_layout); out->whisper_layout = NULL; }
    if (out->cr) { cairo_destroy(out->cr); out->cr = NULL; }
    if (out->canvas) { cairo_surface_destroy(out->canvas); out->canvas = NULL; }
    if (out->bg_cache) { cairo_surface_destroy(out->bg_cache); out->bg_cache = NULL; }
    if (out->layer_surface) { zwlr_layer_surface_v1_destroy(out->layer_surface); out->layer_surface = NULL; }
    if (out->surface) { wl_surface_destroy(out->surface); out->surface = NULL; }
    if (out->wl_output) { wl_output_destroy(out->wl_output); out->wl_output = NULL; }
    out->configured = false;
    out->needs_recreate = false;
    out->in_use = false;
    out->global_name = 0;
}

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version) {
    struct app_state *app = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        /* Find a stable free slot (never shift slots in memory so listener pointers stay valid) */
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            if (!app->outputs[i].in_use) {
                struct output_state *out = &app->outputs[i];
                memset(out, 0, sizeof(*out));
                out->in_use = true;
                out->global_name = name;
                out->wl_output = wl_registry_bind(reg, name, &wl_output_interface, version < 3 ? version : 3);
                if (app->compositor && app->layer_shell) setup_output_layer(app, out);
                break;
            }
        }
    }
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    struct app_state *app = data;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (app->outputs[i].in_use && app->outputs[i].global_name == name) {
            destroy_output_state(&app->outputs[i]);
            break;
        }
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Ensure poll() wakes immediately with EINTR on SIGUSR1 */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    srand((unsigned int)time(NULL) ^ (unsigned int)getpid());

    load_theme_colors();
    init_glyph_sprites();

    g_app.display = wl_display_connect(NULL);
    if (!g_app.display) {
        fprintf(stderr, "matrix-wallpaper: failed to connect to Wayland display\n");
        destroy_glyph_sprites();
        return 1;
    }

    g_app.registry = wl_display_get_registry(g_app.display);
    wl_registry_add_listener(g_app.registry, &registry_listener, &g_app);
    wl_display_roundtrip(g_app.display);

    if (!g_app.compositor || !g_app.shm || !g_app.layer_shell) {
        fprintf(stderr, "matrix-wallpaper: missing Wayland/layer-shell globals\n");
        destroy_glyph_sprites();
        return 1;
    }

    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_app.outputs[i].in_use) setup_output_layer(&g_app, &g_app.outputs[i]);
    }
    wl_display_roundtrip(g_app.display);

    int wl_fd = wl_display_get_fd(g_app.display);
    int64_t last_frame = now_ms();
    int64_t next_frame = last_frame;
    bool needs_static_frame = g_paused;

    while (g_running) {
        while (wl_display_prepare_read(g_app.display) != 0) {
            if (wl_display_dispatch_pending(g_app.display) < 0) { g_running = 0; break; }
        }
        if (!g_running) break;

        if (wl_display_flush(g_app.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(g_app.display);
            break;
        }

        int64_t t = now_ms();
        int timeout;
        if (g_paused && !needs_static_frame) {
            timeout = -1; /* Sleep with 0.0% CPU until Wayland event or SIGUSR1 */
        } else {
            timeout = (int)(next_frame - t);
            if (timeout < 0) timeout = 0;
        }

        struct pollfd pfd = { .fd = wl_fd, .events = POLLIN };
        int ret = poll(&pfd, 1, timeout);
        if (ret > 0) {
            if (wl_display_read_events(g_app.display) < 0) break;
            if (wl_display_dispatch_pending(g_app.display) < 0) break;
        } else {
            wl_display_cancel_read(g_app.display);
        }

        t = now_ms();
        if (g_reload_colors) {
            g_reload_colors = 0;
            load_theme_colors();
            init_glyph_sprites();
            for (int i = 0; i < MAX_OUTPUTS; i++) {
                if (g_app.outputs[i].in_use && g_app.outputs[i].configured) {
                    rebuild_output_bg(&g_app.outputs[i]);
                    for (int j = 0; j < NUM_STREAMS; j++) {
                        g_app.outputs[i].order[j] = j;
                    }
                }
            }
            last_frame = t;
            next_frame = t;
            needs_static_frame = g_paused;
        }
        if ((!g_paused && t >= next_frame) || (g_paused && needs_static_frame)) {
            double dt = (double)(t - last_frame) / 1000.0;
            if (dt > 0.15 || dt <= 0.0) dt = (double)g_frame_ms / 1000.0;
            last_frame = t;
            for (int i = 0; i < MAX_OUTPUTS; i++) {
                struct output_state *out = &g_app.outputs[i];
                if (!out->in_use) continue;
                if (out->needs_recreate) {
                    out->needs_recreate = false;
                    setup_output_layer(&g_app, out);
                }
                if (out->configured) render_output(out, dt);
            }
            if (g_paused) {
                needs_static_frame = false;
            } else {
                next_frame = t + g_frame_ms;
            }
        }
    }

    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_app.outputs[i].in_use) destroy_output_state(&g_app.outputs[i]);
    }
    destroy_glyph_sprites();
    if (g_app.layer_shell) zwlr_layer_shell_v1_destroy(g_app.layer_shell);
    if (g_app.shm) wl_shm_destroy(g_app.shm);
    if (g_app.compositor) wl_compositor_destroy(g_app.compositor);
    if (g_app.registry) wl_registry_destroy(g_app.registry);
    wl_display_disconnect(g_app.display);
    return 0;
}
