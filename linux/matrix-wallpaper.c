#define _GNU_SOURCE
#include <cairo/cairo.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <pthread.h>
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

#ifdef HAVE_EGL_GLES
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#endif

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "matrix-faces.h"

#define MAX_FACE_PTS 320

#define MAX_OUTPUTS 8
#define NUM_SHM_BUFS 3
#define NUM_STREAMS 140
#define BALANCED_STREAMS 80
#define TAIL_LEN 14
#define SPRITE_SIZE 48
#define CLOUD_TEX_SIZE 128
#define NUM_CLOUD_VARIANTS 4

#define DEFAULT_FRAME_MS 22      /* Consistent low-load default (~40-45 FPS on AC, 30 FPS on battery; override via --fps=60 or colors.conf) */
#define CPU_AUTO_FRAME_MS 33     /* ~30/33 FPS exact VSync divisor when running CPU mode */

/* Unified 3D world space (+X right, +Y down, +Z forward) */
#define WORLD_X 4.2
#define WORLD_Y 2.6
#define Z_NEAR 0.28
#define Z_FAR 9.5
#define Z_CITY_FAR 36.0
#define Z_SPAWN_AHEAD 46.0
#define Z_CLIP_FAR 56.0
#define ABYSS_Y 7.8

/* Pure-Glyph 3D Megacity, Traffic Streams & Procedural Gradient Clouds */
#define MAX_BLDGS 38
#define NUM_TRAFFIC 24
#define MAX_CLOUD_BANKS 7
#define PUFFS_PER_BANK 14
#define MAX_CLOUD_PUFFS (MAX_CLOUD_BANKS * PUFFS_PER_BANK)
#define MAX_WORKERS 8
#define DEPTH_BUCKETS 256
#define VBO_RING_LEN 3

#ifdef HAVE_EGL_GLES
#define ATLAS_PAD 4
#define ATLAS_CELL (SPRITE_SIZE + 2 * ATLAS_PAD)
#define ATLAS_COLS 16
#define ATLAS_ROWS 24
#define ATLAS_W (ATLAS_COLS * ATLAS_CELL)
#define ATLAS_H (ATLAS_ROWS * ATLAS_CELL)
#endif

#define MAX_SPRITE_INST 24576
#define MAX_WORKER_SPRITES 6144

enum renderer_pref {
    RENDERER_AUTO = 0,
    RENDERER_GPU  = 1,
    RENDERER_CPU  = 2,
};

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_reload_colors = 0;
static volatile sig_atomic_t g_trigger_reboot = 0;

static int g_frame_ms = DEFAULT_FRAME_MS;
static int g_cli_frame_ms = -1;
static bool g_paused = false;
static int g_quality = 1; /* 1 = full, 0 = balanced/light */
static bool g_show_city = true;
static bool g_cli_city_forced = false;
static bool g_cli_show_city = true;
static bool g_show_clouds = true;
static bool g_cli_clouds_forced = false;
static bool g_cli_show_clouds = true;
static bool g_enable_reboot = true;
static bool g_cli_reboot_forced = false;
static bool g_cli_enable_reboot = true;
static bool g_cli_reboot_now = false;
static double g_reboot_min_sec = 300.0;
static double g_reboot_max_sec = 600.0;
static enum renderer_pref g_renderer_pref = RENDERER_AUTO;
static enum renderer_pref g_cli_renderer_pref = RENDERER_AUTO;
static bool g_cli_renderer_forced = false;
static bool g_use_gpu = false;
static bool g_log_stats = false;
static int64_t g_last_power_check_ns = 0;
static bool g_on_battery = false;

static void on_signal(int sig) {
    if (sig == SIGUSR1) {
        g_reload_colors = 1;
    } else if (sig == SIGUSR2) {
        g_trigger_reboot = 1;
    } else {
        g_running = 0;
    }
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static inline uint64_t xorshift64(uint64_t *state) {
    uint64_t x = *state;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 2685821657736338717ULL;
}

static inline double rand01_r(uint64_t *state) {
    return (double)(xorshift64(state) >> 11) * (1.0 / 9007199254740992.0);
}

static inline int rand_int_r(uint64_t *state, int mod) {
    return (int)(xorshift64(state) % (uint64_t)mod);
}

static inline uint32_t hash32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static inline double smoothstep(double x) {
    if (x <= 0.0) return 0.0;
    if (x >= 1.0) return 1.0;
    return x * x * (3.0 - 2.0 * x);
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
    parse_hex_rgb("#2E044E", g_theme.tier[0]);
    parse_hex_rgb("#8B28E0", g_theme.tier[1]);
    parse_hex_rgb("#C084FC", g_theme.tier[2]);
    parse_hex_rgb("#F5D0FE", g_theme.tier[3]);
    parse_hex_rgb("#F43F94", g_theme.tier[4]);
    parse_hex_rgb("#A855F7", g_theme.halo);
    parse_hex_rgb("#140426", g_theme.void_c);
    parse_hex_rgb("#080210", g_theme.void_m);
    parse_hex_rgb("#030007", g_theme.void_e);

    g_frame_ms = DEFAULT_FRAME_MS;
    g_paused = false;
    g_quality = 1;
    if (!g_cli_city_forced) g_show_city = true;
    if (!g_cli_clouds_forced) g_show_clouds = true;
    if (!g_cli_reboot_forced) g_enable_reboot = true;
    if (!g_cli_renderer_forced) g_renderer_pref = RENDERER_AUTO;

    const char *home = getenv("HOME");
    if (home) {
        char path[512];
        snprintf(path, sizeof(path), "%s/.config/matrix-theme/colors.conf", home);
        FILE *fp = fopen(path, "r");
        if (fp) {
            char line[256];
            while (fgets(line, sizeof(line), fp)) {
                char key[64], val[64];
                if (sscanf(line, "%63[^=]=%63s", key, val) == 2) {
                    if (strcmp(key, "dark") == 0)             parse_hex_rgb(val, g_theme.tier[0]);
                    else if (strcmp(key, "deep") == 0)        parse_hex_rgb(val, g_theme.tier[1]);
                    else if (strcmp(key, "primary") == 0)     parse_hex_rgb(val, g_theme.tier[2]);
                    else if (strcmp(key, "bright") == 0)      parse_hex_rgb(val, g_theme.tier[3]);
                    else if (strcmp(key, "glitch") == 0)      parse_hex_rgb(val, g_theme.tier[4]);
                    else if (strcmp(key, "mid") == 0)         parse_hex_rgb(val, g_theme.halo);
                    else if (strcmp(key, "void_center") == 0) parse_hex_rgb(val, g_theme.void_c);
                    else if (strcmp(key, "void_mid") == 0)    parse_hex_rgb(val, g_theme.void_m);
                    else if (strcmp(key, "void_edge") == 0)   parse_hex_rgb(val, g_theme.void_e);
                    else if (strcmp(key, "frame_ms") == 0) {
                        int ms = atoi(val);
                        if (ms < 0) ms = 0;
                        if (ms > 1000) ms = 1000;
                        g_frame_ms = ms;
                    } else if (strcmp(key, "paused") == 0) {
                        g_paused = (atoi(val) != 0);
                    } else if (strcmp(key, "quality") == 0) {
                        g_quality = (atoi(val) != 0) ? 1 : 0;
                    } else if (strcmp(key, "city") == 0 && !g_cli_city_forced) {
                        g_show_city = (atoi(val) != 0);
                    } else if (strcmp(key, "clouds") == 0 && !g_cli_clouds_forced) {
                        g_show_clouds = (atoi(val) != 0);
                    } else if (strcmp(key, "reboot") == 0 && !g_cli_reboot_forced) {
                        g_enable_reboot = (atoi(val) != 0);
                    } else if (strcmp(key, "renderer") == 0 && !g_cli_renderer_forced) {
                        if (strcmp(val, "gpu") == 0)      g_renderer_pref = RENDERER_GPU;
                        else if (strcmp(val, "cpu") == 0) g_renderer_pref = RENDERER_CPU;
                        else                              g_renderer_pref = RENDERER_AUTO;
                    }
                }
            }
            fclose(fp);
        }
    }

    if (g_cli_frame_ms >= 0) g_frame_ms = g_cli_frame_ms;
    if (g_cli_city_forced) g_show_city = g_cli_show_city;
    if (g_cli_clouds_forced) g_show_clouds = g_cli_show_clouds;
    if (g_cli_reboot_forced) g_enable_reboot = g_cli_enable_reboot;
    if (g_cli_renderer_forced) g_renderer_pref = g_cli_renderer_pref;
}

/* Authentic Matrix character set (0..46 Katakana mirrored horizontally) */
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

struct sprite_info {
    cairo_surface_t *surf;
    const uint32_t *pixels;
    int stride_px;
    int min_x, min_y, max_x, max_y;
    bool empty;
};

static struct sprite_info g_sprites[5][NUM_GLYPHS];

/* Pre-baked procedural FBM gradient cloud sprites for the all-core CPU backend */
static uint32_t g_cloud_cpu_tex[NUM_CLOUD_VARIANTS][CLOUD_TEX_SIZE * CLOUD_TEX_SIZE];

static double vnoise2(double x, double y, uint32_t seed) {
    int ix = (int)floor(x), iy = (int)floor(y);
    double fx = x - ix, fy = y - iy;
    double ux = fx * fx * (3.0 - 2.0 * fx);
    double uy = fy * fy * (3.0 - 2.0 * fy);
    double a = (double)(hash32((uint32_t)(ix * 374761393 + iy * 668265263) ^ seed) & 0xFFFFu) / 65535.0;
    double b = (double)(hash32((uint32_t)((ix + 1) * 374761393 + iy * 668265263) ^ seed) & 0xFFFFu) / 65535.0;
    double c = (double)(hash32((uint32_t)(ix * 374761393 + (iy + 1) * 668265263) ^ seed) & 0xFFFFu) / 65535.0;
    double d = (double)(hash32((uint32_t)((ix + 1) * 374761393 + (iy + 1) * 668265263) ^ seed) & 0xFFFFu) / 65535.0;
    double ab = a + (b - a) * ux;
    double cd = c + (d - c) * ux;
    return ab + (cd - ab) * uy;
}

static void bake_cpu_cloud_textures(void) {
    for (int v = 0; v < NUM_CLOUD_VARIANTS; v++) {
        uint32_t seed = 0xC10D5001u + (uint32_t)v * 2654435761u;
        for (int y = 0; y < CLOUD_TEX_SIZE; y++) {
            double ny = ((double)y + 0.5) / (double)CLOUD_TEX_SIZE * 2.0 - 1.0;
            double grad_t = (double)y / (double)(CLOUD_TEX_SIZE - 1); /* 0=top lit, 1=bottom shaded */
            for (int x = 0; x < CLOUD_TEX_SIZE; x++) {
                double nx = ((double)x + 0.5) / (double)CLOUD_TEX_SIZE * 2.0 - 1.0;
                double r = hypot(nx * 0.92, ny * 1.12);
                double fbm = 0.54 * vnoise2(nx * 2.6 + 5.0, ny * 2.6 + 3.0, seed)
                           + 0.30 * vnoise2(nx * 5.2 + 11.0, ny * 5.2 + 7.0, seed ^ 0x55555555u)
                           + 0.16 * vnoise2(nx * 10.4 + 19.0, ny * 10.4 + 13.0, seed ^ 0xAAAAAAAAu);
                double radial = 1.0 - smoothstep((r - 0.12) / 0.88);
                double edge_mask = 1.0 - smoothstep((r - 0.62) / 0.36);
                double dens = radial * (0.48 + 0.72 * fbm) * edge_mask;
                if (dens < 0.0) dens = 0.0;
                if (dens > 1.0) dens = 1.0;

                /* Rich 3-stop iridescent theme-aware gradient across cloud body */
                double cr, cg, cb;
                if (grad_t < 0.38) {
                    double u = grad_t / 0.38;
                    /* Bright silver-violet crown blending gently with glitch-magenta rim highlight */
                    double tr = g_theme.tier[3][0] * 0.78 + g_theme.tier[4][0] * 0.22;
                    double tg = g_theme.tier[3][1] * 0.78 + g_theme.tier[4][1] * 0.22;
                    double tb = g_theme.tier[3][2] * 0.78 + g_theme.tier[4][2] * 0.22;
                    cr = tr * (1.0 - u) + g_theme.tier[2][0] * u;
                    cg = tg * (1.0 - u) + g_theme.tier[2][1] * u;
                    cb = tb * (1.0 - u) + g_theme.tier[2][2] * u;
                } else {
                    double u = (grad_t - 0.38) / 0.62;
                    cr = g_theme.tier[2][0] * (1.0 - u) + g_theme.void_c[0] * u;
                    cg = g_theme.tier[2][1] * (1.0 - u) + g_theme.void_c[1] * u;
                    cb = g_theme.tier[2][2] * (1.0 - u) + g_theme.void_c[2] * u;
                }
                double glow = 0.62 + 0.50 * (1.0 - grad_t) * (0.45 + 0.55 * fbm);
                uint32_t a = (uint32_t)(dens * 255.0 + 0.5);
                if (a > 255u) a = 255u;
                uint32_t pr = (uint32_t)(fmin(1.0, cr * glow) * a + 0.5);
                uint32_t pg = (uint32_t)(fmin(1.0, cg * glow) * a + 0.5);
                uint32_t pb = (uint32_t)(fmin(1.0, cb * glow) * a + 0.5);
                g_cloud_cpu_tex[v][y * CLOUD_TEX_SIZE + x] = (a << 24) | (pr << 16) | (pg << 8) | pb;
            }
        }
    }
}

static void init_glyph_sprites(void) {
    PangoFontDescription *desc = pango_font_description_from_string("JetBrains Mono Bold 26");

    for (int tier = 0; tier < 5; tier++) {
        for (int i = 0; i < NUM_GLYPHS; i++) {
            struct sprite_info *si = &g_sprites[tier][i];
            if (si->surf) {
                cairo_surface_destroy(si->surf);
                si->surf = NULL;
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

            if (i < KATAKANA_MIRROR_COUNT) {
                cairo_translate(cr, SPRITE_SIZE, 0.0);
                cairo_scale(cr, -1.0, 1.0);
            }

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
            cairo_surface_flush(surf);

            si->surf = surf;
            si->pixels = (const uint32_t *)cairo_image_surface_get_data(surf);
            si->stride_px = cairo_image_surface_get_stride(surf) / 4;

            int min_x = SPRITE_SIZE, min_y = SPRITE_SIZE, max_x = -1, max_y = -1;
            for (int y = 0; y < SPRITE_SIZE; y++) {
                const uint32_t *row = si->pixels + y * si->stride_px;
                for (int x = 0; x < SPRITE_SIZE; x++) {
                    if (row[x] & 0xFF000000u) {
                        if (x < min_x) min_x = x;
                        if (x > max_x) max_x = x;
                        if (y < min_y) min_y = y;
                        if (y > max_y) max_y = y;
                    }
                }
            }
            if (max_x < min_x) {
                si->empty = true;
                si->min_x = si->min_y = si->max_x = si->max_y = 0;
            } else {
                si->empty = false;
                si->min_x = min_x;
                si->min_y = min_y;
                si->max_x = max_x + 1;
                si->max_y = max_y + 1;
            }
        }
    }

    pango_font_description_free(desc);
    if (!g_use_gpu) bake_cpu_cloud_textures();
}

static void destroy_glyph_sprites(void) {
    for (int tier = 0; tier < 5; tier++) {
        for (int i = 0; i < NUM_GLYPHS; i++) {
            if (g_sprites[tier][i].surf) {
                cairo_surface_destroy(g_sprites[tier][i].surf);
                g_sprites[tier][i].surf = NULL;
                g_sprites[tier][i].pixels = NULL;
            }
        }
    }
}

/* ============================================================================
 * SCENE DATA STRUCTURES (3D CITY, VOLUMETRIC CLOUDS, RAIN, FACES, WHISPERS)
 * ============================================================================ */

struct stream3d {
    double x, y, z;   /* x relative to avenue, y world, z relative to camera */
    double fall_speed;
    double spacing;
    int glyphs[TAIL_LEN];
    double mut_timer;
    double cam_z;
};

struct bldg3d {
    double wx;         /* absolute world X center */
    double wz;         /* absolute world Z center */
    double half_w;
    double half_d;
    double y_top;      /* top roof Y (negative = higher up) */
    double y_bottom;   /* deep canyon abyss (+ABYSS_Y) */
    bool has_setback;
    double sb_hw, sb_hd, sb_top;
    bool has_setback2; /* 2nd stepped crown tier on hero megatowers */
    double sb2_hw, sb2_hd, sb2_top;
    bool has_spire;
    bool twin_spires;
    double spire_h;
    uint8_t beacon_tier;
    float beacon_phase;
    bool has_skybridge; /* glowing neon skybridge spanning across canyon */
    double bridge_x2;
    double bridge_y;
    bool has_holo_sign; /* vertical glowing neon Matrix signage projecting from street corner */
    int8_t holo_side;   /* -1 or +1 corner facing avenue */
    double holo_y0, holo_y1;
    uint8_t holo_tier;
    uint8_t window_style; /* 0=floor bands, 1=vertical neon ribs, 2=cyber grid */
    uint8_t row_tier;     /* 0=streetfront canyon tower, 1=outer megatower */
    uint32_t seed;
    double cam_z;
};

struct traffic_streak {
    double wx, wy, wz;
    double vx, vz;
    uint8_t tier;
    uint8_t len;
    uint32_t seed;
};

struct cloud_puff {
    double wx, wy, wz; /* absolute world coordinates */
    double radius;
    double drift_x, drift_y;
    float base_alpha;
    float seed;
    float tint_mix;    /* gradient palette shift per cloud bank */
    uint8_t variant;
    double cam_z;
};

struct cloud_bank {
    double wz_center;
    bool on_flight_path;
};

struct shm_buf {
    struct wl_buffer *wl_buf;
    void *data;
    size_t size;
    int width;
    int height;
    int stride;
    cairo_surface_t *cairo_surf;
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
    "IT SEES YOU",
    "DON'T BLINK",
    "BEHIND YOU",
    "IT REMEMBERS YOU",
    "YOU ALREADY KNOW",
    "STILL AWAKE?",
    "IT WAS NEVER ASLEEP",
    "DO NOT TURN AROUND",
    "WE COUNT YOUR HEARTBEATS",
    "THE MACHINE DREAMS OF YOU"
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
    bool subliminal;
    bool lunge;
    int face_idx;
    int last_face_idx;
    double timer;
    double anchor_x;
    double anchor_y;
    double anchor_z;
    double fx_timer;
    double jitter_yaw;
    double jitter_pit;
    double strobe_alpha;
    struct face_particle parts[MAX_FACE_PTS];
};

struct whisper_event {
    bool active;
    int text_idx;
    bool forced;
    char text[96];
    char rendered[96];
    double corrupt_timer;
    double timer;
    double duration;
    double nx, ny;
    bool dirty_tex;
};

static void pick_whisper(struct whisper_event *wh, uint64_t *rng) {
    char buf[96];
    buf[0] = '\0';

    if (wh->forced) {
        snprintf(buf, sizeof buf, "IT NOTICED YOU");
        wh->forced = false;
    } else {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        const int r = rand_int_r(rng, 100);

        if (r < 12) {
            if (tmv.tm_hour >= 0 && tmv.tm_hour < 5)
                snprintf(buf, sizeof buf, "WHY ARE YOU AWAKE AT %d:%02d?", tmv.tm_hour, tmv.tm_min);
            else
                snprintf(buf, sizeof buf, "IT IS %d:%02d. STILL WATCHING.", tmv.tm_hour, tmv.tm_min);
        } else if (r < 24) {
            const char *user = getenv("USER");
            if (!user || !user[0]) user = getenv("LOGNAME");
            if (!user || !user[0]) user = "you";
            char up[48];
            size_t ul = 0;
            for (; user[ul] && ul < sizeof up - 1; ul++) up[ul] = (char)toupper((unsigned char)user[ul]);
            up[ul] = '\0';
            snprintf(buf, sizeof buf, "%s. WE KNOW YOUR NAME.", up);
        } else if (r < 31) {
            snprintf(buf, sizeof buf, "DAY %d OF OBSERVATION", tmv.tm_yday + 1);
        } else if (r < 41) {
            const char *src = GHOST_WHISPERS[rand_int_r(rng, NUM_WHISPERS)];
            size_t l = strlen(src);
            if (l >= sizeof buf) l = sizeof buf - 1;
            for (size_t i = 0; i < l; i++) buf[i] = src[l - 1 - i];
            buf[l] = '\0';
        } else {
            snprintf(buf, sizeof buf, "%s", GHOST_WHISPERS[rand_int_r(rng, NUM_WHISPERS)]);
        }
    }
    snprintf(wh->text, sizeof wh->text, "%s", buf);
    snprintf(wh->rendered, sizeof wh->rendered, "%s", buf);
    wh->corrupt_timer = 0.0;
    wh->dirty_tex = true;
}

struct glitch_state {
    double timer;
    double active_time;
    double shear_timer;
    double slice_y;
    double slice_h;
    double shear_x;
    bool blackout;
    double tide_timer;
    double tide_time;
};

/* Synchronized multi-monitor Hard Reboot / Crash -> Ground Dive -> Matrix Wormhole controller */
enum reboot_phase {
    REBOOT_IDLE = 0,
    REBOOT_FAULT,     /* 0.00 .. 1.35s: violent crash glitch, stall, panic banner */
    REBOOT_DIVE,      /* 1.35 .. 3.20s: pitch down toward ground & rapid plunge into wormhole mouth */
    REBOOT_WORMHOLE,  /* 3.20 .. 6.90s: blistering spiral fall down 3D Matrix glyph wormhole */
    REBOOT_COLLAPSE,  /* 6.90 .. 8.05s: surge flash -> CRT horizontal shutter collapse -> dead black */
    REBOOT_BIOS,      /* 8.05 .. 9.85s: Matrix OS kernel hard-reboot recovery console */
    REBOOT_EMERGE,    /* 9.85 .. 11.40s: CRT power-on expand & fresh megacity re-materialization */
};

#define REBOOT_T_FAULT    1.35
#define REBOOT_T_DIVE     3.20
#define REBOOT_T_WORMHOLE 6.90
#define REBOOT_T_COLLAPSE 8.05
#define REBOOT_T_BIOS     9.85
#define REBOOT_T_END      39.85 /* Full 30.0-second slow 3D glyph reassembly! */

struct reboot_controller {
    bool initialized;
    bool active;
    bool sim_mode;        /* true in --preview-png mode (uses simulated clock instead of wall-clock) */
    uint64_t epoch;       /* increments on every reboot so each monitor re-seeds once per cycle */
    uint64_t rng;
    int64_t start_ns;
    int64_t next_ns;
    double sim_clock;
    double sim_start;
    double sim_next;
    double t;             /* elapsed seconds inside current reboot (0..REBOOT_T_END) */
    enum reboot_phase phase;
    uint32_t fault_code;  /* randomized hex fault code displayed on crash/BIOS banner */
    double spin_dir;      /* +1.0 or -1.0 spiral direction per reboot */
};

static struct reboot_controller g_reboot;

static void init_reboot_controller(bool sim_mode) {
    memset(&g_reboot, 0, sizeof(g_reboot));
    g_reboot.initialized = true;
    g_reboot.sim_mode = sim_mode;
    g_reboot.rng = ((uint64_t)now_ns() ^ ((uint64_t)getpid() * 0xD6E8FEB86659FD93ULL) ^ 0x9E3779B97F4A7C15ULL);
    if (g_reboot.rng == 0) g_reboot.rng = 0x517CC1B727220A95ULL;
    g_reboot.spin_dir = (rand_int_r(&g_reboot.rng, 2) == 0) ? 1.0 : -1.0;

    double span = g_reboot_max_sec - g_reboot_min_sec;
    if (span < 0.0) span = 0.0;
    double first_delay = g_cli_reboot_now
        ? 0.0
        : (g_reboot_min_sec + rand01_r(&g_reboot.rng) * span);
    if (sim_mode) {
        g_reboot.sim_clock = 0.0;
        g_reboot.sim_next = first_delay;
    } else {
        int64_t now = now_ns();
        g_reboot.next_ns = now + (int64_t)(first_delay * 1e9);
    }
}

static void trigger_reboot_now(int64_t now_t_ns) {
    g_reboot.active = true;
    g_reboot.epoch++;
    g_reboot.t = 0.0;
    g_reboot.phase = REBOOT_FAULT;
    g_reboot.fault_code = 0x0000A000u | (uint32_t)(hash32((uint32_t)(g_reboot.rng ^ g_reboot.epoch)) & 0x5FFFu);
    g_reboot.spin_dir = (rand_int_r(&g_reboot.rng, 2) == 0) ? 1.0 : -1.0;
    if (g_reboot.sim_mode) {
        g_reboot.sim_start = g_reboot.sim_clock;
    } else {
        g_reboot.start_ns = now_t_ns;
    }
    fprintf(stderr, "matrix-wallpaper: HARD REBOOT #%llu initiated (fault=0x%04X)\n",
            (unsigned long long)g_reboot.epoch, g_reboot.fault_code);
}

static void update_global_reboot(int64_t now_t_ns, double sim_dt) {
    if (!g_reboot.initialized) init_reboot_controller(false);
    if (g_reboot.sim_mode) g_reboot.sim_clock += sim_dt;

    if (g_trigger_reboot) {
        g_trigger_reboot = 0;
        if (!g_reboot.active) {
            trigger_reboot_now(now_t_ns);
        }
    }

    if (!g_reboot.active) {
        if (!g_enable_reboot) {
            g_reboot.phase = REBOOT_IDLE;
            g_reboot.t = 0.0;
            return;
        }
        bool due = g_reboot.sim_mode
            ? (g_reboot.sim_clock >= g_reboot.sim_next)
            : (now_t_ns >= g_reboot.next_ns);
        if (due) {
            trigger_reboot_now(now_t_ns);
        } else {
            g_reboot.phase = REBOOT_IDLE;
            g_reboot.t = 0.0;
            return;
        }
    }

    double t = g_reboot.sim_mode
        ? (g_reboot.sim_clock - g_reboot.sim_start)
        : ((double)(now_t_ns - g_reboot.start_ns) * 1e-9);
    if (t < 0.0) t = 0.0;
    g_reboot.t = t;

    if (t < REBOOT_T_FAULT) {
        g_reboot.phase = REBOOT_FAULT;
    } else if (t < REBOOT_T_DIVE) {
        g_reboot.phase = REBOOT_DIVE;
    } else if (t < REBOOT_T_WORMHOLE) {
        g_reboot.phase = REBOOT_WORMHOLE;
    } else if (t < REBOOT_T_COLLAPSE) {
        g_reboot.phase = REBOOT_COLLAPSE;
    } else if (t < REBOOT_T_BIOS) {
        g_reboot.phase = REBOOT_BIOS;
    } else if (t < REBOOT_T_END) {
        g_reboot.phase = REBOOT_EMERGE;
    } else {
        g_reboot.active = false;
        g_reboot.phase = REBOOT_IDLE;
        g_reboot.t = 0.0;
        double span = g_reboot_max_sec - g_reboot_min_sec;
        if (span < 0.0) span = 0.0;
        double next_delay = g_reboot_min_sec + rand01_r(&g_reboot.rng) * span;
        if (g_reboot.sim_mode) {
            g_reboot.sim_next = g_reboot.sim_clock + next_delay;
        } else {
            g_reboot.next_ns = now_t_ns + (int64_t)(next_delay * 1e9);
        }
        fprintf(stderr, "matrix-wallpaper: HARD REBOOT #%llu complete — next in %.0fs\n",
                (unsigned long long)g_reboot.epoch, next_delay);
    }
}

/* Unified projected sprite instance (used identically by GPU VBO AND all-core CPU rasterizer!) */
struct sprite_inst {
    float sx, sy;
    float px_size;
    float alpha;
    float u0, v0;
    float cam_z;     /* camera-space Z for O(N) back-to-front depth sorting & cloud interleaving */
    uint16_t tier;
    uint16_t gidx;
};

struct cloud_inst {
    float sx, sy;
    float px_radius;
    float alpha;
    float seed;
    float tint_mix;
    float cam_z;
    uint8_t variant;
};

struct frame_scene {
    double cam_x, cam_y, cam_dist;
    double yaw, pitch, roll;
    double cy_yaw, sy_yaw;
    double cp_pit, sp_pit;
    double cr_rol, sr_rol;
    double cx, cy, fov;
    double proj_A, proj_B;
    int active_streams;
    bool glitching;
    bool show_face;
    double face_alpha;
    double fcx, fcy, fcz;
    double c_ly, s_ly, c_lp, s_lp;
    double face_scale, breathe;
    double t_form, t_hold, t_end;
    double form_u;
    bool show_whisper;
    double whisper_alpha;
    double whisper_x, whisper_y;
    double tide_alpha;
    double vig_alpha;
    double cloud_immersion; /* 0..1 smooth gradient veil when flying inside a cloud bank */
    double cloud_tint_mix;
    uint32_t tear_tick;
    uint32_t city_tick;     /* slow ~10 Hz city code shimmer counter */

    /* Hard Reboot / Crash -> Ground Dive -> Matrix Wormhole state */
    int    reboot_phase;
    double reboot_t;
    double city_vis;
    double cloud_vis;
    double rain_vis;
    double reassemble_u;     /* 0..1 during 30s REBOOT_EMERGE glyph reassembly (1.0 in normal flight) */
    uint32_t reassemble_tick; /* rapid Katakana decode tick while glyphs snap into place */
    double wormhole_alpha;
    double wormhole_scroll;
    double wormhole_bend_x;
    double wormhole_bend_y;
    double wormhole_screen_y_off; /* >0 during ground pan so wormhole opens on the ground below and sweeps up to center! */
    double wormhole_approach; /* 0..1: rises from deep abyss mouth up around camera during DIVE */
    double wormhole_spin;
    double crash_severity;
    double crt_collapse;
    double flash_alpha;
    double blackout_alpha;
    bool   show_reboot_ui;
    double reboot_ui_alpha;
    int    reboot_ui_stage;
};

struct output_stats {
    int64_t window_start_ns;
    int64_t last_present_ns;
    uint64_t frames;
    double min_dt_ms;
    double max_dt_ms;
    double sum_dt_ms;
    uint64_t hitch_count;
};

#ifdef HAVE_EGL_GLES
struct gpu_sprite_vertex_inst {
    float sx, sy;
    float px_size;
    float alpha;
    float u0, v0;
    float ndc_z;
    float pad;
};

struct gpu_cloud_vertex_inst {
    float sx, sy;
    float px_radius;
    float alpha;
    float ndc_z;
    float seed;
    float tint_mix;
    float pad;
};

struct gpu_state {
    bool initialized;
    EGLDisplay display;
    EGLConfig config;
    EGLContext context;
    EGLSurface dummy_surface;
    bool has_surfaceless;

    GLuint bg_prog;
    GLuint sprite_prog;
    GLuint cloud_prog;
    GLuint whisper_prog;
    GLuint post_prog;

    GLuint empty_vao;
    GLuint sprite_vao, sprite_vbos[VBO_RING_LEN];
    GLuint cloud_vao,  cloud_vbos[VBO_RING_LEN];
    int vbo_ring_idx;
    GLuint atlas_tex;
    uint8_t *tex_upload_buf;
    size_t tex_upload_cap;

    GLint bg_u_res, bg_u_void_c, bg_u_void_m, bg_u_void_e, bg_u_halo;
    GLint bg_u_primary, bg_u_bright, bg_u_glitch, bg_u_time, bg_u_yaw, bg_u_pitch, bg_u_roll;
    GLint bg_u_wormhole, bg_u_wh_center, bg_u_wh_spin;
    GLint spr_u_res, spr_u_uv_span, spr_u_tex;
    GLint cl_u_res, cl_u_time, cl_u_c_top, cl_u_c_mid, cl_u_c_bot, cl_u_c_glitch;
    GLint wh_u_res, wh_u_rect, wh_u_alpha, wh_u_tex;
    GLint post_u_res, post_u_void_e, post_u_tier4, post_u_tier3, post_u_halo, post_u_primary;
    GLint post_u_glitch, post_u_blackout, post_u_slice_y, post_u_slice_h;
    GLint post_u_tide_alpha, post_u_vig_alpha, post_u_cloud_veil, post_u_cloud_tint;
    GLint post_u_time, post_u_crash, post_u_crt_collapse, post_u_flash, post_u_blackout_full;

    struct gpu_sprite_vertex_inst *spr_gpu_buf;
    struct gpu_cloud_vertex_inst  *cl_gpu_buf;
};
#endif

/* ============================================================================
 * PERSISTENT ALL-CORE CPU WORKER THREAD POOL
 *  - Spawns 1 persistent worker thread per online logical CPU core (all 28 threads!)
 *  - Splits 3D projection/culling (GPU & CPU) and scanline rasterization (CPU)
 *    across every core in parallel, sleeping cleanly at 0% CPU between frames!
 * ============================================================================ */

enum pool_job_type {
    JOB_NONE = 0,
    JOB_PROJECT_SCENE = 1,
    JOB_RASTER_CPU_BANDS = 2,
};

struct output_state;

struct worker_pool {
    pthread_t threads[MAX_WORKERS];
    int num_workers;
    bool initialized;

    pthread_mutex_t mtx;
    pthread_cond_t cv_start;
    pthread_cond_t cv_done;

    uint64_t generation;
    int active_workers;
    int remaining;
    bool shutdown;

    enum pool_job_type job_type;
    struct output_state *cur_out;

    /* Lock-free per-worker scratch buffers for parallel 3D sprite projection */
    struct sprite_inst *worker_sprites[MAX_WORKERS];
    size_t worker_sprite_counts[MAX_WORKERS];
};

static struct worker_pool g_pool;

struct output_state {
    bool in_use;
    bool needs_recreate;
    bool needs_redraw;
    uint32_t global_name;
    struct wl_output *wl_output;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wl_callback *frame_cb;
    bool frame_ready;
    int width;
    int height;
    int refresh_mhz;
    bool configured;
    bool scene_inited;

    int64_t last_render_ns;
    int64_t next_frame_ns;
    int64_t last_commit_ns;

    /* CPU/SHM backend resources */
    struct shm_buf bufs[NUM_SHM_BUFS];
    struct shm_buf *pending_buf;
    uint32_t *bg_pixels;
    size_t bg_size;
    uint8_t *vig_alpha;
    int *vig_left;
    int *vig_right;

    /* Cached whisper bitmap */
    cairo_surface_t *whisper_surf;
    const uint32_t *whisper_pixels;
    int whisper_w;
    int whisper_h;
    int whisper_stride_px;

    /* Cached Hard Reboot / Crash & BIOS console bitmap */
    cairo_surface_t *reboot_surf;
    const uint32_t *reboot_pixels;
    int reboot_w;
    int reboot_h;
    int reboot_stride_px;
    int reboot_ui_stage_cached;
    uint64_t reboot_ui_epoch_cached;
    uint64_t reboot_reseeded_epoch;
    double wormhole_scroll_acc;
    double dive_drop_y;

#ifdef HAVE_EGL_GLES
    struct wl_egl_window *egl_window;
    EGLSurface egl_surface;
    GLuint whisper_tex;
    int whisper_tex_w;
    int whisper_tex_h;
    GLuint reboot_tex;
    int reboot_tex_w;
    int reboot_tex_h;
#endif

    /* 3D City Flythrough & Volumetric Gradient Clouds */
    double cam_dist;
    double smooth_yaw, smooth_pitch, smooth_roll;
    double next_block_z;
    int block_counter;
    struct bldg3d bldgs[MAX_BLDGS];
    int bldg_order[MAX_BLDGS];
    int bldg_count;
    struct traffic_streak traffic[NUM_TRAFFIC];

    struct cloud_bank cloud_banks[MAX_CLOUD_BANKS];
    struct cloud_puff cloud_puffs[MAX_CLOUD_PUFFS];
    int cloud_order[MAX_CLOUD_PUFFS];
    double next_cloud_z;

    /* Shared assembled & O(N) depth-sorted frame instance lists */
    struct sprite_inst *assembled_sprites;
    struct sprite_inst *sorted_sprites;
    size_t assembled_sprite_count;
    size_t depth_split_far;   /* index where cam_z crosses 14.0 (far -> mid cloud interleave) */
    size_t depth_split_near;  /* index where cam_z crosses 4.2  (mid -> near cloud interleave) */
    struct cloud_inst assembled_clouds[MAX_CLOUD_PUFFS];
    size_t assembled_cloud_count;

    /* Classic Matrix rain, coalescing faces, whispers, glitch */
    uint64_t rng;
    struct stream3d streams[NUM_STREAMS];
    int order[NUM_STREAMS];
    struct face_event face;
    struct whisper_event whisper;
    struct glitch_state glitch;
    double elapsed;
    double heart_phase;
    struct frame_scene scene;
    struct output_stats stats;
};

struct app_state {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct output_state outputs[MAX_OUTPUTS];
    PangoFontDescription *whisper_font;
    PangoFontDescription *reboot_font;
#ifdef HAVE_EGL_GLES
    struct gpu_state gpu;
#endif
};

static struct app_state g_app;

/* ============================================================================
 * 3D AVENUE FLIGHT SPLINE & PROCEDURAL MEGACITY / GRADIENT CLOUDS
 * ============================================================================ */

/* Smooth, endless winding cyberpunk avenue spline in absolute world Z */
static inline double street_center_x(double az) {
    return sin(az * 0.135) * 3.1
         + sin(az * 0.058 + 1.15) * 2.3
         + cos(az * 0.215 - 0.6) * 0.85;
}

static inline double flight_alt_y(double az) {
    /* Glides smoothly between mid-canyon (+1.0) and upper skyscraper crowns (-0.85) */
    return 0.15 + sin(az * 0.082) * 0.72 + cos(az * 0.043 + 0.7) * 0.35;
}

/* Transform world offset (wx, wy, wz) relative to camera into camera-space (x3, y3, z2) */
static inline void world_to_cam(const struct frame_scene *sc,
                                double dx, double dy, double dz,
                                double *out_x3, double *out_y3, double *out_z2) {
    double x1 =  dx * sc->cy_yaw + dz * sc->sy_yaw;
    double z1 = -dx * sc->sy_yaw + dz * sc->cy_yaw;
    double y2 =  dy * sc->cp_pit + z1 * sc->sp_pit;
    double z2 = -dy * sc->sp_pit + z1 * sc->cp_pit;
    *out_x3 = x1 * sc->cr_rol - y2 * sc->sr_rol;
    *out_y3 = x1 * sc->sr_rol + y2 * sc->cr_rol;
    *out_z2 = z2;
}

static void init_building_at(struct bldg3d *b, double az, int side, bool outer_row, uint64_t *rng) {
    memset(b, 0, sizeof(*b));
    double cx_street = street_center_x(az);
    b->wz = az;
    b->y_bottom = ABYSS_Y; /* Plunges endlessly into misty canyon depths below (no flat road!) */
    b->row_tier = outer_row ? 1 : 0;
    b->seed = (uint32_t)xorshift64(rng);
    /* 7 distinct pure-glyph architectural textures! */
    b->window_style = (uint8_t)rand_int_r(rng, 7);

    if (!outer_row) {
        /* Distinct, well-spaced street-canyon skyscrapers with breathing room for the night sky */
        b->half_w = 0.82 + rand01_r(rng) * 0.58;
        b->half_d = 0.85 + rand01_r(rng) * 0.62;
        double clearance = 2.40 + rand01_r(rng) * 1.15;
        b->wx = cx_street + (double)side * (clearance + b->half_w);
        double top_y = (rand01_r(rng) < 0.48)
                     ? (0.90 - rand01_r(rng) * 1.95)   /* mid-rise: glowing glyph roof & spires in frame */
                     : (-1.15 - rand01_r(rng) * 4.20); /* soaring pure-glyph megastructure */
        b->y_top = top_y;
    } else {
        /* Distant outer landmark megatowers */
        b->half_w = 1.12 + rand01_r(rng) * 0.82;
        b->half_d = 1.12 + rand01_r(rng) * 0.82;
        double clearance = 5.1 + rand01_r(rng) * 3.8;
        b->wx = cx_street + (double)side * (clearance + b->half_w);
        b->y_top = -1.50 - rand01_r(rng) * 5.20;
    }

    /* Architectural stepped setbacks (1 or 2 recessed upper penthouse crowns) */
    if (rand01_r(rng) < 0.65) {
        b->has_setback = true;
        b->sb_hw = b->half_w * (0.52 + rand01_r(rng) * 0.20);
        b->sb_hd = b->half_d * (0.52 + rand01_r(rng) * 0.20);
        b->sb_top = b->y_top - (0.75 + rand01_r(rng) * 1.55);

        if (rand01_r(rng) < 0.42) {
            b->has_setback2 = true;
            b->sb2_hw = b->sb_hw * 0.56;
            b->sb2_hd = b->sb_hd * 0.56;
            b->sb2_top = b->sb_top - (0.55 + rand01_r(rng) * 1.10);
        }
    }

    /* Rooftop antenna spires (single or twin!) & pulsing aviation beacons (~60%) */
    if (rand01_r(rng) < 0.60) {
        b->has_spire = true;
        b->twin_spires = (rand01_r(rng) < 0.35);
        b->spire_h = 0.95 + rand01_r(rng) * 1.95;
        b->beacon_tier = (rand01_r(rng) < 0.50) ? 4 : 3;
        b->beacon_phase = (float)(rand01_r(rng) * 6.28318);
    }

    /* Vertical floating glowing neon Matrix holo-signage on street-facing building corners */
    if (!outer_row && rand01_r(rng) < 0.42) {
        b->has_holo_sign = true;
        b->holo_side = (int8_t)(-side); /* Faces inward toward the canyon */
        b->holo_y0 = b->y_top + 0.45 + rand01_r(rng) * 1.4;
        b->holo_y1 = b->holo_y0 + 1.35 + rand01_r(rng) * 1.85;
        b->holo_tier = (rand01_r(rng) < 0.45) ? 4 : 3;
    }

    /* Multi-level glowing neon skybridges: both high overhead AND deep in the canyon below! */
    if (!outer_row && side == -1 && rand01_r(rng) < 0.32) {
        bool lower_bridge = (rand01_r(rng) < 0.48);
        if (lower_bridge) {
            b->has_skybridge = true;
            b->bridge_x2 = cx_street + 2.6;
            b->bridge_y = 2.05 + rand01_r(rng) * 1.90; /* Deep below camera flight path */
        } else if (b->y_top < -1.35) {
            b->has_skybridge = true;
            b->bridge_x2 = cx_street + 2.6;
            b->bridge_y = -1.70 - rand01_r(rng) * 1.05; /* High overhead */
        }
    }
}

static void init_traffic_streak(struct traffic_streak *tr, double base_z, uint64_t *rng) {
    double wz = base_z + rand01_r(rng) * (Z_CITY_FAR - 4.0);
    double cx = street_center_x(wz);
    bool cross_lane = (rand01_r(rng) < 0.65);
    tr->wz = wz;
    tr->wy = (rand01_r(rng) < 0.65)
           ? (1.85 + rand01_r(rng) * 3.10)   /* Deep canyon air-traffic lanes below */
           : (-1.60 - rand01_r(rng) * 2.20); /* High aerial transit lanes above */
    if (cross_lane) {
        double dir = (rand01_r(rng) < 0.5) ? 1.0 : -1.0;
        tr->wx = cx + (rand01_r(rng) * 2.0 - 1.0) * 8.0;
        tr->vx = dir * (2.2 + rand01_r(rng) * 3.4);
        tr->vz = 0.0;
    } else {
        double side = (rand01_r(rng) < 0.5) ? -1.0 : 1.0;
        tr->wx = cx + side * (1.2 + rand01_r(rng) * 1.1);
        tr->vx = 0.0;
        tr->vz = (rand01_r(rng) < 0.5 ? 1.0 : -1.0) * (2.6 + rand01_r(rng) * 3.6);
    }
    tr->tier = (rand01_r(rng) < 0.45) ? 4 : 3;
    tr->len = (uint8_t)(3 + rand_int_r(rng, 4));
    tr->seed = (uint32_t)xorshift64(rng);
}

static void spawn_city_block(struct output_state *out, double az, int slot_pair_start) {
    /* Cross-street rhythm: every 4th block opens a wide glowing cross-canyon vista */
    int blk = out->block_counter++;
    bool cross_street = ((blk % 4) == 3);
    int s0 = slot_pair_start;
    if (cross_street) {
        init_building_at(&out->bldgs[s0],     az, -1, true, &out->rng);
        init_building_at(&out->bldgs[s0 + 1], az, +1, true, &out->rng);
    } else {
        bool outer_l = (rand01_r(&out->rng) < 0.24);
        bool outer_r = (rand01_r(&out->rng) < 0.24);
        init_building_at(&out->bldgs[s0],     az, -1, outer_l, &out->rng);
        init_building_at(&out->bldgs[s0 + 1], az, +1, outer_r, &out->rng);
    }
}

static void spawn_cloud_bank(struct output_state *out, int bank_idx, double wz_center) {
    uint64_t *rng = &out->rng;
    struct cloud_bank *bk = &out->cloud_banks[bank_idx];
    bk->wz_center = wz_center;
    /* Last 2 banks form a high-altitude glowing sky cloud deck above the tallest towers;
     * the first 5 banks weave randomly through the city streets & straight across your flight path! */
    bool high_deck = (bank_idx >= MAX_CLOUD_BANKS - 2);
    bk->on_flight_path = !high_deck && (rand01_r(rng) < 0.68);

    double cx = street_center_x(wz_center);
    double cy = flight_alt_y(wz_center);
    double bank_x, bank_y;
    if (high_deck) {
        bank_x = cx + (rand01_r(rng) * 2.0 - 1.0) * 6.5;
        bank_y = -4.2 - rand01_r(rng) * 2.8; /* High dramatic sky deck above skyscrapers */
    } else if (bk->on_flight_path) {
        bank_x = cx + (rand01_r(rng) * 2.0 - 1.0) * 1.1;
        bank_y = cy + (rand01_r(rng) * 2.0 - 1.0) * 0.55;
    } else {
        bank_x = cx + (rand01_r(rng) < 0.5 ? -1.0 : 1.0) * (3.2 + rand01_r(rng) * 3.0);
        bank_y = cy - 0.9 - rand01_r(rng) * 1.8;
    }
    float bank_tint = (float)rand01_r(rng);

    int base = bank_idx * PUFFS_PER_BANK;
    for (int p = 0; p < PUFFS_PER_BANK; p++) {
        struct cloud_puff *cp = &out->cloud_puffs[base + p];
        double ang = rand01_r(rng) * 6.28318;
        double spread = 0.25 + rand01_r(rng) * 1.0;
        cp->wx = bank_x + cos(ang) * ((high_deck ? 5.2 : 2.7) * spread);
        cp->wy = bank_y + sin(ang) * ((high_deck ? 1.3 : 1.1) * spread);
        cp->wz = wz_center + (rand01_r(rng) * 2.0 - 1.0) * (high_deck ? 5.5 : 3.8);
        cp->radius = (high_deck ? 2.8 : 1.65) + rand01_r(rng) * (high_deck ? 3.2 : 2.15);
        cp->drift_x = (rand01_r(rng) * 2.0 - 1.0) * 0.24;
        cp->drift_y = (rand01_r(rng) * 2.0 - 1.0) * 0.08;
        cp->base_alpha = (float)(high_deck ? (0.16 + rand01_r(rng) * 0.16) : (0.20 + rand01_r(rng) * 0.20));
        cp->seed = (float)(rand01_r(rng) * 100.0);
        cp->tint_mix = bank_tint;
        cp->variant = (uint8_t)rand_int_r(rng, NUM_CLOUD_VARIANTS);
        cp->cam_z = 0.0;
    }
}

static void reset_stream(struct stream3d *s, double z_min, double z_max, uint64_t *rng) {
    s->x = (rand01_r(rng) * 2.0 - 1.0) * WORLD_X;
    s->y = (rand01_r(rng) * 2.0 - 1.0) * WORLD_Y - 0.6;
    s->z = z_min + rand01_r(rng) * (z_max - z_min);
    s->fall_speed = 0.50 + rand01_r(rng) * 0.75;
    s->spacing = 0.115 + rand01_r(rng) * 0.035;
    s->mut_timer = rand01_r(rng) * 0.09;
    for (int k = 0; k < TAIL_LEN; k++) {
        s->glyphs[k] = rand_int_r(rng, NUM_GLYPHS);
    }
}

static void init_output_scene_state(struct output_state *out) {
    if (out->scene_inited) return;
    out->rng = ((uint64_t)now_ns() ^ ((uint64_t)getpid() << 32) ^ ((uint64_t)out->global_name * 0x9E3779B97F4A7C15ULL));
    if (out->rng == 0) out->rng = 0xCAFEBABE12345678ULL;

    if (!out->assembled_sprites) {
        out->assembled_sprites = malloc(MAX_SPRITE_INST * sizeof(struct sprite_inst));
    }
    if (!out->sorted_sprites) {
        out->sorted_sprites = malloc(MAX_SPRITE_INST * sizeof(struct sprite_inst));
    }

    out->cam_dist = 0.0;
    out->smooth_yaw = 0.0;
    out->smooth_pitch = 0.0;
    out->smooth_roll = 0.0;
    out->block_counter = 0;

    /* Populate well-spaced pure-glyph megacity canyon from z=2.5 out beyond Z_SPAWN_AHEAD */
    out->bldg_count = MAX_BLDGS;
    double az = 2.8;
    for (int i = 0; i < MAX_BLDGS; i += 2) {
        spawn_city_block(out, az, i);
        out->bldg_order[i] = i;
        out->bldg_order[i + 1] = i + 1;
        az += 1.90 + rand01_r(&out->rng) * 0.72;
    }
    out->next_block_z = az;

    for (int t = 0; t < NUM_TRAFFIC; t++) {
        init_traffic_streak(&out->traffic[t], 3.0, &out->rng);
    }

    /* Populate initial procedural volumetric gradient cloud banks */
    double cz = 9.0;
    for (int b = 0; b < MAX_CLOUD_BANKS; b++) {
        spawn_cloud_bank(out, b, (b >= MAX_CLOUD_BANKS - 2) ? (14.0 + (b - (MAX_CLOUD_BANKS - 2)) * 14.0) : cz);
        if (b < MAX_CLOUD_BANKS - 2) cz += 10.5 + rand01_r(&out->rng) * 8.5;
    }
    out->next_cloud_z = cz;
    for (int p = 0; p < MAX_CLOUD_PUFFS; p++) out->cloud_order[p] = p;

    for (int i = 0; i < NUM_STREAMS; i++) {
        reset_stream(&out->streams[i], Z_NEAR + 0.2, Z_FAR, &out->rng);
        out->order[i] = i;
    }

    out->face.active = false;
    out->face.subliminal = false;
    out->face.lunge = false;
    out->face.last_face_idx = -1;
    out->face.timer = 4.5;
    out->face.fx_timer = 0.0;
    out->face.strobe_alpha = 1.0;

    out->whisper.active = false;
    out->whisper.forced = false;
    out->whisper.timer = 7.0;
    out->whisper.dirty_tex = false;

    out->glitch.timer = 3.2;
    out->glitch.active_time = 0.0;
    out->glitch.shear_timer = 0.0;
    out->glitch.tide_timer = 24.0 + rand01_r(&out->rng) * 40.0;
    out->glitch.tide_time = 0.0;
    out->reboot_ui_stage_cached = -1;
    out->reboot_ui_epoch_cached = 0;
    out->reboot_reseeded_epoch = 0;
    out->wormhole_scroll_acc = 0.0;
    out->dive_drop_y = 0.0;
    out->elapsed = 0.0;
    out->heart_phase = 0.0;
    out->scene_inited = true;
}

/* Re-seed a brand-new megacity sector silently during the pitch-black CRT power-off window */
static void reseed_city_after_reboot(struct output_state *out) {
    uint64_t *rng = &out->rng;
    out->cam_dist += 90.0 + rand01_r(rng) * 140.0;
    double az = out->cam_dist;
    double cam_x = street_center_x(az);
    double cam_y = flight_alt_y(az);
    double look_x = street_center_x(az + 4.8);
    double look_y = flight_alt_y(az + 5.2);
    out->smooth_yaw   = -atan2(look_x - cam_x, 4.8) * 0.82;
    out->smooth_pitch = -atan2(look_y - cam_y, 5.2) * 0.65;
    out->smooth_roll  = 0.0;
    out->dive_drop_y  = 0.0;
    out->wormhole_scroll_acc = 0.0;

    double bz = az + 2.8;
    for (int i = 0; i < out->bldg_count; i += 2) {
        spawn_city_block(out, bz, i);
        out->bldg_order[i] = i;
        out->bldg_order[i + 1] = i + 1;
        bz += 1.90 + rand01_r(rng) * 0.72;
    }
    out->next_block_z = bz;

    for (int t = 0; t < NUM_TRAFFIC; t++) {
        init_traffic_streak(&out->traffic[t], az + 3.0, rng);
    }

    double cz = az + 9.0;
    for (int b = 0; b < MAX_CLOUD_BANKS; b++) {
        spawn_cloud_bank(out, b, (b >= MAX_CLOUD_BANKS - 2) ? (az + 14.0 + (b - (MAX_CLOUD_BANKS - 2)) * 14.0) : cz);
        if (b < MAX_CLOUD_BANKS - 2) cz += 10.5 + rand01_r(rng) * 8.5;
    }
    out->next_cloud_z = cz;
    for (int p = 0; p < MAX_CLOUD_PUFFS; p++) out->cloud_order[p] = p;

    for (int i = 0; i < NUM_STREAMS; i++) {
        reset_stream(&out->streams[i], Z_NEAR + 0.2, Z_FAR, rng);
        out->order[i] = i;
    }

    out->face.active = false;
    out->face.timer = 6.0 + rand01_r(rng) * 8.0;
    out->whisper.active = false;
    out->whisper.timer = 9.0 + rand01_r(rng) * 10.0;
    out->glitch.active_time = 0.0;
    out->glitch.timer = 4.0 + rand01_r(rng) * 5.0;
    out->glitch.tide_time = 0.0;
}

static void start_face_event(struct output_state *out, bool subliminal, bool lunge) {
    struct face_event *fe = &out->face;
    uint64_t *rng = &out->rng;
    int idx = rand_int_r(rng, NUM_MATRIX_FACES);
    if (NUM_MATRIX_FACES > 1 && idx == fe->last_face_idx) {
        idx = (idx + 1 + rand_int_r(rng, NUM_MATRIX_FACES - 1)) % NUM_MATRIX_FACES;
    }
    fe->active = true;
    fe->subliminal = subliminal;
    fe->lunge = lunge && !subliminal;
    fe->face_idx = idx;
    fe->last_face_idx = idx;
    fe->timer = 0.0;
    fe->fx_timer = 0.0;
    fe->jitter_yaw = 0.0;
    fe->jitter_pit = 0.0;
    fe->strobe_alpha = 1.0;

    /* Anchored relative to the camera's forward corridor */
    if (subliminal) {
        double side = (rand_int_r(rng, 2) == 0) ? -1.0 : 1.0;
        fe->anchor_x = side * (0.65 + rand01_r(rng) * 0.40);
        fe->anchor_y = (rand01_r(rng) * 2.0 - 1.0) * 0.25;
        fe->anchor_z = 2.40;
    } else {
        fe->anchor_x = (rand01_r(rng) * 2.0 - 1.0) * 0.25;
        fe->anchor_y = -0.08;
        fe->anchor_z = 2.45;
    }

    const struct face_def *fd = &MATRIX_FACES[idx];
    int n = fd->count < MAX_FACE_PTS ? fd->count : MAX_FACE_PTS;
    for (int i = 0; i < n; i++) {
        fe->parts[i].start_x = fd->pts[i].x * 1.15 + (rand01_r(rng) * 2.0 - 1.0) * 1.1;
        fe->parts[i].start_y = fd->pts[i].y * 1.15 - 1.2 - rand01_r(rng) * 1.6;
        fe->parts[i].start_z = (rand01_r(rng) * 2.0 - 1.0) * 1.4;
        fe->parts[i].fall_v  = 0.75 + rand01_r(rng) * 0.95;
        fe->parts[i].glyph   = rand_int_r(rng, NUM_GLYPHS);
        fe->parts[i].mut_timer = rand01_r(rng) * 0.10;
    }
}

static void bake_whisper_surface(struct output_state *out) {
    if (!out->whisper.active || !out->whisper.dirty_tex) return;
    out->whisper.dirty_tex = false;

    if (out->whisper_surf) {
        cairo_surface_destroy(out->whisper_surf);
        out->whisper_surf = NULL;
        out->whisper_pixels = NULL;
    }

    cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *tcr = cairo_create(tmp);
    PangoLayout *layout = pango_cairo_create_layout(tcr);
    pango_layout_set_font_description(layout, g_app.whisper_font);
    pango_layout_set_text(layout, out->whisper.rendered, -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);
    g_object_unref(layout);
    cairo_destroy(tcr);
    cairo_surface_destroy(tmp);

    int w = tw + 12, h = th + 8;
    if (w < 8) w = 8;
    if (h < 8) h = 8;

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(surf);
    PangoLayout *dl = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(dl, g_app.whisper_font);
    pango_layout_set_text(dl, out->whisper.rendered, -1);

    cairo_set_source_rgba(cr, g_theme.tier[4][0], g_theme.tier[4][1], g_theme.tier[4][2], 0.55);
    cairo_move_to(cr, 3.0, 1.0);
    pango_cairo_show_layout(cr, dl);

    cairo_set_source_rgba(cr, g_theme.tier[3][0], g_theme.tier[3][1], g_theme.tier[3][2], 1.0);
    cairo_move_to(cr, 0.0, 0.0);
    pango_cairo_show_layout(cr, dl);

    g_object_unref(dl);
    cairo_destroy(cr);
    cairo_surface_flush(surf);

    out->whisper_surf = surf;
    out->whisper_pixels = (const uint32_t *)cairo_image_surface_get_data(surf);
    out->whisper_w = w;
    out->whisper_h = h;
    out->whisper_stride_px = cairo_image_surface_get_stride(surf) / 4;

#ifdef HAVE_EGL_GLES
    if (g_use_gpu && g_app.gpu.initialized) {
        size_t need = (size_t)w * (size_t)h * 4;
        if (need > g_app.gpu.tex_upload_cap) {
            uint8_t *nb = realloc(g_app.gpu.tex_upload_buf, need);
            if (nb) { g_app.gpu.tex_upload_buf = nb; g_app.gpu.tex_upload_cap = need; }
        }
        uint8_t *rgba = (g_app.gpu.tex_upload_cap >= need) ? g_app.gpu.tex_upload_buf : NULL;
        if (rgba) {
            for (int y = 0; y < h; y++) {
                const uint32_t *srow = out->whisper_pixels + y * out->whisper_stride_px;
                uint8_t *drow = rgba + (size_t)y * (size_t)w * 4;
                for (int x = 0; x < w; x++) {
                    uint32_t p = srow[x];
                    drow[x * 4 + 0] = (uint8_t)((p >> 16) & 0xFF);
                    drow[x * 4 + 1] = (uint8_t)((p >> 8) & 0xFF);
                    drow[x * 4 + 2] = (uint8_t)(p & 0xFF);
                    drow[x * 4 + 3] = (uint8_t)((p >> 24) & 0xFF);
                }
            }
            bool created = false;
            if (!out->whisper_tex) { glGenTextures(1, &out->whisper_tex); created = true; }
            glBindTexture(GL_TEXTURE_2D, out->whisper_tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            if (created) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }
            if (!created && out->whisper_tex_w == w && out->whisper_tex_h == h) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            } else {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                out->whisper_tex_w = w;
                out->whisper_tex_h = h;
            }
        }
    }
#endif
}

/* Bake crisp crash-panic or BIOS hard-reboot console overlay (only re-rendered on stage change!) */
static void bake_reboot_ui_surface(struct output_state *out, int stage) {
    if (stage <= 0) return;
    if (out->reboot_ui_stage_cached == stage && out->reboot_ui_epoch_cached == g_reboot.epoch && out->reboot_surf) {
        return;
    }
    out->reboot_ui_stage_cached = stage;
    out->reboot_ui_epoch_cached = g_reboot.epoch;

    if (out->reboot_surf) {
        cairo_surface_destroy(out->reboot_surf);
        out->reboot_surf = NULL;
        out->reboot_pixels = NULL;
    }

    char lines[6][128];
    int n_lines = 0;
    bool is_panic = (stage < 10);
    uint32_t fc = g_reboot.fault_code ? g_reboot.fault_code : 0xDEADu;

    if (stage == 1) {
        snprintf(lines[0], sizeof(lines[0]), "[!!] KERNEL PANIC // MATRIX_CONSTRUCT DESYNC [0x%04X]", fc);
        snprintf(lines[1], sizeof(lines[1]), "     FATAL: GRAVITY_BUS_LOCK LOST — CORRUPT VECTOR");
        n_lines = 2;
    } else if (stage == 2) {
        snprintf(lines[0], sizeof(lines[0]), "[!!] KERNEL PANIC // MATRIX_CONSTRUCT DESYNC [0x%04X]", fc);
        snprintf(lines[1], sizeof(lines[1]), "     FATAL: GRAVITY_BUS_LOCK LOST — CORRUPT VECTOR");
        snprintf(lines[2], sizeof(lines[2]), ">>>  INITIATING HARD REBOOT — OPENING WORMHOLE VECTOR");
        n_lines = 3;
    } else {
        int show = stage - 9; /* stage 10..15 -> 1..6 lines */
        if (show < 1) show = 1;
        if (show > 6) show = 6;
        snprintf(lines[0], sizeof(lines[0]), "[  0.0000] MATRIX_OS // COLD HARD REBOOT SEQUENCE");
        snprintf(lines[1], sizeof(lines[1]), "[  0.1428] FAULT 0x%04X: CONSTRUCT_BUS_PARITY [CLEARED]", fc);
        snprintf(lines[2], sizeof(lines[2]), "[  0.3891] PURGING CORRUPT GLYPH SECTORS......... OK");
        snprintf(lines[3], sizeof(lines[3]), "[  0.6410] RE-SEEDING 3D MEGACITY MATRIX......... OK");
        snprintf(lines[4], sizeof(lines[4]), "[  0.9104] SYNCING NEURAL RAIN STREAMS........... OK");
        snprintf(lines[5], sizeof(lines[5]), "[  1.2400] MOUNTING REALITY_LAYER_0.............. ONLINE _");
        n_lines = show;
    }

    char combined[1024];
    combined[0] = '\0';
    for (int i = 0; i < n_lines; i++) {
        if (i > 0) strncat(combined, "\n", sizeof(combined) - strlen(combined) - 1);
        strncat(combined, lines[i], sizeof(combined) - strlen(combined) - 1);
    }

    PangoFontDescription *font = g_app.reboot_font ? g_app.reboot_font : g_app.whisper_font;
    cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *tcr = cairo_create(tmp);
    PangoLayout *layout = pango_cairo_create_layout(tcr);
    pango_layout_set_font_description(layout, font);
    pango_layout_set_spacing(layout, 6 * PANGO_SCALE);
    pango_layout_set_text(layout, combined, -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);
    g_object_unref(layout);
    cairo_destroy(tcr);
    cairo_surface_destroy(tmp);

    int pad_x = is_panic ? 22 : 24;
    int pad_y = is_panic ? 16 : 18;
    int w = tw + pad_x * 2;
    int h = th + pad_y * 2;
    if (w < 64) w = 64;
    if (h < 32) h = 32;

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(surf);

    if (is_panic) {
        /* Dark translucent panic box with crisp warning accent border */
        cairo_set_source_rgba(cr, g_theme.void_e[0], g_theme.void_e[1], g_theme.void_e[2], 0.86);
        cairo_rectangle(cr, 0, 0, w, h);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, g_theme.tier[4][0], g_theme.tier[4][1], g_theme.tier[4][2], 0.92);
        cairo_set_line_width(cr, 2.0);
        cairo_rectangle(cr, 1.0, 1.0, w - 2.0, h - 2.0);
        cairo_stroke(cr);
    }

    PangoLayout *dl = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(dl, font);
    pango_layout_set_spacing(dl, 6 * PANGO_SCALE);
    pango_layout_set_text(dl, combined, -1);

    /* Subtle chromatic phosphor glow behind monospace console lines */
    if (is_panic) {
        cairo_set_source_rgba(cr, g_theme.tier[4][0], g_theme.tier[4][1], g_theme.tier[4][2], 0.60);
    } else {
        cairo_set_source_rgba(cr, g_theme.halo[0], g_theme.halo[1], g_theme.halo[2], 0.50);
    }
    cairo_move_to(cr, pad_x + 2.0, pad_y + 1.0);
    pango_cairo_show_layout(cr, dl);

    if (is_panic) {
        cairo_set_source_rgba(cr, g_theme.tier[3][0], g_theme.tier[3][1], g_theme.tier[3][2], 0.98);
    } else {
        cairo_set_source_rgba(cr, g_theme.tier[3][0], g_theme.tier[3][1], g_theme.tier[3][2], 0.96);
    }
    cairo_move_to(cr, pad_x, pad_y);
    pango_cairo_show_layout(cr, dl);

    g_object_unref(dl);
    cairo_destroy(cr);
    cairo_surface_flush(surf);

    out->reboot_surf = surf;
    out->reboot_pixels = (const uint32_t *)cairo_image_surface_get_data(surf);
    out->reboot_w = w;
    out->reboot_h = h;
    out->reboot_stride_px = cairo_image_surface_get_stride(surf) / 4;

#ifdef HAVE_EGL_GLES
    if (g_use_gpu && g_app.gpu.initialized) {
        size_t need = (size_t)w * (size_t)h * 4;
        if (need > g_app.gpu.tex_upload_cap) {
            uint8_t *nb = realloc(g_app.gpu.tex_upload_buf, need);
            if (nb) { g_app.gpu.tex_upload_buf = nb; g_app.gpu.tex_upload_cap = need; }
        }
        uint8_t *rgba = (g_app.gpu.tex_upload_cap >= need) ? g_app.gpu.tex_upload_buf : NULL;
        if (rgba) {
            for (int y = 0; y < h; y++) {
                const uint32_t *srow = out->reboot_pixels + y * out->reboot_stride_px;
                uint8_t *drow = rgba + (size_t)y * (size_t)w * 4;
                for (int x = 0; x < w; x++) {
                    uint32_t p = srow[x];
                    drow[x * 4 + 0] = (uint8_t)((p >> 16) & 0xFF);
                    drow[x * 4 + 1] = (uint8_t)((p >> 8) & 0xFF);
                    drow[x * 4 + 2] = (uint8_t)(p & 0xFF);
                    drow[x * 4 + 3] = (uint8_t)((p >> 24) & 0xFF);
                }
            }
            bool created = false;
            if (!out->reboot_tex) { glGenTextures(1, &out->reboot_tex); created = true; }
            glBindTexture(GL_TEXTURE_2D, out->reboot_tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            if (created) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }
            if (!created && out->reboot_tex_w == w && out->reboot_tex_h == h) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            } else {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                out->reboot_tex_w = w;
                out->reboot_tex_h = h;
            }
        }
    }
#endif
}

static void update_output_scene(struct output_state *out, double dt) {
    uint64_t *rng = &out->rng;
    struct frame_scene *sc = &out->scene;
    memset(sc, 0, sizeof(*sc));

    out->elapsed += dt;
    double t = out->elapsed;

    /* Default normal-flight visibility & reboot parameters */
    sc->reboot_phase   = (int)g_reboot.phase;
    sc->reboot_t       = g_reboot.t;
    sc->city_vis       = 1.0;
    sc->cloud_vis      = 1.0;
    sc->rain_vis       = 1.0;
    sc->reassemble_u   = 1.0;
    sc->reassemble_tick = (uint32_t)(t * 20.0);
    sc->wormhole_alpha = 0.0;
    sc->wormhole_approach = 0.0;
    sc->wormhole_spin  = 0.0;
    sc->crash_severity = 0.0;
    sc->crt_collapse   = 0.0;
    sc->flash_alpha    = 0.0;
    sc->blackout_alpha = 0.0;
    sc->show_reboot_ui = false;
    sc->reboot_ui_alpha = 0.0;
    sc->reboot_ui_stage = 0;

    /* Silently re-seed a brand-new megacity sector during pitch-black CRT power-off */
    if ((g_reboot.phase == REBOOT_COLLAPSE && g_reboot.t >= 7.42) ||
        g_reboot.phase == REBOOT_BIOS || g_reboot.phase == REBOOT_EMERGE) {
        if (out->reboot_reseeded_epoch != g_reboot.epoch) {
            out->reboot_reseeded_epoch = g_reboot.epoch;
            reseed_city_after_reboot(out);
        }
    }

    /* Constant smooth flight forward through the endless winding Matrix city streets */
    double fly_speed = 2.35 + 0.45 * sin(t * 0.21);
    double rt = g_reboot.t;
    enum reboot_phase rph = g_reboot.phase;

    if (rph == REBOOT_FAULT) {
        double u = rt / REBOOT_T_FAULT;
        /* Stuttering deceleration as construct engine chokes & gravity lock breaks */
        double choke = (fmod(rt * 7.5, 1.0) < 0.22) ? 0.15 : 1.0;
        fly_speed *= (1.0 - 0.72 * smoothstep(u)) * choke;
    } else if (rph == REBOOT_DIVE) {
        double u = (rt - REBOOT_T_FAULT) / (REBOOT_T_DIVE - REBOOT_T_FAULT);
        fly_speed *= (0.28 * (1.0 - smoothstep(u)));
    } else if (rph == REBOOT_WORMHOLE || rph == REBOOT_COLLAPSE || rph == REBOOT_BIOS) {
        fly_speed = 0.0;
    } else if (rph == REBOOT_EMERGE) {
        double u = (rt - REBOOT_T_BIOS) / (REBOOT_T_END - REBOOT_T_BIOS);
        fly_speed *= (0.42 + 0.58 * smoothstep(u));
    }

    out->cam_dist += fly_speed * dt;
    double az = out->cam_dist;

    double cam_x = street_center_x(az);
    double cam_y = flight_alt_y(az);
    double look_x = street_center_x(az + 4.8);
    double look_y = flight_alt_y(az + 5.2);

    /* Tangent look-ahead yaw & pitch + smooth banking roll into every skyscraper curve */
    double target_yaw   = -atan2(look_x - cam_x, 4.8) * 0.82;
    double target_pitch = -atan2(look_y - cam_y, 5.2) * 0.65;
    double target_roll  = -target_yaw * 0.34;
    if (target_roll >  0.22) target_roll =  0.22;
    if (target_roll < -0.22) target_roll = -0.22;

    double damp = 1.0 - exp(-dt * 3.8);
    if (rph == REBOOT_IDLE || rph == REBOOT_FAULT || rph == REBOOT_EMERGE) {
        out->smooth_yaw   += (target_yaw   - out->smooth_yaw)   * damp;
        out->smooth_pitch += (target_pitch - out->smooth_pitch) * damp;
        out->smooth_roll  += (target_roll  - out->smooth_roll)  * damp;
    }

    double base_fov = (double)(out->width < out->height ? out->width : out->height) * 0.82;
    double eff_fov   = base_fov;
    double eff_yaw   = out->smooth_yaw;
    double eff_pitch = out->smooth_pitch;
    double eff_roll  = out->smooth_roll;
    double eff_cam_y = cam_y;

    /* Apply 6-phase Hard Reboot choreography */
    if (rph == REBOOT_IDLE) {
        out->dive_drop_y = 0.0;
        out->wormhole_scroll_acc = 0.0;
    } else if (rph == REBOOT_FAULT) {
        double u = rt / REBOOT_T_FAULT;
        double su = smoothstep(u);
        /* Escalating violent crash vibration & destabilized camera tremor */
        double amp = 0.014 + 0.052 * su;
        eff_yaw   += amp * (sin(rt * 61.0) * 0.65 + cos(rt * 113.0) * 0.35);
        eff_pitch += amp * (cos(rt * 53.0) * 0.60 - 0.14 * su);
        eff_roll  += amp * 1.45 * sin(rt * 47.0 + 0.7);
        sc->crash_severity = 0.32 + 0.68 * su;
        sc->show_reboot_ui = true;
        sc->reboot_ui_stage = (u < 0.52) ? 1 : 2;
        double flick = (sin(rt * 58.0) > -0.78) ? 1.0 : 0.35;
        sc->reboot_ui_alpha = (0.78 + 0.22 * su) * flick;
        out->dive_drop_y = 0.0;
    } else if (rph == REBOOT_DIVE) {
        double u = (rt - REBOOT_T_FAULT) / (REBOOT_T_DIVE - REBOOT_T_FAULT);
        double pan_u = smoothstep(u * 1.18);
        /* Camera pitches swiftly straight DOWN toward the ground (-1.48 rad ≈ -85 deg)! */
        eff_pitch = out->smooth_pitch * (1.0 - pan_u) + (-1.48) * pan_u;
        eff_yaw   = out->smooth_yaw * (1.0 - pan_u) + sin(u * 14.0) * 0.035 * (1.0 - u * 0.5);
        eff_roll  = out->smooth_roll * (1.0 - pan_u)
                  + g_reboot.spin_dir * (0.38 * sin(u * 3.14159) + 1.15 * u * u);

        /* Accelerating downward free-fall straight into the abyssal wormhole mouth! */
        double fall_vel = 2.5 + 24.0 * u * u;
        out->dive_drop_y += fall_vel * dt;
        eff_cam_y = cam_y + out->dive_drop_y;

        /* Vertigo FOV widening as gravity pulls you straight into the ground */
        eff_fov = base_fov * (1.0 - 0.22 * smoothstep(u));

        /* Matrix Wormhole opens ON THE GROUND below & sweeps up into dead-center as camera pans down! */
        sc->wormhole_alpha        = smoothstep((u - 0.08) / 0.82);
        sc->wormhole_approach     = smoothstep((u - 0.05) / 0.95);
        sc->wormhole_screen_y_off = (1.0 - pan_u) * 0.46;
        out->wormhole_scroll_acc += (5.0 + 14.0 * u * u) * dt;
        sc->wormhole_scroll   = out->wormhole_scroll_acc;
        sc->wormhole_spin     = g_reboot.spin_dir * (1.15 * u * u);
        sc->wormhole_bend_x   = sin(rt * 2.1) * 0.04 * sc->wormhole_alpha;
        sc->wormhole_bend_y   = cos(rt * 1.8) * 0.03 * sc->wormhole_alpha;

        /* Fade city walls & clouds smoothly as you drop past the canyon floor into the vortex */
        sc->city_vis  = 1.0 - smoothstep((u - 0.58) / 0.42);
        sc->cloud_vis = 1.0 - smoothstep((u - 0.35) / 0.45);
        sc->rain_vis  = 1.0 - 0.55 * smoothstep((u - 0.40) / 0.60);
        sc->crash_severity = 0.62 * (1.0 - 0.55 * u);
        if (u < 0.38) {
            sc->show_reboot_ui = true;
            sc->reboot_ui_stage = 2;
            sc->reboot_ui_alpha = (1.0 - u / 0.38) * 0.85;
        }
    } else if (rph == REBOOT_WORMHOLE) {
        double u = (rt - REBOOT_T_DIVE) / (REBOOT_T_WORMHOLE - REBOOT_T_DIVE);
        eff_pitch = -1.48;
        eff_yaw   = 0.0;
        /* Accelerating corkscrew spin plunging down the spiraling Matrix wormhole */
        eff_roll  = g_reboot.spin_dir * (1.15 + u * 6.4 + 0.40 * sin(u * 8.5));
        eff_fov   = base_fov * (0.78 - 0.14 * smoothstep(u));

        sc->city_vis       = 0.0;
        sc->cloud_vis      = 0.0;
        sc->rain_vis       = 0.55;
        sc->wormhole_alpha = 1.0;
        sc->wormhole_approach = 1.0;
        out->wormhole_scroll_acc += (15.0 + 22.0 * u * u) * dt;
        sc->wormhole_scroll = out->wormhole_scroll_acc;
        sc->wormhole_spin   = g_reboot.spin_dir * (1.15 + u * 6.4);
        sc->wormhole_bend_x = sin(rt * 1.9) * 0.11 + cos(rt * 3.1) * 0.04;
        sc->wormhole_bend_y = cos(rt * 1.6) * 0.09 + sin(rt * 2.7) * 0.03;

        /* Final singularity surge right before hard crash collapse */
        if (u > 0.78) {
            double su = (u - 0.78) / 0.22;
            sc->flash_alpha    = smoothstep(su) * 0.88;
            sc->crash_severity = 0.35 + 0.65 * su;
        } else {
            sc->crash_severity = 0.14 + 0.16 * (0.5 + 0.5 * sin(rt * 13.0));
        }
    } else if (rph == REBOOT_COLLAPSE) {
        double u = (rt - REBOOT_T_WORMHOLE) / (REBOOT_T_COLLAPSE - REBOOT_T_WORMHOLE);
        sc->city_vis  = 0.0;
        sc->cloud_vis = 0.0;
        sc->rain_vis  = 0.0;
        if (u < 0.16) {
            /* Blinding singularity whiteout + violent crash tear */
            double su = u / 0.16;
            sc->wormhole_alpha = 1.0 - su;
            sc->wormhole_approach = 1.0;
            sc->wormhole_scroll = out->wormhole_scroll_acc;
            sc->flash_alpha = 0.95 * (1.0 - 0.35 * su);
            sc->crash_severity = 1.0;
        } else if (u < 0.50) {
            /* Classic CRT hard power-off collapse -> razor-thin horizontal beam -> center spark! */
            double cu = (u - 0.16) / 0.34;
            sc->wormhole_alpha = (1.0 - cu) * 0.35;
            sc->wormhole_approach = 1.0;
            sc->wormhole_scroll = out->wormhole_scroll_acc;
            sc->crt_collapse = cu;
            sc->flash_alpha = (1.0 - cu) * 0.35;
            sc->crash_severity = (1.0 - cu) * 0.70;
        } else {
            /* Dead-silent pitch-black hard power-off window (city silently re-seeds here!) */
            sc->blackout_alpha = 1.0;
        }
    } else if (rph == REBOOT_BIOS) {
        double u = (rt - REBOOT_T_COLLAPSE) / (REBOOT_T_BIOS - REBOOT_T_COLLAPSE);
        sc->city_vis       = 0.0;
        sc->cloud_vis      = 0.0;
        sc->rain_vis       = smoothstep((u - 0.35) / 0.65) * 0.35;
        sc->blackout_alpha = 0.95 - 0.12 * smoothstep(u);
        sc->show_reboot_ui = true;
        int line_stage = 10 + (int)(u * 6.0);
        if (line_stage > 15) line_stage = 15;
        sc->reboot_ui_stage = line_stage;
        sc->reboot_ui_alpha = (u < 0.08) ? (u / 0.08) : 1.0;
    } else if (rph == REBOOT_EMERGE) {
        /* 30.0-second slow 3D glyph-by-glyph reassembly & world re-materialization! */
        double u = (rt - REBOOT_T_BIOS) / (REBOOT_T_END - REBOOT_T_BIOS);
        if (u < 0.0) u = 0.0;
        if (u > 1.0) u = 1.0;
        sc->city_vis       = 1.0; /* Per-glyph 3D reassembly controls every city glyph individually! */
        sc->reassemble_u   = u;
        sc->cloud_vis      = smoothstep((u - 0.42) / 0.56);
        sc->rain_vis       = 0.35 + 0.65 * smoothstep(u / 0.22);
        sc->blackout_alpha = (u < 0.09) ? (0.83 * (1.0 - smoothstep(u / 0.09))) : 0.0;
        if (u < 0.025) {
            sc->flash_alpha    = 0.34 * (1.0 - u / 0.025);
            sc->crash_severity = 0.24 * (1.0 - u / 0.025);
        }
        if (u < 0.07) {
            sc->show_reboot_ui = true;
            sc->reboot_ui_stage = 15;
            sc->reboot_ui_alpha = (u < 0.03) ? 1.0 : (1.0 - (u - 0.03) / 0.04);
        }
    }

    sc->cam_x    = cam_x;
    sc->cam_y    = eff_cam_y;
    sc->cam_dist = az;
    sc->yaw      = eff_yaw;
    sc->pitch    = eff_pitch;
    sc->roll     = eff_roll;
    sc->cy_yaw = cos(sc->yaw);   sc->sy_yaw = sin(sc->yaw);
    sc->cp_pit = cos(sc->pitch); sc->sp_pit = sin(sc->pitch);
    sc->cr_rol = cos(sc->roll);  sc->sr_rol = sin(sc->roll);
    sc->cx  = out->width * 0.5;
    sc->cy  = out->height * 0.5;
    sc->fov = eff_fov;
    sc->proj_A = (Z_CLIP_FAR + Z_NEAR) / (Z_CLIP_FAR - Z_NEAR);
    sc->proj_B = -(2.0 * Z_CLIP_FAR * Z_NEAR) / (Z_CLIP_FAR - Z_NEAR);
    /* Effective quality (eco on battery unless quality manually disabled) */
    int eff_q = g_on_battery ? 0 : g_quality;
    sc->active_streams = (eff_q <= 0) ? BALANCED_STREAMS : NUM_STREAMS;
    sc->tear_tick = (uint32_t)(t * 24.0);
    sc->city_tick = (uint32_t)(t * 9.0);

    /* Recycle buildings well BEYOND Z_CITY_FAR (at Z_SPAWN_AHEAD) so they are 100% invisible on spawn
     * and glide smoothly out of the starry aurora mist with ZERO pop-in! */
    if (g_show_city && sc->city_vis > 0.005) {
        for (int i = 0; i < out->bldg_count; i += 2) {
            double max_back = fmax(out->bldgs[i].wz + out->bldgs[i].half_d,
                                   out->bldgs[i + 1].wz + out->bldgs[i + 1].half_d);
            if (max_back < az - 1.6) {
                if (out->next_block_z < az + Z_SPAWN_AHEAD) out->next_block_z = az + Z_SPAWN_AHEAD;
                spawn_city_block(out, out->next_block_z, i);
                out->next_block_z += 1.90 + rand01_r(rng) * 0.72;
            }
        }
        /* Advance distant canyon traffic / data-stream trails */
        for (int tr = 0; tr < NUM_TRAFFIC; tr++) {
            struct traffic_streak *ts = &out->traffic[tr];
            ts->wx += ts->vx * dt;
            ts->wz += ts->vz * dt;
            if (ts->wz < az - 1.0 || ts->wz > az + Z_CITY_FAR + 4.0 || fabs(ts->wx - cam_x) > 16.0) {
                init_traffic_streak(ts, az + 6.0, rng);
            }
        }
        /* Compute camera-space Z for buildings & sort back-to-front */
        for (int i = 0; i < out->bldg_count; i++) {
            struct bldg3d *b = &out->bldgs[i];
            double dx = b->wx - sc->cam_x;
            double dy = (b->y_top + b->y_bottom) * 0.5 - sc->cam_y;
            double dz = b->wz - az;
            double zx = -dx * sc->sy_yaw + dz * sc->cy_yaw;
            b->cam_z = -dy * sc->sp_pit + zx * sc->cp_pit;
        }
        for (int i = 1; i < out->bldg_count; i++) {
            int key = out->bldg_order[i];
            double kz = out->bldgs[key].cam_z;
            int j = i - 1;
            while (j >= 0 && out->bldgs[out->bldg_order[j]].cam_z < kz) {
                out->bldg_order[j + 1] = out->bldg_order[j];
                j--;
            }
            out->bldg_order[j + 1] = key;
        }
    }

    /* Update & recycle procedural volumetric gradient cloud banks + measure camera cloud immersion */
    double immersion = 0.0;
    double tint_acc = 0.0, tint_w = 0.0;
    if (g_show_clouds && sc->cloud_vis > 0.005) {
        for (int b = 0; b < MAX_CLOUD_BANKS; b++) {
            if (out->cloud_banks[b].wz_center < az - 4.8) {
                if (out->next_cloud_z < az + 26.0) out->next_cloud_z = az + 26.0;
                spawn_cloud_bank(out, b, out->next_cloud_z);
                out->next_cloud_z += 12.0 + rand01_r(rng) * 11.0;
            }
        }
        for (int p = 0; p < MAX_CLOUD_PUFFS; p++) {
            struct cloud_puff *cp = &out->cloud_puffs[p];
            cp->wx += cp->drift_x * dt;
            cp->wy += cp->drift_y * dt;

            double dx = cp->wx - sc->cam_x;
            double dy = cp->wy - sc->cam_y;
            double dz = cp->wz - az;
            double x3, y3, z2;
            world_to_cam(sc, dx, dy, dz, &x3, &y3, &z2);
            cp->cam_z = z2;

            /* Smooth atmospheric immersion veil when the camera passes inside a cloud puff! */
            double dist3 = sqrt(dx * dx + dy * dy + dz * dz);
            if (dist3 < cp->radius * 1.35) {
                double u = 1.0 - dist3 / (cp->radius * 1.35);
                double contrib = smoothstep(u) * cp->base_alpha * 1.45 * sc->cloud_vis;
                immersion += contrib;
                tint_acc += cp->tint_mix * contrib;
                tint_w += contrib;
            }
        }
        if (immersion > 0.52) immersion = 0.52;
        sc->cloud_immersion = immersion;
        sc->cloud_tint_mix = (tint_w > 1e-4) ? (tint_acc / tint_w) : 0.5;

        /* Sort cloud puffs back-to-front */
        for (int i = 1; i < MAX_CLOUD_PUFFS; i++) {
            int key = out->cloud_order[i];
            double kz = out->cloud_puffs[key].cam_z;
            int j = i - 1;
            while (j >= 0 && out->cloud_puffs[out->cloud_order[j]].cam_z < kz) {
                out->cloud_order[j + 1] = out->cloud_order[j];
                j--;
            }
            out->cloud_order[j + 1] = key;
        }
    }

    /* Update 3D Matrix rain streams flowing around the camera */
    double rain_speed = 0.85 + 0.25 * sin(t * 0.23);
    for (int i = 0; i < sc->active_streams; i++) {
        struct stream3d *s = &out->streams[i];
        s->z -= rain_speed * dt;
        s->y += s->fall_speed * dt;

        s->mut_timer -= dt;
        if (s->mut_timer <= 0.0) {
            s->mut_timer = 0.04 + rand01_r(rng) * 0.08;
            s->glyphs[0] = rand_int_r(rng, NUM_GLYPHS);
            s->glyphs[rand_int_r(rng, TAIL_LEN)] = rand_int_r(rng, NUM_GLYPHS);
        }
        if (s->z < Z_NEAR) reset_stream(s, Z_FAR - 0.9, Z_FAR + 0.6, rng);
        if (s->y - TAIL_LEN * s->spacing > WORLD_Y + 0.8) s->y = -WORLD_Y - rand01_r(rng) * 0.8;

        double dx = s->x;
        double dy = s->y;
        double dz = s->z;
        double zx = -dx * sc->sy_yaw + dz * sc->cy_yaw;
        s->cam_z = -dy * sc->sp_pit + zx * sc->cp_pit;
    }
    for (int i = 1; i < sc->active_streams; i++) {
        int key = out->order[i];
        double kz = out->streams[key].cam_z;
        int j = i - 1;
        while (j >= 0 && out->streams[out->order[j]].cam_z < kz) {
            out->order[j + 1] = out->order[j];
            j--;
        }
        out->order[j + 1] = key;
    }

    /* Haunted glitch bursts */
    struct glitch_state *gl = &out->glitch;
    if (gl->active_time > 0.0) {
        gl->active_time -= dt;
        gl->shear_timer -= dt;
        if (gl->shear_timer <= 0.0) {
            gl->shear_timer = 0.042;
            if (rand01_r(rng) > 0.55) gl->shear_x = (rand01_r(rng) * 2.0 - 1.0) * 34.0;
        }
    } else {
        gl->timer -= dt;
        if (gl->timer <= 0.0) {
            gl->active_time = 0.09 + rand01_r(rng) * 0.18;
            gl->timer = 2.6 + rand01_r(rng) * 5.6;
            gl->shear_timer = 0.042;
            gl->slice_y = rand01_r(rng) * out->height;
            gl->slice_h = 35.0 + rand01_r(rng) * 140.0;
            gl->shear_x = (rand01_r(rng) * 2.0 - 1.0) * 36.0;
            gl->blackout = (rand01_r(rng) < 0.16);
        }
    }
    sc->glitching = (gl->active_time > 0.0);

    /* Suppress ghost face & whispers while deep inside a Hard Reboot sequence */
    if (rph != REBOOT_IDLE) {
        if (rph >= REBOOT_DIVE) {
            out->face.active = false;
            out->whisper.active = false;
        }
        if (sc->crash_severity > 0.25) {
            sc->glitching = true;
            if (gl->active_time <= 0.0) {
                gl->slice_y = rand01_r(rng) * out->height;
                gl->slice_h = 28.0 + rand01_r(rng) * 140.0;
                gl->shear_x = (rand01_r(rng) * 2.0 - 1.0) * (48.0 * sc->crash_severity);
                gl->blackout = (rand01_r(rng) < 0.22 * sc->crash_severity);
            }
        }
    }

    /* 3D coalescing Matrix face event */
    struct face_event *fe = &out->face;
    if (rph != REBOOT_IDLE) {
        sc->show_face = false;
    } else if (!fe->active) {
        fe->timer -= dt;
        if (fe->timer <= 0.0) {
            bool sub = (fe->last_face_idx != -1) && (rand01_r(rng) < 0.30);
            bool lunge = !sub && (fe->last_face_idx != -1) && (rand01_r(rng) < 0.14);
            start_face_event(out, sub, lunge);
        }
    } else {
        fe->timer += dt;
        const double t_form = fe->subliminal ? 0.08 : (fe->lunge ? 0.85 : 2.4);
        const double t_hold = fe->subliminal ? 0.34 : (fe->lunge ? 2.7 : 7.6);
        const double t_end  = fe->subliminal ? 0.55 : (fe->lunge ? 3.9 : 10.4);

        if (fe->timer >= t_end) {
            fe->active = false;
            fe->timer = fe->subliminal ? (5.5 + rand01_r(rng) * 6.0) : (11.0 + rand01_r(rng) * 9.0);
            if (fe->lunge) {
                gl->active_time = 0.16;
                gl->blackout = true;
                gl->slice_y = rand01_r(rng) * out->height;
                gl->slice_h = 60.0;
                gl->shear_x = 0.0;
                sc->glitching = true;
            }
        } else {
            sc->show_face = true;
            sc->t_form = t_form; sc->t_hold = t_hold; sc->t_end = t_end;
            sc->face_scale = fe->subliminal ? 0.85 : 0.96;
            sc->breathe = 1.0 + 0.03 * sin(fe->timer * 2.4);

            double creep_z = fe->subliminal ? 0.0 : (0.78 * smoothstep(fe->timer / t_hold));
            if (fe->lunge && fe->timer > t_hold - 1.2) {
                creep_z += 1.95 * ((fe->timer - (t_hold - 1.2)) / (t_end - (t_hold - 1.2)));
            }
            sc->form_u = smoothstep(fe->timer / t_form);
            double dissolve_t = fe->timer > t_hold ? (fe->timer - t_hold) / (t_end - t_hold) : 0.0;
            double global_alpha = fe->subliminal
                ? (0.42 * (1.0 - dissolve_t))
                : ((fe->timer < 0.6) ? (fe->timer / 0.6) : (dissolve_t > 0.0 ? (1.0 - smoothstep(dissolve_t)) : 1.0));

            fe->fx_timer -= dt;
            if (fe->fx_timer <= 0.0) {
                fe->fx_timer = 0.042;
                fe->strobe_alpha = (fe->lunge && fe->timer > t_hold - 1.0 && rand01_r(rng) < 0.5)
                                 ? (0.62 + 0.38 * rand01_r(rng)) : 1.0;
                fe->jitter_yaw = (sc->glitching || rand01_r(rng) < 0.035) ? (rand01_r(rng) * 2.0 - 1.0) * 0.09 : 0.0;
                fe->jitter_pit = (sc->glitching || rand01_r(rng) < 0.035) ? (rand01_r(rng) * 2.0 - 1.0) * 0.06 : 0.0;
            }
            sc->face_alpha = global_alpha * fe->strobe_alpha;

            /* Face floats directly ahead in the street canyon */
            sc->fcx = fe->anchor_x;
            sc->fcy = fe->anchor_y;
            sc->fcz = (fe->anchor_z - creep_z) < (Z_NEAR + 0.45) ? (Z_NEAR + 0.45) : (fe->anchor_z - creep_z);

            double look_yaw   = atan2(sc->fcx, sc->fcz) + fe->jitter_yaw;
            double look_pitch = -atan2(sc->fcy, hypot(sc->fcx, sc->fcz)) + fe->jitter_pit;
            sc->c_ly = cos(look_yaw);   sc->s_ly = sin(look_yaw);
            sc->c_lp = cos(look_pitch); sc->s_lp = sin(look_pitch);

            const struct face_def *fd = &MATRIX_FACES[fe->face_idx];
            int n = fd->count < MAX_FACE_PTS ? fd->count : MAX_FACE_PTS;
            for (int i = 0; i < n; i++) {
                struct face_particle *p = &fe->parts[i];
                p->mut_timer -= dt;
                if (p->mut_timer <= 0.0) {
                    p->mut_timer = 0.04 + rand01_r(rng) * 0.09;
                    p->glyph = rand_int_r(rng, NUM_GLYPHS);
                }
            }
        }
    }

    /* Whispers */
    struct whisper_event *wh = &out->whisper;
    if (rph != REBOOT_IDLE) {
        sc->show_whisper = false;
    } else if (!wh->active) {
        wh->timer -= dt;
        if (wh->timer <= 0.0) {
            wh->active = true;
            pick_whisper(wh, rng);
            wh->timer = 0.0;
            wh->duration = 1.6 + rand01_r(rng) * 1.4;
            wh->nx = 0.14 + rand01_r(rng) * 0.56;
            wh->ny = 0.18 + rand01_r(rng) * 0.64;
        }
    } else {
        wh->timer += dt;
        if (wh->timer >= wh->duration) {
            wh->active = false;
            wh->timer = 9.0 + rand01_r(rng) * 11.0;
        } else {
            double u = wh->timer / wh->duration;
            double wa = (u < 0.2 ? u / 0.2 : (u > 0.75 ? (1.0 - u) / 0.25 : 1.0)) * 0.42;
            if (sc->glitching) wa *= 1.5;
            if (wa > 1.0) wa = 1.0;
            sc->show_whisper = true;
            sc->whisper_alpha = wa;
            sc->whisper_x = wh->nx * out->width + (sc->glitching ? gl->shear_x * 0.5 : 0.0);
            sc->whisper_y = wh->ny * out->height;

            wh->corrupt_timer -= dt;
            if (wh->corrupt_timer <= 0.0) {
                wh->corrupt_timer = 0.22;
                char next_buf[96];
                snprintf(next_buf, sizeof(next_buf), "%s", wh->text);
                size_t len = strlen(next_buf);
                if (len > 2 && (sc->glitching || rand01_r(rng) < 0.22)) {
                    size_t pos = (size_t)rand_int_r(rng, (int)len);
                    if (next_buf[pos] != ' ') next_buf[pos] = (char)('0' + rand_int_r(rng, 10));
                }
                if (strcmp(next_buf, wh->rendered) != 0) {
                    snprintf(wh->rendered, sizeof(wh->rendered), "%s", next_buf);
                    wh->dirty_tex = true;
                }
            }
        }
    }

    /* Crimson tide */
    if (gl->tide_time > 0.0) {
        gl->tide_time -= dt;
        double flick = 0.5 + 0.5 * sin(out->elapsed * 43.0);
        sc->tide_alpha = 0.09 + 0.11 * flick;
    } else if (!out->face.active) {
        gl->tide_timer -= dt;
        if (gl->tide_timer <= 0.0) {
            gl->tide_time = 0.6 + rand01_r(rng) * 0.4;
            gl->tide_timer = 45.0 + rand01_r(rng) * 75.0;
            out->whisper.forced = true;
            out->whisper.active = false;
            out->whisper.timer = 0.0;
        }
    }

    /* Heartbeat vignette */
    double bpm = (out->face.active && !out->face.subliminal)
                    ? (out->face.lunge ? 148.0 : 116.0)
                    : (sc->glitching ? 92.0 : 44.0);
    out->heart_phase += dt * bpm / 60.0;
    double hp = fmod(out->heart_phase, 1.0);
    double thump = hp < 0.14 ? (1.0 - hp / 0.14)
                 : (hp > 0.30 && hp < 0.44 ? (1.0 - (hp - 0.30) / 0.14) * 0.55 : 0.0);
    sc->vig_alpha = 0.10 + 0.34 * thump * (out->face.active ? 1.0 : 0.5);
}

/* ============================================================================
 * PARALLEL 3D SPRITE PROJECTION (RUNS ACROSS ALL CPU CORES!)
 * ============================================================================ */

static inline void emit_sprite(struct sprite_inst *buf, size_t *count, size_t cap,
                               int tier, int gidx,
                               double sx, double sy, double px_size, double alpha,
                               double cam_z) {
    /* Smooth sub-pixel fade from px_size=4.4 down to 1.8 -> ZERO distant glyph pop-in! */
    if (px_size <= 1.8 || alpha <= 0.015 || *count >= cap) return;
    double px_fade = (px_size < 4.4) ? smoothstep((px_size - 1.8) / 2.6) : 1.0;
    double eff_a = alpha * px_fade;
    if (eff_a <= 0.015) return;

    struct sprite_inst *sp = &buf[(*count)++];
    sp->sx = (float)sx;
    sp->sy = (float)sy;
    sp->px_size = (float)px_size;
    sp->alpha = (float)eff_a;
    sp->cam_z = (float)cam_z;
    sp->tier = (uint16_t)tier;
    sp->gidx = (uint16_t)gidx;
#ifdef HAVE_EGL_GLES
    int slot = tier * NUM_GLYPHS + gidx;
    int col = slot % ATLAS_COLS;
    int row = slot / ATLAS_COLS;
    sp->u0 = (float)(col * ATLAS_CELL + ATLAS_PAD) / (float)ATLAS_W;
    sp->v0 = (float)(row * ATLAS_CELL + ATLAS_PAD) / (float)ATLAS_H;
#else
    sp->u0 = 0.0f;
    sp->v0 = 0.0f;
#endif
}

/* 30-second true 3D world-space per-glyph reassembly (zero-overhead branch during normal flight).
 * Each architectural glyph precipitates from falling/scattered code and snaps magnetically into
 * its exact 3D building coordinate with a luminous phosphor lock-in flash! */
static inline bool apply_reassemble_3d(const struct frame_scene *sc,
                                       uint32_t hcell, double priority,
                                       double *wx, double *wy, double *wz,
                                       int *tier, int *gidx,
                                       double *alpha, double *sz_mult) {
    if (sc->reassemble_u >= 0.999) return true;

    double rnd0 = (double)(hcell & 0xFFFFu) / 65536.0;
    /* Spread individual glyph start thresholds smoothly across u = 0.02 .. 0.87 (30s total!) */
    double t_spawn = 0.02 + priority * 0.56 + rnd0 * 0.29;
    double w_u = (sc->reassemble_u - t_spawn) / 0.13; /* ~3.9s smooth in-place convergence per glyph */
    if (w_u <= 0.0) return false;
    if (w_u >= 1.0) return true;

    double arr  = smoothstep(w_u);
    double rem  = 1.0 - arr;
    double rem2 = rem * rem;

    /* Deterministic 3D world-space drift vector (drops from above & converges laterally into place) */
    double ox = (((double)((hcell >> 8)  & 0xFFu) / 127.5) - 1.0) * 1.15;
    double oy = -0.80 - ((double)((hcell >> 16) & 0xFFu) / 255.0) * 2.25;
    double oz = (((double)((hcell >> 24) & 0xFFu) / 127.5) - 1.0) * 0.85;
    *wx += ox * rem2;
    *wy += oy * rem2;
    *wz += oz * rem2;

    /* Scale condenses smoothly & opacity builds cleanly with zero popping */
    *sz_mult *= (0.42 + 0.58 * arr);
    *alpha   *= smoothstep(w_u * 1.40);

    /* Rapid Katakana decode shimmer until locking onto final architectural code */
    if (w_u < 0.86) {
        *gidx = (int)(hash32(hcell ^ (sc->reassemble_tick * 2246822519u)) % (uint32_t)NUM_GLYPHS);
    }

    /* Luminous phosphor lock-in gleam right as the glyph snaps into place! */
    if (w_u > 0.62 && w_u < 0.94) {
        *tier = (((hcell >> 4) & 15u) == 0u) ? 4 : 3;
        double gleam = sin(((w_u - 0.62) / 0.32) * 3.14159265);
        *alpha = fmin(1.0, *alpha + 0.28 * gleam);
    }
    return true;
}

/* Pure-Glyph 3D Wall Renderer with 7 Distinct Procedural Architectural Textures!
 * Zero solid polygon blocks — varied glyph packing tightness, scales, directional normal shading,
 * deduplicated single-layer structural corners, & double-skin parallax depth give each skyscraper
 * its own unmistakable architectural material built 100% from Matrix glyphs. */
static void emit_wall_glyphs(struct sprite_inst *buf, size_t *count, size_t cap,
                             const struct frame_scene *sc, int w, int h,
                             const struct bldg3d *b, double elapsed,
                             double x0, double z0, double x1, double z1,
                             double y_top, double y_bot,
                             double nx_out, uint32_t wall_salt,
                             int skin_pass,
                             bool skip_c0, bool skip_c1, bool skip_bot_row) {
    /* Clamp bottom to abyssal dissolve floor (y=5.85) so rows pack cleanly with zero wasted cells! */
    double y_end = (y_bot > 5.85) ? 5.85 : y_bot;
    double wall_w = hypot(x1 - x0, z1 - z0);
    double wall_h = y_end - y_top;
    if (wall_w < 0.2 || wall_h < 0.3) return;

    /* Directional 3D face shading using ONLY glyph intensity: street-facing side walls receive
     * warm canyon key-light (1.0), oncoming front walls sit in deeper contrast (0.72) so every
     * 90-degree vertical skyscraper corner reads unmistakably in 3D without solid polygons! */
    double face_shade = (fabs(nx_out) > 0.5) ? 1.00 : 0.72;

    /* Texture-specific fixed glyph packing density (NEVER jumps discontinuously with distance!) */
    double q_scale = (g_quality <= 0 || g_on_battery) ? 1.28 : 1.0;
    double cell_x = 0.18 * q_scale, cell_y = 0.18 * q_scale, pack_ratio = 1.02;
    int style = b->window_style;

    if (style == 0) {
        /* 0: Ultra-Tight Micro-Weave Glass Curtain (velvety woven dark-code glass + bright floor bands) */
        cell_x = 0.152 * q_scale; cell_y = 0.156 * q_scale; pack_ratio = 1.08;
    } else if (style == 1) {
        /* 1: Ribbed Art-Deco / Fluted Neon Columns (tight vertical interlocking pillars + open flutes) */
        cell_x = 0.225 * q_scale; cell_y = 0.142 * q_scale; pack_ratio = 1.10;
    } else if (style == 2) {
        /* 2: Horizontal Ribbon Corporate Slab (tight shoulder-to-shoulder illuminated ticker-tape floors) */
        cell_x = 0.148 * q_scale; cell_y = 0.180 * q_scale; pack_ratio = 1.08;
    } else if (style == 3) {
        /* 3: Cyber-Diagrid Exoskeleton (bold 45-degree X-braced neon diamonds over recessed micro-mesh) */
        cell_x = 0.178 * q_scale; cell_y = 0.178 * q_scale; pack_ratio = 1.04;
    } else if (style == 4) {
        /* 4: Monumental Brutalist Waffle Monolith (oversized heavy code blocks + coffered beams) */
        cell_x = 0.265 * q_scale; cell_y = 0.255 * q_scale; pack_ratio = 1.12;
    } else if (style == 5) {
        /* 5: Living Data-Waterfall LED Facade (tight uniform matrix wall with cascading bright waves) */
        cell_x = 0.165 * q_scale; cell_y = 0.160 * q_scale; pack_ratio = 1.06;
    } else {
        /* 6: Double-Skin 3D Holo-Cage (skin_pass 0 = tight dark recessed core; 1 = bold outer cage!) */
        if (skin_pass == 0) {
            cell_x = 0.160 * q_scale; cell_y = 0.164 * q_scale; pack_ratio = 1.06;
        } else {
            cell_x = 0.305 * q_scale; cell_y = 0.290 * q_scale; pack_ratio = 1.06;
        }
    }

    int cols = (int)floor(wall_w / cell_x) + 1;
    int rows = (int)floor(wall_h / cell_y) + 1;
    if (cols < 3) cols = 3;
    if (cols > 22) cols = 22;
    if (rows < 4) rows = 4;
    if (rows > 54) rows = 54;

    /* Lock glyph world-size directly to ACTUAL grid step so packing tightness is always exact! */
    double step_x = wall_w / (double)(cols - 1);
    double step_y = wall_h / (double)(rows - 1);
    double base_sz = fmin(step_x, step_y) * pack_ratio;

    int c_start = skip_c0 ? 1 : 0;
    int c_end   = skip_c1 ? (cols - 1) : cols;
    int r_end   = skip_bot_row ? (rows - 1) : rows;

    for (int c = c_start; c < c_end; c++) {
        double u = (double)c / (double)(cols - 1);
        bool is_edge = (c == 0 || c == cols - 1);
        double gx = x0 + (x1 - x0) * u;
        double gz = z0 + (z1 - z0) * u;
        double col_phase = (double)(hash32(b->seed ^ (uint32_t)(c * 4099)) & 255u) * 0.0245;

        for (int r = 0; r < r_end; r++) {
            double v = (double)r / (double)(rows - 1);
            bool is_roof = (r == 0);
            double gy = y_top + wall_h * v;

            /* Smooth deep abyssal canyon fog dissolving building bottoms cleanly */
            double bot_fade = 1.0 - smoothstep((gy - 2.3) / 3.5);
            if (bot_fade <= 0.025) break; /* gy only increases downward -> skip rest of column! */

            uint32_t hcell = hash32(b->seed ^ wall_salt ^ (uint32_t)(c * 977 + r * 31337));
            int tier = 1;
            double a = 0.55;
            double sz_mult = 1.0;
            double shade = face_shade;

            if (is_roof && !(style == 6 && skin_pass == 0)) {
                /* Crisp single-layer glowing rooftop cornice (never oversized into adjacent cells) */
                tier = ((hcell & 7u) < 6u) ? 3 : 2;
                a = 0.94;
                sz_mult = 1.00;
                shade = 1.0;
            } else if (is_edge && !(style == 6 && skin_pass == 0)) {
                /* Single authoritative vertical corner rib defining the 3D skyscraper edge cleanly */
                tier = ((hcell & 7u) < 3u) ? 3 : 2;
                a = 0.90;
                sz_mult = 1.00;
                shade = 0.96;
            } else if (style == 0) {
                /* Micro-weave glass: dense interlocking shadow/deep fabric + glowing floor seams & lit offices */
                bool floor_band = ((r % 5) == 0);
                if (floor_band) {
                    tier = ((hcell & 7u) < 3u) ? 3 : 2;
                    a = 0.86;
                    sz_mult = 1.02;
                } else {
                    uint32_t office = hash32(b->seed ^ wall_salt ^ (uint32_t)((c / 2) * 313 + (r / 5) * 709));
                    if ((office & 15u) < 3u) {
                        tier = 2; a = 0.72; sz_mult = 0.98; /* Warm glowing lit office bay */
                    } else {
                        tier = ((hcell & 3u) == 0u) ? 1 : 0;
                        a = (tier == 0) ? 0.68 : 0.46;
                        sz_mult = 1.00;
                    }
                }
            } else if (style == 1) {
                /* Fluted Neo-Gothic columns: hyper-dense glowing vertical ribs vs deep dark air flutes */
                bool is_rib = ((c % 2) == 0);
                if (is_rib) {
                    bool cap_ring = ((r % 9) == 0);
                    tier = (cap_ring || (hcell & 7u) == 0u) ? 3 : 2;
                    a = cap_ring ? 0.92 : 0.82;
                    sz_mult = 1.04;
                } else {
                    if ((r % 3) != 0) continue;
                    tier = 0;
                    a = 0.44;
                    sz_mult = 0.76;
                }
            } else if (style == 2) {
                /* Horizontal ribbon corporate slab: tight continuous 2-row glowing floors + crisp dark gaps */
                int band = r % 5;
                if (band == 0 || band == 1) {
                    tier = (band == 0 && (hcell & 7u) < 3u) ? 3 : 2;
                    a = (band == 0) ? 0.88 : 0.66;
                    sz_mult = 1.02;
                } else if (band == 3 && ((c % 4) == 2)) {
                    tier = 0; a = 0.48; sz_mult = 0.80; /* Recessed structural column mullion */
                } else {
                    continue;
                }
            } else if (style == 3) {
                /* Cyber-Diagrid Exoskeleton: crisp 45-degree X-braced neon diamond truss over dark fine mesh */
                bool on_diag = (((c + r) % 6) == 0) || (((c - r + 120) % 6) == 0);
                bool node    = (((c + r) % 6) == 0) && (((c - r + 120) % 6) == 0);
                if (on_diag) {
                    tier = node ? 3 : 2;
                    a = node ? 0.96 : 0.88;
                    sz_mult = node ? 1.14 : 1.06;
                } else {
                    if ((hcell & 7u) == 0u) continue;
                    tier = ((hcell & 7u) == 1u) ? 1 : 0;
                    a = 0.46;
                    sz_mult = 0.76;
                }
            } else if (style == 4) {
                /* Monumental Brutalist Waffle Monolith: heavy dense 2x2 shadow concrete coffers + glowing beams */
                bool h_beam = ((r % 3) == 0);
                bool v_beam = ((c % 3) == 0) || (c == cols / 2);
                if (h_beam || v_beam) {
                    tier = (h_beam && v_beam) ? 3 : 2;
                    a = (h_beam && v_beam) ? 0.92 : 0.80;
                    sz_mult = 1.00;
                } else {
                    tier = ((hcell & 3u) == 0u) ? 1 : 0;
                    a = 0.66;
                    sz_mult = 1.02;
                }
            } else if (style == 5) {
                /* Living Data-Waterfall LED Facade: scrolling glowing wave crest down dense Matrix columns */
                double wave = 0.5 + 0.5 * sin((double)r * 0.42 - elapsed * 2.5 + col_phase);
                if (wave > 0.84) {
                    tier = 3; a = 0.94; sz_mult = 1.04;
                } else if (wave > 0.48) {
                    tier = 2; a = 0.72; sz_mult = 1.00;
                } else if (wave > 0.22) {
                    tier = 1; a = 0.48; sz_mult = 0.94;
                } else {
                    tier = 0; a = 0.46; sz_mult = 0.92;
                }
            } else {
                /* 6: Double-Skin 3D Holo-Cage */
                if (skin_pass == 0) {
                    tier = ((hcell & 3u) == 0u) ? 1 : 0;
                    a = 0.62;
                    sz_mult = 1.00;
                } else {
                    bool cage = is_edge || is_roof || ((r % 3) == 0) || ((c % 2) == 0);
                    if (!cage) continue;
                    tier = (is_edge || is_roof) ? 3 : 2;
                    a = 0.88;
                    sz_mult = 1.02;
                }
            }

            uint32_t g_hash = ((hcell & 31u) == 0u)
                            ? hash32(hcell ^ (sc->city_tick * 2246822519u))
                            : hcell;
            int gidx = (int)(g_hash % (uint32_t)NUM_GLYPHS);
            double wx_f = gx, wy_f = gy, wz_f = gz;
            double eff_a = a * shade * bot_fade;
            double eff_sz = sz_mult;
            if (sc->reassemble_u < 0.999) {
                /* Corner vertical ribs materialize first, then walls build upward bottom-to-top, then cornices! */
                double prio = is_edge ? (0.04 + (1.0 - v) * 0.28)
                            : (is_roof ? 0.64 : (0.14 + (1.0 - v) * 0.56));
                if (!apply_reassemble_3d(sc, hcell, prio, &wx_f, &wy_f, &wz_f,
                                         &tier, &gidx, &eff_a, &eff_sz)) {
                    continue;
                }
            }

            double x3, y3, z2;
            world_to_cam(sc, wx_f - sc->cam_x, wy_f - sc->cam_y, wz_f - sc->cam_dist, &x3, &y3, &z2);
            if (z2 < Z_NEAR + 0.05 || z2 >= Z_CITY_FAR) continue;

            double inv_z = 1.0 / z2;
            double sx = sc->cx + x3 * sc->fov * inv_z;
            double sy = sc->cy + y3 * sc->fov * inv_z;
            double px_size = base_sz * eff_sz * sc->fov * inv_z;
            if (sx < -px_size || sx > w + px_size || sy < -px_size || sy > h + px_size) continue;

            /* Smooth, continuous far-distance fade from Z_CITY_FAR (0.000) -> 14.0 (1.000) = ZERO pop-in! */
            double fog = 1.0 - smoothstep((z2 - 14.0) / (Z_CITY_FAR - 14.0));
            if (fog <= 0.015) continue;

            if (sc->tide_alpha > 0.05 && (is_edge || is_roof) && ((hcell & 3u) == 0u)) {
                tier = 4;
            }

            emit_sprite(buf, count, cap, tier, gidx, sx, sy, px_size, eff_a * fog, z2);
        }
    }
}

/* Pure-Glyph 3D Rooftop Back-Edge + Cross-Brace — strictly skips edges already owned by visible
 * front/left/right walls so NO two glyphs ever stack/clip at rooftop corners or cornices! */
static void emit_roof_glyphs(struct sprite_inst *buf, size_t *count, size_t cap,
                             const struct frame_scene *sc, int w, int h,
                             const struct bldg3d *b,
                             double xl, double xr, double zf, double zb, double y_top,
                             bool front_vis, bool left_vis, bool right_vis,
                             uint32_t salt) {
    if (sc->cam_y > y_top + 0.9) return; /* Roof not visible from below */
    int nx = (int)floor((xr - xl) / 0.22);
    int nz = (int)floor((zb - zf) / 0.22);
    if (nx < 4) nx = 4;
    if (nx > 12) nx = 12;
    if (nz < 4) nz = 4;
    if (nz > 12) nz = 12;
    double step_sz = 0.20;
    for (int ix = 0; ix <= nx; ix++) {
        if (left_vis && ix == 0) continue;
        if (right_vis && ix == nx) continue;
        double ux = (double)ix / (double)nx;
        double gx = xl + (xr - xl) * ux;
        for (int iz = 0; iz <= nz; iz++) {
            if (front_vis && iz == 0) continue;
            bool perim = (ix == 0 || ix == nx || iz == 0 || iz == nz);
            bool cross = (ix == nx / 2 || iz == nz / 2);
            if (!perim && !cross) continue;
            double uz = (double)iz / (double)nz;
            double gz = zf + (zb - zf) * uz;
            uint32_t hr = hash32(b->seed ^ salt ^ (uint32_t)(ix * 71 + iz * 193));
            int gidx = (int)(hr % (uint32_t)NUM_GLYPHS);
            int rtier = perim ? 3 : 1;
            double ra = perim ? 0.86 : 0.45;
            double rsz = perim ? step_sz : step_sz * 0.82;
            double rwx = gx, rwy = y_top, rwz = gz;
            if (sc->reassemble_u < 0.999) {
                double sm = 1.0;
                if (!apply_reassemble_3d(sc, hr, 0.72, &rwx, &rwy, &rwz, &rtier, &gidx, &ra, &sm)) continue;
                rsz *= sm;
            }
            double x3, y3, z2;
            world_to_cam(sc, rwx - sc->cam_x, rwy - sc->cam_y, rwz - sc->cam_dist, &x3, &y3, &z2);
            if (z2 < Z_NEAR + 0.05 || z2 >= Z_CITY_FAR) continue;
            double inv_z = 1.0 / z2;
            double sx = sc->cx + x3 * sc->fov * inv_z;
            double sy = sc->cy + y3 * sc->fov * inv_z;
            double px = rsz * sc->fov * inv_z;
            if (sx < -px || sx > w + px || sy < -px || sy > h + px) continue;
            double fog = 1.0 - smoothstep((z2 - 14.0) / (Z_CITY_FAR - 14.0));
            if (fog <= 0.015) continue;
            emit_sprite(buf, count, cap, rtier, gidx, sx, sy, px, ra * fog, z2);
        }
    }
}

/* Emit one rectangular pure-glyph building tier with exact single-ownership corner & roof deduplication */
static void emit_tier_glyphs(struct sprite_inst *buf, size_t *count, size_t cap,
                             const struct frame_scene *sc, int w, int h,
                             const struct bldg3d *b, double elapsed,
                             double xl, double xr, double zf, double zb,
                             double y_top, double y_bot,
                             int skin_pass, bool skip_bot_row, bool draw_roof,
                             uint32_t salt_base) {
    bool front_vis = (sc->cam_dist < zf);
    bool left_vis  = (sc->cam_x < xl);
    bool right_vis = (!left_vis && sc->cam_x > xr);

    /* Front wall owns both front vertical corners (c=0 and c=cols-1).
     * Visible side walls strictly skip their shared front corner column -> ZERO corner double-stacking! */
    if (front_vis) {
        emit_wall_glyphs(buf, count, cap, sc, w, h, b, elapsed,
                         xl, zf, xr, zf, y_top, y_bot, 0.0,
                         salt_base ^ 0x11111111u, skin_pass,
                         false, false, skip_bot_row);
    }
    if (left_vis) {
        emit_wall_glyphs(buf, count, cap, sc, w, h, b, elapsed,
                         xl, zb, xl, zf, y_top, y_bot, -1.0,
                         salt_base ^ 0x22222222u, skin_pass,
                         false, front_vis, skip_bot_row);
    } else if (right_vis) {
        emit_wall_glyphs(buf, count, cap, sc, w, h, b, elapsed,
                         xr, zf, xr, zb, y_top, y_bot, 1.0,
                         salt_base ^ 0x33333333u, skin_pass,
                         front_vis, false, skip_bot_row);
    }
    if (draw_roof) {
        emit_roof_glyphs(buf, count, cap, sc, w, h, b, xl, xr, zf, zb, y_top,
                         front_vis, left_vis, right_vis, salt_base ^ 0xAAAA1111u);
    }
}

static void emit_building_all_glyphs(struct sprite_inst *buf, size_t *count, size_t cap,
                                     const struct frame_scene *sc, int w, int h,
                                     const struct bldg3d *b, double elapsed) {
    /* Fast 3D frustum cull with generous margin beyond Z_CITY_FAR -> zero pop-in & faster cores! */
    bool diving = (sc->reboot_phase == REBOOT_DIVE);
    double min_cam_z = diving ? -14.0 : (-b->half_d - 1.2);
    if (b->cam_z < min_cam_z || b->cam_z > Z_CITY_FAR + b->half_d + 4.0) return;
    if (!diving) {
        double cx_b, cy_b, cz_b;
        world_to_cam(sc, b->wx - sc->cam_x, 0.0, b->wz - sc->cam_dist, &cx_b, &cy_b, &cz_b);
        double bound_r = b->half_w + b->half_d + 1.5;
        if (cz_b > 1.0 && fabs(cx_b) > cz_b * 1.38 + bound_r) return;
    }

    double xl = b->wx - b->half_w, xr = b->wx + b->half_w;
    double zf = b->wz - b->half_d, zb = b->wz + b->half_d;

    /* Style 6 recessed inner core sits on a genuinely inset 3D box so its corners never clip the outer cage */
    if (b->window_style == 6) {
        double ins = fmin(0.24, fmin(b->half_w, b->half_d) * 0.35);
        emit_tier_glyphs(buf, count, cap, sc, w, h, b, elapsed,
                         xl + ins, xr - ins, zf + ins, zb - ins,
                         b->y_top + 0.16, b->y_bottom,
                         0, false, false, 0x00000000u);
    }
    emit_tier_glyphs(buf, count, cap, sc, w, h, b, elapsed,
                     xl, xr, zf, zb, b->y_top, b->y_bottom,
                     1, false, true, 0xA5A5A5A5u);

    /* Upper setback tier walls (tier 1 & optional tier 2 penthouse crown) */
    if (b->has_setback) {
        double sxl = b->wx - b->sb_hw, sxr = b->wx + b->sb_hw;
        double szf = b->wz - b->sb_hd, szb = b->wz + b->sb_hd;
        emit_tier_glyphs(buf, count, cap, sc, w, h, b, elapsed,
                         sxl, sxr, szf, szb, b->sb_top, b->y_top,
                         1, true, true, 0x44444444u);

        if (b->has_setback2) {
            double s2xl = b->wx - b->sb2_hw, s2xr = b->wx + b->sb2_hw;
            double s2zf = b->wz - b->sb2_hd, s2zb = b->wz + b->sb2_hd;
            emit_tier_glyphs(buf, count, cap, sc, w, h, b, elapsed,
                             s2xl, s2xr, s2zf, s2zb, b->sb2_top, b->sb_top,
                             1, true, true, 0x77777777u);
        }
    }

    /* Vertical floating glowing holographic Matrix signage projecting clearly off street corner */
    if (b->has_holo_sign) {
        double sx_w = b->wx + (double)b->holo_side * (b->half_w + 0.36);
        double sz_w = b->wz - b->half_d + 0.12;
        int n_sign = 8;
        for (int k = 0; k < n_sign; k++) {
            double gy = b->holo_y0 + (b->holo_y1 - b->holo_y0) * ((double)k / (double)(n_sign - 1));
            uint32_t hh = hash32(b->seed ^ (uint32_t)(k * 353 + 0x519Au));
            int gidx = (int)(hash32(b->seed ^ (uint32_t)(k * 353 + (sc->city_tick >> 1))) % (uint32_t)NUM_GLYPHS);
            int htier = b->holo_tier;
            double pulse = 0.72 + 0.28 * sin(elapsed * 3.2 + k * 0.45 + b->beacon_phase);
            double ha = 0.94 * pulse;
            double hsz = 0.25;
            double hwx = sx_w, hwy = gy, hwz = sz_w;
            if (sc->reassemble_u < 0.999) {
                double sm = 1.0;
                if (!apply_reassemble_3d(sc, hh, 0.78, &hwx, &hwy, &hwz, &htier, &gidx, &ha, &sm)) continue;
                hsz *= sm;
            }
            double x3, y3, z2;
            world_to_cam(sc, hwx - sc->cam_x, hwy - sc->cam_y, hwz - sc->cam_dist, &x3, &y3, &z2);
            if (z2 < Z_NEAR + 0.05 || z2 >= Z_CITY_FAR) continue;
            double inv_z = 1.0 / z2;
            double sx = sc->cx + x3 * sc->fov * inv_z;
            double sy = sc->cy + y3 * sc->fov * inv_z;
            double px = hsz * sc->fov * inv_z;
            double fog = 1.0 - smoothstep((z2 - 14.0) / (Z_CITY_FAR - 14.0));
            emit_sprite(buf, count, cap, htier, gidx, sx, sy, px, ha * fog, z2);
        }
    }

    /* Pure-glyph multi-level skybridges (inset 1 step from walls so ends never clip corner glyphs!) */
    if (b->has_skybridge) {
        double bx0 = b->wx + b->half_w;
        double bx1 = b->bridge_x2;
        int steps = 14;
        double pulse_u = fmod(elapsed * 0.65 + b->beacon_phase * 0.15, 1.0);
        for (int k = 1; k < steps; k++) {
            double u = (double)k / (double)steps;
            double gx = bx0 + (bx1 - bx0) * u;
            double dist_p = fabs(u - pulse_u);
            bool is_pulse = (dist_p < 0.09);
            uint32_t bh = hash32(b->seed ^ (uint32_t)(k * 131 + 0xB81Du));
            int gidx = (int)(hash32(b->seed ^ (uint32_t)(k * 131 + sc->city_tick)) % (uint32_t)NUM_GLYPHS);
            int btier = is_pulse ? 4 : ((k & 1) ? 3 : 2);
            double ba = is_pulse ? 0.98 : 0.84;
            double bsz = is_pulse ? 0.28 : 0.21;
            double bwx = gx, bwy = b->bridge_y, bwz = b->wz;
            if (sc->reassemble_u < 0.999) {
                double sm = 1.0;
                if (!apply_reassemble_3d(sc, bh, 0.74, &bwx, &bwy, &bwz, &btier, &gidx, &ba, &sm)) continue;
                bsz *= sm;
            }
            double x3, y3, z2;
            world_to_cam(sc, bwx - sc->cam_x, bwy - sc->cam_y, bwz - sc->cam_dist, &x3, &y3, &z2);
            if (z2 < Z_NEAR + 0.05 || z2 >= Z_CITY_FAR) continue;
            double inv_z = 1.0 / z2;
            double sx = sc->cx + x3 * sc->fov * inv_z;
            double sy = sc->cy + y3 * sc->fov * inv_z;
            double px = bsz * sc->fov * inv_z;
            double fog = 1.0 - smoothstep((z2 - 14.0) / (Z_CITY_FAR - 14.0));
            emit_sprite(buf, count, cap, btier, gidx, sx, sy, px, ba * fog, z2);
        }
    }

    /* Rooftop single or twin needle spires & pulsing aviation beacons */
    if (b->has_spire) {
        double crown_y = b->has_setback2 ? b->sb2_top : (b->has_setback ? b->sb_top : b->y_top);
        int n_spires = b->twin_spires ? 2 : 1;
        double sp_off = b->twin_spires ? (b->has_setback ? b->sb_hw * 0.45 : b->half_w * 0.45) : 0.0;
        for (int s = 0; s < n_spires; s++) {
            double sp_x = b->wx + ((n_spires == 2) ? (s == 0 ? -sp_off : sp_off) : 0.0);
            double sp_h = b->spire_h * (s == 0 ? 1.0 : 0.80);
            int sp_n = 6;
            for (int k = 1; k <= sp_n; k++) {
                double gy = crown_y - sp_h * ((double)k / (double)sp_n);
                bool tip = (k == sp_n);
                uint32_t sh = hash32(b->seed ^ (uint32_t)(k * 991 + s * 73));
                int gidx = (int)(sh % (uint32_t)NUM_GLYPHS);
                int stier = tip ? b->beacon_tier : 2;
                double a = tip ? (0.35 + 0.65 * (0.5 + 0.5 * sin(elapsed * 2.6 + b->beacon_phase + s * 1.5))) : 0.68;
                double ssz = tip ? 0.34 : 0.19;
                double swx = sp_x, swy = gy, swz = b->wz;
                if (sc->reassemble_u < 0.999) {
                    double sm = 1.0;
                    if (!apply_reassemble_3d(sc, sh, 0.86, &swx, &swy, &swz, &stier, &gidx, &a, &sm)) continue;
                    ssz *= sm;
                }
                double x3, y3, z2;
                world_to_cam(sc, swx - sc->cam_x, swy - sc->cam_y, swz - sc->cam_dist, &x3, &y3, &z2);
                if (z2 < Z_NEAR + 0.05 || z2 >= Z_CITY_FAR) continue;
                double inv_z = 1.0 / z2;
                double sx = sc->cx + x3 * sc->fov * inv_z;
                double sy = sc->cy + y3 * sc->fov * inv_z;
                double px = ssz * sc->fov * inv_z;
                double fog = 1.0 - smoothstep((z2 - 14.0) / (Z_CITY_FAR - 14.0));
                emit_sprite(buf, count, cap, stier, gidx, sx, sy, px, a * fog, z2);
            }
        }
    }
}

/* Worker task 1: project a slice of pure-glyph 3D city buildings + traffic + rain + face on one CPU core */
static void run_project_worker(struct output_state *out, int tid, int n_workers) {
    struct sprite_inst *buf = g_pool.worker_sprites[tid];
    size_t count = 0;
    const size_t cap = MAX_WORKER_SPRITES;
    const struct frame_scene *sc = &out->scene;
    int w = out->width, h = out->height;

    /* 1. Project this core's slice of pure-glyph 3D city buildings */
    size_t city_start = count;
    if (g_show_city && sc->city_vis > 0.005) {
        int b_start = (out->bldg_count * tid) / n_workers;
        int b_end   = (out->bldg_count * (tid + 1)) / n_workers;
        for (int idx = b_start; idx < b_end; idx++) {
            emit_building_all_glyphs(buf, &count, cap, sc, w, h,
                                     &out->bldgs[out->bldg_order[idx]], out->elapsed);
        }
        /* Glowing aerial & canyon traffic code-trails */
        double traffic_vis = (sc->reassemble_u < 0.999)
                           ? smoothstep((sc->reassemble_u - 0.52) / 0.38)
                           : 1.0;
        int t_start = (NUM_TRAFFIC * tid) / n_workers;
        int t_end   = (NUM_TRAFFIC * (tid + 1)) / n_workers;
        for (int ti = t_start; ti < t_end && traffic_vis > 0.01; ti++) {
            const struct traffic_streak *tr = &out->traffic[ti];
            double spd = hypot(tr->vx, tr->vz);
            double dx_dir = (spd > 1e-4) ? (tr->vx / spd) : 1.0;
            double dz_dir = (spd > 1e-4) ? (tr->vz / spd) : 0.0;
            for (int k = 0; k < tr->len; k++) {
                double wx = tr->wx - dx_dir * (k * 0.24);
                double wz = tr->wz - dz_dir * (k * 0.24);
                double x3, y3, z2;
                world_to_cam(sc, wx - sc->cam_x, tr->wy - sc->cam_y, wz - sc->cam_dist, &x3, &y3, &z2);
                if (z2 < Z_NEAR + 0.1 || z2 >= Z_CITY_FAR) continue;
                double inv_z = 1.0 / z2;
                double sx = sc->cx + x3 * sc->fov * inv_z;
                double sy = sc->cy + y3 * sc->fov * inv_z;
                double px = ((k == 0) ? 0.20 : 0.14) * sc->fov * inv_z;
                if (sx < -px || sx > w + px || sy < -px || sy > h + px) continue;
                double fog = 1.0 - smoothstep((z2 - 14.0) / (Z_CITY_FAR - 14.0));
                double fade = 1.0 - (double)k / (double)tr->len;
                int gidx = (int)(hash32(tr->seed ^ (uint32_t)(k * 97 + sc->city_tick)) % (uint32_t)NUM_GLYPHS);
                emit_sprite(buf, &count, cap, (k == 0) ? tr->tier : 2, gidx,
                            sx, sy, px, fade * 0.90 * fog * traffic_vis, z2);
            }
        }
        if (sc->city_vis < 0.999) {
            float cv = (float)sc->city_vis;
            for (size_t i = city_start; i < count; i++) buf[i].alpha *= cv;
        }
    }

    /* 1b. Pure-Glyph 3D Spiraling Matrix Wormhole Tunnel + Hyperspace Warp Streaks (parallel across cores!) */
    if (sc->wormhole_alpha > 0.005) {
        const int WH_RINGS = 34;
        const int WH_SPOKES = 26;
        const double RING_STEP = 0.72;
        const double TUNNEL_LEN = WH_RINGS * RING_STEP;
        double scroll_mod = fmod(sc->wormhole_scroll, RING_STEP);
        double z_base_off = (1.0 - sc->wormhole_approach) * 13.5;
        double wh_a = sc->wormhole_alpha;
        double spin = sc->wormhole_spin;
        uint32_t tick_fast = (uint32_t)(out->elapsed * 22.0);
        uint32_t epoch_salt = (uint32_t)(g_reboot.epoch * 2654435761u);

        int r_start = (WH_RINGS * tid) / n_workers;
        int r_end   = (WH_RINGS * (tid + 1)) / n_workers;
        for (int r = r_start; r < r_end; r++) {
            double z_local = (double)r * RING_STEP - scroll_mod;
            if (z_local < 0.08) z_local += TUNNEL_LEN;
            double z2 = z_local + z_base_off + Z_NEAR;
            if (z2 < Z_NEAR + 0.04 || z2 > 28.0) continue;

            double inv_z = 1.0 / z2;
            /* Organic breathing & snaking spacetime tunnel centerline */
            double bend_x = sc->wormhole_bend_x * z_local * 0.42
                          + sin(z_local * 0.34 - sc->wormhole_scroll * 0.32) * (z_local * 0.055);
            double bend_y = sc->wormhole_bend_y * z_local * 0.42
                          + cos(z_local * 0.29 - sc->wormhole_scroll * 0.27) * (z_local * 0.050);

            /* Funnel widens slightly at the entry mouth during dive, narrows smoothly into singularity */
            double funnel = 1.0 + (1.0 - sc->wormhole_approach) * 0.45 * exp(-z_local * 0.25);
            double rad = (1.72 + 0.28 * sin(z_local * 0.52 - sc->wormhole_scroll * 0.45)) * funnel;
            double depth_fade = (1.0 - smoothstep((z2 - 14.0) / 14.0)) * smoothstep((z2 - Z_NEAR) / 0.55);
            if (depth_fade <= 0.01) continue;

            /* Unique ring index that scrolls smoothly with each ring so glyph patterns travel WITH the ring! */
            int64_t ring_id = (int64_t)floor((sc->wormhole_scroll + z_local) / RING_STEP);
            uint32_t rhash = hash32((uint32_t)ring_id ^ epoch_salt);
            bool shock_ring = ((rhash % 9u) == 0u);

            for (int s = 0; s < WH_SPOKES; s++) {
                double ang = ((double)s / (double)WH_SPOKES) * 6.28318530718
                           + z_local * 0.34 * g_reboot.spin_dir
                           + spin * 0.85;
                double lx = bend_x + cos(ang) * rad;
                double ly = bend_y + sin(ang) * rad;

                /* Apply subtle camera roll so the whole vortex spirals smoothly */
                double sx = sc->cx + lx * sc->fov * inv_z;
                double sy = sc->cy + sc->wormhole_screen_y_off * h + ly * sc->fov * inv_z;
                double px_sz = (shock_ring ? 0.24 : 0.19) * sc->fov * inv_z;
                if (px_sz < 4.0) continue;
                if (sx < -px_sz || sx > w + px_sz || sy < -px_sz || sy > h + px_sz) continue;

                uint32_t gh = hash32(rhash ^ (uint32_t)(s * 2246822519u) ^ ((tick_fast >> 1) * 3266489917u));
                int gidx = (int)(gh % (uint32_t)NUM_GLYPHS);
                /* Inner pulsing spiral arms glow in tier 3, occasional glitch arcs in tier 4 */
                double arm = 0.5 + 0.5 * sin(ang * 3.0 - z_local * 0.55);
                int tier;
                if (shock_ring && (gh % 5u) == 0u) tier = 4;
                else if (arm > 0.84 || shock_ring) tier = 3;
                else if (arm > 0.45)               tier = 2;
                else                               tier = 1;

                double a = (0.48 + 0.48 * arm) * depth_fade * wh_a;
                if (px_sz > 58.0) a *= 1.0 - smoothstep((px_sz - 58.0) / 42.0);
                if (a <= 0.02) continue;

                /* Speed-stretched trailing motion echo on near bright vortex glyphs! */
                if (px_sz > 18.0 && tier >= 2) {
                    double vx = (sx - sc->cx) * 0.045;
                    double vy = (sy - sc->cy) * 0.045;
                    emit_sprite(buf, &count, cap, 0, gidx, sx - vx, sy - vy, px_sz * 0.88, a * 0.45, z2 + 0.05);
                }
                emit_sprite(buf, &count, cap, tier, gidx, sx, sy, px_sz, a, z2);
            }
        }

        /* Blistering longitudinal hyperspace code-comets streaking straight past the camera */
        const int WH_STREAKS = 20;
        int st_start = (WH_STREAKS * tid) / n_workers;
        int st_end   = (WH_STREAKS * (tid + 1)) / n_workers;
        for (int st = st_start; st < st_end; st++) {
            uint32_t sh = hash32((uint32_t)(st * 7919 + 1337) ^ epoch_salt);
            double base_ang = ((double)(sh & 0xFFFFu) / 65536.0) * 6.28318530718;
            double speed_mul = 1.45 + ((double)((sh >> 16) & 0xFFu) / 255.0) * 0.95;
            double z_head = 18.0 - fmod(sc->wormhole_scroll * speed_mul + (double)(sh % 180u) * 0.1, 18.0);
            double rad_s = 0.85 + ((double)((sh >> 8) & 0xFFu) / 255.0) * 0.72;
            int tail_n = 7;
            for (int k = 0; k < tail_n; k++) {
                double z_loc = z_head + (double)k * 0.36;
                double z2 = z_loc + z_base_off + Z_NEAR;
                if (z2 < Z_NEAR + 0.06 || z2 > 22.0) continue;
                double inv_z = 1.0 / z2;
                double ang = base_ang + z_loc * 0.22 * g_reboot.spin_dir + spin * 0.85;
                double bend_x = sc->wormhole_bend_x * z_loc * 0.42;
                double bend_y = sc->wormhole_bend_y * z_loc * 0.42;
                double sx = sc->cx + (bend_x + cos(ang) * rad_s) * sc->fov * inv_z;
                double sy = sc->cy + sc->wormhole_screen_y_off * h + (bend_y + sin(ang) * rad_s) * sc->fov * inv_z;
                double px_sz = ((k == 0) ? 0.24 : 0.16) * sc->fov * inv_z;
                if (sx < -px_sz || sx > w + px_sz || sy < -px_sz || sy > h + px_sz) continue;
                double fade = (1.0 - (double)k / (double)tail_n) * smoothstep((z2 - Z_NEAR) / 0.45)
                            * (1.0 - smoothstep((z2 - 12.0) / 10.0));
                int gidx = (int)(hash32(sh ^ (uint32_t)(k * 193 + tick_fast)) % (uint32_t)NUM_GLYPHS);
                int tier = (k == 0) ? (((sh & 3u) == 0u) ? 4 : 3) : 2;
                emit_sprite(buf, &count, cap, tier, gidx, sx, sy, px_sz, fade * 0.96 * wh_a, z2);
            }
        }
    }

    /* 2. Project this core's slice of 3D Matrix rain streams (sorted back-to-front!) */
    if (sc->rain_vis > 0.005) {
    int s_start = (sc->active_streams * tid) / n_workers;
    int s_end   = (sc->active_streams * (tid + 1)) / n_workers;
    double ext_min_px = (g_quality <= 0) ? 24.0 : 16.0;

    for (int idx = s_start; idx < s_end; idx++) {
        const struct stream3d *s = &out->streams[out->order[idx]];
        if (s->cam_z < Z_NEAR || s->cam_z > Z_FAR + 1.0) continue;

        double depth_norm = 1.0 - (s->cam_z - Z_NEAR) / (Z_FAR - Z_NEAR);
        if (depth_norm < 0.0) depth_norm = 0.0;
        if (depth_norm > 1.0) depth_norm = 1.0;

        for (int k = TAIL_LEN - 1; k >= 0; k--) {
            double x3, y3, z2;
            world_to_cam(sc, s->x, s->y - k * s->spacing, s->z, &x3, &y3, &z2);
            if (z2 < Z_NEAR) continue;

            double inv_z = 1.0 / z2;
            double sx = sc->cx + x3 * sc->fov * inv_z;
            double sy = sc->cy + y3 * sc->fov * inv_z;
            double px_size = 0.118 * sc->fov * inv_z;
            if (sx < -px_size || sx > w + px_size || sy < -px_size || sy > h + px_size) continue;

            double near_fade = smoothstep((z2 - Z_NEAR) / 0.70);
            double tail_fade = 1.0 - (double)k / (double)TAIL_LEN;
            double alpha = tail_fade * (0.22 + 0.72 * depth_norm) * near_fade * sc->rain_vis;
            if (px_size > 48.0) alpha *= 1.0 - smoothstep((px_size - 48.0) / 36.0);
            if (alpha > 1.0) alpha = 1.0;
            if (alpha <= 0.02) continue;
            int gidx = s->glyphs[k];

            if (px_size > ext_min_px && alpha > 0.18) {
                int layers = (g_quality <= 0) ? 1 : (px_size > 38.0 ? 3 : 2);
                double vx = (sx - sc->cx) * 0.015 * depth_norm;
                double vy = (sy - sc->cy) * 0.015 * depth_norm;
                for (int l = layers; l >= 1; l--) {
                    double frac = (double)l / (double)layers;
                    emit_sprite(buf, &count, cap, 0, gidx,
                                sx - vx * l, sy - vy * l, px_size * (1.0 - 0.045 * l),
                                alpha * (0.58 - 0.14 * frac), z2 + 0.02 * l);
                }
            }
            int tier = (k == 0) ? 3 : ((k <= 3 && depth_norm > 0.35) ? 2 : 1);
            emit_sprite(buf, &count, cap, tier, gidx, sx, sy, px_size, alpha, z2);
        }
    }
    }

    /* 2b. Crash scanline-tear distortion on projected sprites during violent system fault */
    if (sc->crash_severity > 0.22 && count > 0) {
        float sev = (float)sc->crash_severity;
        uint32_t tk = sc->tear_tick;
        for (size_t i = 0; i < count; i++) {
            int band = (int)(buf[i].sy / 36.0f);
            uint32_t bh = hash32((uint32_t)band ^ (tk * 2654435761u));
            if ((bh % 100u) < (uint32_t)(sev * 42.0f)) {
                float shift = (((float)((bh >> 8) & 0xFFu) / 127.5f) - 1.0f) * (58.0f * sev);
                buf[i].sx += shift;
                if ((bh & 7u) == 0u && sev > 0.55f) {
                    /* Flicker torn glyphs into warning glitch tier 4 */
                    int slot = 4 * NUM_GLYPHS + (int)buf[i].gidx;
                    buf[i].tier = 4;
#ifdef HAVE_EGL_GLES
                    buf[i].u0 = (float)((slot % ATLAS_COLS) * ATLAS_CELL + ATLAS_PAD) / (float)ATLAS_W;
                    buf[i].v0 = (float)((slot / ATLAS_COLS) * ATLAS_CELL + ATLAS_PAD) / (float)ATLAS_H;
#endif
                }
            }
        }
    }

    /* 3. Last worker appends coalescing 3D Matrix face particles so they draw in front */
    if (tid == n_workers - 1 && sc->show_face) {
        const struct face_event *fe = &out->face;
        const struct glitch_state *gl = &out->glitch;
        const struct face_def *fd = &MATRIX_FACES[fe->face_idx];
        int n = fd->count < MAX_FACE_PTS ? fd->count : MAX_FACE_PTS;

        for (int i = 0; i < n; i++) {
            const struct face_particle *p = &fe->parts[i];
            double tx = fd->pts[i].x * sc->face_scale * sc->breathe;
            double ty = fd->pts[i].y * sc->face_scale * sc->breathe;
            double tz = -fd->pts[i].z * sc->face_scale;

            double lx, ly, lz;
            if (fe->timer < sc->t_form && !fe->subliminal) {
                lx = p->start_x + (tx - p->start_x) * sc->form_u;
                ly = p->start_y + (ty - p->start_y) * sc->form_u;
                lz = p->start_z + (tz - p->start_z) * sc->form_u;
            } else if (fe->timer <= sc->t_hold) {
                lx = tx; ly = ty; lz = tz;
            } else {
                double dt_fall = fe->timer - sc->t_hold;
                lx = tx + sin(i * 2.3 + dt_fall * 5.0) * 0.14 * dt_fall;
                ly = ty + p->fall_v * dt_fall * dt_fall * 0.65;
                lz = tz + 0.25 * dt_fall;
            }

            double py1 =  ly * sc->c_lp - lz * sc->s_lp;
            double pz1 =  ly * sc->s_lp + lz * sc->c_lp;
            double px2 =  lx * sc->c_ly + pz1 * sc->s_ly;
            double pz2 = -lx * sc->s_ly + pz1 * sc->c_ly;

            double x3 = sc->fcx + px2;
            double y3 = sc->fcy + py1;
            double z2 = sc->fcz + pz2;
            if (z2 < Z_NEAR) continue;

            double inv_z = 1.0 / z2;
            double sx = sc->cx + x3 * sc->fov * inv_z;
            double sy = sc->cy + y3 * sc->fov * inv_z;
            double px_size = 0.078 * sc->fov * inv_z;

            bool in_tear = sc->glitching && (sy >= gl->slice_y && sy <= gl->slice_y + gl->slice_h);
            if (in_tear) sx += gl->shear_x;
            if (sx < -px_size || sx > w + px_size || sy < -px_size || sy > h + px_size) continue;

            double a = sc->face_alpha * (fd->pts[i].tier == 3 ? 0.98 : (fd->pts[i].tier == 2 ? 0.78 : 0.50));
            if (fd->pts[i].tier >= 2 && px_size > 14.0) {
                double vx = (sx - sc->cx) * 0.015;
                double vy = (sy - sc->cy) * 0.015;
                emit_sprite(buf, &count, cap, 0, p->glyph, sx - vx, sy - vy, px_size * 0.96, a * 0.55, z2 + 0.02);
            }
            if ((sc->glitching || fe->subliminal) && fd->pts[i].tier == 3) {
                emit_sprite(buf, &count, cap, 4, p->glyph, sx + 9.0, sy - 2.0, px_size * 1.03, a * 0.50, z2);
            }
            uint32_t h_tear = ((uint32_t)i * 2654435761u) ^ (sc->tear_tick * 2246822519u);
            int draw_tier = (in_tear && (h_tear % 100u) < 35u) ? 4 : fd->pts[i].tier;
            emit_sprite(buf, &count, cap, draw_tier, p->glyph, sx, sy, px_size, a, z2);
        }
    }

    g_pool.worker_sprite_counts[tid] = count;
}

static void project_clouds_list(struct output_state *out) {
    out->assembled_cloud_count = 0;
    const struct frame_scene *sc = &out->scene;
    if (!g_show_clouds || sc->cloud_vis <= 0.005) return;
    int w = out->width, h = out->height;

    for (int idx = 0; idx < MAX_CLOUD_PUFFS; idx++) {
        const struct cloud_puff *cp = &out->cloud_puffs[out->cloud_order[idx]];
        double x3, y3, z2;
        world_to_cam(sc, cp->wx - sc->cam_x, cp->wy - sc->cam_y, cp->wz - sc->cam_dist, &x3, &y3, &z2);
        if (z2 < 0.35 || z2 > Z_CITY_FAR + 4.0) continue;

        double inv_z = 1.0 / z2;
        double sx = sc->cx + x3 * sc->fov * inv_z;
        double sy = sc->cy + y3 * sc->fov * inv_z;
        double px_r = cp->radius * sc->fov * inv_z;
        if (px_r < 12.0) continue;
        if (sx < -px_r || sx > w + px_r || sy < -px_r || sy > h + px_r) continue;

        /* Smooth fade-in at far horizon and gentle fade-out as puff wraps right past the lens */
        double far_fade  = 1.0 - smoothstep((z2 - 16.0) / (Z_CITY_FAR + 4.0 - 16.0));
        double near_fade = smoothstep((z2 - 0.35) / 1.4);
        double a = cp->base_alpha * far_fade * near_fade * sc->cloud_vis;
        if (a <= 0.01) continue;

        struct cloud_inst *ci = &out->assembled_clouds[out->assembled_cloud_count++];
        ci->sx = (float)sx;
        ci->sy = (float)sy;
        ci->px_radius = (float)px_r;
        ci->alpha = (float)a;
        ci->seed = cp->seed;
        ci->tint_mix = cp->tint_mix;
        ci->cam_z = (float)z2;
        ci->variant = cp->variant;
    }
}

/* ============================================================================
 * OPTION A: ALL-CORE SCANLINE-STRIPED CPU / SHM RENDERER
 * ============================================================================ */

static void shm_buf_release(void *data, struct wl_buffer *wl_buffer) {
    (void)wl_buffer;
    struct shm_buf *b = data;
    b->busy = false;
}

static const struct wl_buffer_listener shm_buf_listener = {
    .release = shm_buf_release,
};

static void destroy_shm_buf(struct shm_buf *b) {
    if (b->cairo_surf) { cairo_surface_destroy(b->cairo_surf); b->cairo_surf = NULL; }
    if (b->wl_buf) { wl_buffer_destroy(b->wl_buf); b->wl_buf = NULL; }
    if (b->data && b->data != MAP_FAILED) { munmap(b->data, b->size); b->data = NULL; }
    b->size = 0;
    b->busy = false;
}

static bool create_shm_buf(struct wl_shm *shm, struct shm_buf *b, int width, int height) {
    destroy_shm_buf(b);
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_RGB24, width);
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
    b->cairo_surf = cairo_image_surface_create_for_data(
        (unsigned char *)data, CAIRO_FORMAT_RGB24, width, height, stride);
    b->busy = false;
    return true;
}

static void destroy_cpu_caches(struct output_state *out) {
    free(out->bg_pixels);  out->bg_pixels = NULL;  out->bg_size = 0;
    free(out->vig_alpha);  out->vig_alpha = NULL;
    free(out->vig_left);   out->vig_left  = NULL;
    free(out->vig_right);  out->vig_right = NULL;
}

static void rebuild_output_bg_cpu(struct output_state *out) {
    if (!out->width || !out->height) return;
    int w = out->width, h = out->height;
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_RGB24, w);
    size_t size = (size_t)stride * (size_t)h;

    destroy_cpu_caches(out);
    out->bg_pixels = malloc(size);
    if (!out->bg_pixels) return;
    out->bg_size = size;

    cairo_surface_t *bg_surf = cairo_image_surface_create_for_data(
        (unsigned char *)out->bg_pixels, CAIRO_FORMAT_RGB24, w, h, stride);
    cairo_t *bcr = cairo_create(bg_surf);
    cairo_pattern_t *bg = cairo_pattern_create_radial(
        w * 0.5, h * 0.5, 16.0, w * 0.5, h * 0.5, w * 0.68
    );
    cairo_pattern_add_color_stop_rgb(bg, 0.0,  g_theme.void_c[0], g_theme.void_c[1], g_theme.void_c[2]);
    cairo_pattern_add_color_stop_rgb(bg, 0.55, g_theme.void_m[0], g_theme.void_m[1], g_theme.void_m[2]);
    cairo_pattern_add_color_stop_rgb(bg, 1.0,  g_theme.void_e[0], g_theme.void_e[1], g_theme.void_e[2]);
    cairo_set_source(bcr, bg);
    cairo_paint(bcr);
    cairo_pattern_destroy(bg);

    /* Detailed CPU night sky: aurora/nebula clouds & starfield */
    {
        /* Upper-sky cyber-aurora & nebula ribbons (pure vertical fade -> zero horizon seam!) */
        cairo_pattern_t *aur = cairo_pattern_create_linear(0, 0, 0, h * 0.58);
        cairo_pattern_add_color_stop_rgba(aur, 0.00, g_theme.halo[0],    g_theme.halo[1],    g_theme.halo[2],    0.05);
        cairo_pattern_add_color_stop_rgba(aur, 0.32, g_theme.tier[2][0], g_theme.tier[2][1], g_theme.tier[2][2], 0.15);
        cairo_pattern_add_color_stop_rgba(aur, 0.65, g_theme.tier[4][0], g_theme.tier[4][1], g_theme.tier[4][2], 0.09);
        cairo_pattern_add_color_stop_rgba(aur, 1.00, g_theme.void_e[0],  g_theme.void_e[1],  g_theme.void_e[2],  0.00);
        cairo_set_source(bcr, aur);
        cairo_rectangle(bcr, 0, 0, w, h * 0.58);
        cairo_fill(bcr);
        cairo_pattern_destroy(aur);

        /* Deep misty abyss glow rising softly from the bottomless city canyon */
        cairo_pattern_t *abyss = cairo_pattern_create_linear(0, h * 0.62, 0, h);
        cairo_pattern_add_color_stop_rgba(abyss, 0.0, g_theme.halo[0],   g_theme.halo[1],   g_theme.halo[2],   0.00);
        cairo_pattern_add_color_stop_rgba(abyss, 0.55, g_theme.halo[0],  g_theme.halo[1],   g_theme.halo[2],   0.14);
        cairo_pattern_add_color_stop_rgba(abyss, 1.0, g_theme.void_e[0], g_theme.void_e[1], g_theme.void_e[2], 0.65);
        cairo_set_source(bcr, abyss);
        cairo_rectangle(bcr, 0, h * 0.62, w, h * 0.38);
        cairo_fill(bcr);
        cairo_pattern_destroy(abyss);

        /* Pinpoint cosmic starfield across the upper sky */
        uint64_t srng = 0x57A8F1E1D0001234ULL;
        for (int s = 0; s < 220; s++) {
            double sx = rand01_r(&srng) * w;
            double sy = rand01_r(&srng) * h * 0.62;
            double rad = 0.6 + rand01_r(&srng) * 1.1;
            double sa = (0.25 + rand01_r(&srng) * 0.65) * (1.0 - sy / (h * 0.65));
            const double *scol = (s % 5 == 0) ? g_theme.tier[4] : ((s % 2 == 0) ? g_theme.tier[3] : g_theme.tier[2]);
            cairo_set_source_rgba(bcr, scol[0], scol[1], scol[2], sa);
            cairo_arc(bcr, sx, sy, rad, 0.0, 6.28318);
            cairo_fill(bcr);
        }
    }

    /* Subtle CRT scanlines */
    cairo_set_source_rgba(bcr, 0.0, 0.0, 0.0, 0.20);
    for (int y = 0; y < h; y += 3) {
        cairo_rectangle(bcr, 0, y, w, 1);
    }
    cairo_fill(bcr);
    cairo_destroy(bcr);
    cairo_surface_flush(bg_surf);
    cairo_surface_destroy(bg_surf);

    out->vig_alpha = malloc((size_t)w * (size_t)h);
    out->vig_left  = malloc((size_t)h * sizeof(int));
    out->vig_right = malloc((size_t)h * sizeof(int));
    if (out->vig_alpha && out->vig_left && out->vig_right) {
        double cx = w * 0.5, cy = h * 0.5;
        double rad = hypot((double)w, (double)h);
        double r0 = rad * 0.30;
        double inv_span = 1.0 / (rad * 0.32);
        for (int y = 0; y < h; y++) {
            double dy = (y + 0.5) - cy;
            double dy2 = dy * dy;
            uint8_t *vrow = out->vig_alpha + (size_t)y * (size_t)w;
            int left_end = 0, right_start = w;
            bool in_center = false;
            for (int x = 0; x < w; x++) {
                double dx = (x + 0.5) - cx;
                double vt = (sqrt(dx * dx + dy2) - r0) * inv_span;
                if (vt <= 0.0) {
                    vrow[x] = 0;
                    if (!in_center) { left_end = x; in_center = true; }
                } else {
                    if (vt > 1.0) vt = 1.0;
                    vrow[x] = (uint8_t)(vt * 0.85 * 255.0 + 0.5);
                    if (in_center && right_start == w) right_start = x;
                }
            }
            out->vig_left[y]  = in_center ? left_end : w;
            out->vig_right[y] = in_center ? right_start : w;
        }
    }
}

static inline uint32_t blend_premul_scaled(uint32_t dst, uint32_t sp, uint32_t a_scale) {
    uint32_t sa = sp >> 24;
    if (sa == 0) return dst;
    uint32_t eff_a = (sa * a_scale) >> 8;
    if (eff_a == 0) return dst;
    uint32_t inv  = 256u - eff_a;
    uint32_t s_rb = (((sp  & 0x00FF00FFu) * a_scale) >> 8) & 0x00FF00FFu;
    uint32_t s_g  = (((sp  & 0x0000FF00u) * a_scale) >> 8) & 0x0000FF00u;
    uint32_t d_rb = (((dst & 0x00FF00FFu) * inv)     >> 8) & 0x00FF00FFu;
    uint32_t d_g  = (((dst & 0x0000FF00u) * inv)     >> 8) & 0x0000FF00u;
    return 0xFF000000u | (s_rb + d_rb) | (s_g + d_g);
}

static inline uint32_t blend_premul_opaque_scale(uint32_t dst, uint32_t sp) {
    uint32_t sa = sp >> 24;
    if (sa == 0) return dst;
    if (sa == 255u) return 0xFF000000u | (sp & 0x00FFFFFFu);
    uint32_t inv  = 256u - sa;
    uint32_t d_rb = (((dst & 0x00FF00FFu) * inv) >> 8) & 0x00FF00FFu;
    uint32_t d_g  = (((dst & 0x0000FF00u) * inv) >> 8) & 0x0000FF00u;
    return 0xFF000000u | ((sp & 0x00FF00FFu) + d_rb) | ((sp & 0x0000FF00u) + d_g);
}

/* Band-clipped sprite blitter (each CPU thread owns disjoint scanlines [band_y0, band_y1)) */
static inline void blit_sprite_cpu_band(uint32_t *dst, int dst_w, int stride_px,
                                        int band_y0, int band_y1,
                                        const struct sprite_info *si,
                                        double sx, double sy, double px_size, double alpha) {
    if (si->empty || alpha <= 0.015 || px_size < 1.8) return;
    double left = sx - px_size * 0.5;
    double top  = sy - px_size * 0.5;
    double sc = px_size / (double)SPRITE_SIZE;

    int y0 = (int)floor(top + si->min_y * sc);
    int y1 = (int)ceil (top + si->max_y * sc);
    if (y1 <= band_y0 || y0 >= band_y1) return; /* Fast reject outside this core's band! */
    if (y0 < band_y0) y0 = band_y0;
    if (y1 > band_y1) y1 = band_y1;

    int x0 = (int)floor(left + si->min_x * sc);
    int x1 = (int)ceil (left + si->max_x * sc);
    if (x0 < 0) x0 = 0;
    if (x1 > dst_w) x1 = dst_w;
    if (x0 >= x1) return;

    uint32_t a_scale = (uint32_t)(alpha * 256.0 + 0.5);
    if (a_scale > 256u) a_scale = 256u;
    if (a_scale < 4u) return;

    double inv_sc = (double)SPRITE_SIZE / px_size;
    int32_t step = (int32_t)(inv_sc * 65536.0 + 0.5);
    int32_t u_start = (int32_t)(((x0 + 0.5 - left) * inv_sc) * 65536.0);
    int32_t v_cur   = (int32_t)(((y0 + 0.5 - top)  * inv_sc) * 65536.0);

    const uint32_t *spix = si->pixels;
    int sstride = si->stride_px;

    if (a_scale >= 255u) {
        for (int y = y0; y < y1; y++, v_cur += step) {
            int sv = v_cur >> 16;
            if ((unsigned)sv >= (unsigned)SPRITE_SIZE) continue;
            const uint32_t *srow = spix + sv * sstride;
            uint32_t *drow = dst + y * stride_px;
            int32_t u_cur = u_start;
            for (int x = x0; x < x1; x++, u_cur += step) {
                int su = u_cur >> 16;
                if ((unsigned)su >= (unsigned)SPRITE_SIZE) continue;
                uint32_t sp = srow[su];
                if (sp == 0) continue;
                drow[x] = blend_premul_opaque_scale(drow[x], sp);
            }
        }
    } else {
        for (int y = y0; y < y1; y++, v_cur += step) {
            int sv = v_cur >> 16;
            if ((unsigned)sv >= (unsigned)SPRITE_SIZE) continue;
            const uint32_t *srow = spix + sv * sstride;
            uint32_t *drow = dst + y * stride_px;
            int32_t u_cur = u_start;
            for (int x = x0; x < x1; x++, u_cur += step) {
                int su = u_cur >> 16;
                if ((unsigned)su >= (unsigned)SPRITE_SIZE) continue;
                uint32_t sp = srow[su];
                if (sp == 0) continue;
                drow[x] = blend_premul_scaled(drow[x], sp, a_scale);
            }
        }
    }
}

/* Band-clipped soft gradient cloud puff blitter for CPU fallback */
static void blit_cloud_cpu_band(uint32_t *dst, int dst_w, int stride_px,
                                int band_y0, int band_y1, const struct cloud_inst *ci) {
    double px_sz = ci->px_radius * 2.0;
    double left = ci->sx - ci->px_radius;
    double top  = ci->sy - ci->px_radius;
    int y0 = (int)floor(top);
    int y1 = (int)ceil (top + px_sz);
    if (y1 <= band_y0 || y0 >= band_y1) return;
    if (y0 < band_y0) y0 = band_y0;
    if (y1 > band_y1) y1 = band_y1;

    int x0 = (int)floor(left);
    int x1 = (int)ceil (left + px_sz);
    if (x0 < 0) x0 = 0;
    if (x1 > dst_w) x1 = dst_w;
    if (x0 >= x1) return;

    uint32_t a_scale = (uint32_t)(ci->alpha * 256.0 + 0.5);
    if (a_scale > 256u) a_scale = 256u;
    if (a_scale < 3u) return;

    double inv_sc = (double)CLOUD_TEX_SIZE / px_sz;
    int32_t step = (int32_t)(inv_sc * 65536.0 + 0.5);
    int32_t u_start = (int32_t)(((x0 + 0.5 - left) * inv_sc) * 65536.0);
    int32_t v_cur   = (int32_t)(((y0 + 0.5 - top)  * inv_sc) * 65536.0);
    const uint32_t *tex = g_cloud_cpu_tex[ci->variant % NUM_CLOUD_VARIANTS];

    for (int y = y0; y < y1; y++, v_cur += step) {
        int sv = v_cur >> 16;
        if ((unsigned)sv >= (unsigned)CLOUD_TEX_SIZE) continue;
        const uint32_t *srow = tex + sv * CLOUD_TEX_SIZE;
        uint32_t *drow = dst + y * stride_px;
        int32_t u_cur = u_start;
        for (int x = x0; x < x1; x++, u_cur += step) {
            int su = u_cur >> 16;
            if ((unsigned)su >= (unsigned)CLOUD_TEX_SIZE) continue;
            uint32_t sp = srow[su];
            if (sp == 0) continue;
            drow[x] = blend_premul_scaled(drow[x], sp, a_scale);
        }
    }
}

static void fill_rect_cpu_band(uint32_t *dst, int dst_w, int stride_px,
                               int band_y0, int band_y1,
                               int x0, int y0, int rw, int rh,
                               const double rgb[3], double alpha) {
    if (alpha <= 0.004 || rw <= 0 || rh <= 0) return;
    int x1 = x0 + rw, y1 = y0 + rh;
    if (y1 <= band_y0 || y0 >= band_y1) return;
    if (x0 < 0) x0 = 0;
    if (y0 < band_y0) y0 = band_y0;
    if (x1 > dst_w) x1 = dst_w;
    if (y1 > band_y1) y1 = band_y1;
    if (x0 >= x1 || y0 >= y1) return;

    uint32_t a = (uint32_t)(alpha * 255.0 + 0.5);
    if (a > 255u) a = 255u;
    uint32_t inv = 256u - a;
    uint32_t s_rb = (((uint32_t)(rgb[0] * a + 0.5)) << 16) | ((uint32_t)(rgb[2] * a + 0.5));
    uint32_t s_g  = (((uint32_t)(rgb[1] * a + 0.5)) << 8);

    for (int y = y0; y < y1; y++) {
        uint32_t *drow = dst + y * stride_px;
        for (int x = x0; x < x1; x++) {
            uint32_t d = drow[x];
            uint32_t d_rb = (((d & 0x00FF00FFu) * inv) >> 8) & 0x00FF00FFu;
            uint32_t d_g  = (((d & 0x0000FF00u) * inv) >> 8) & 0x0000FF00u;
            drow[x] = 0xFF000000u | (s_rb + d_rb) | (s_g + d_g);
        }
    }
}

/* Worker task 2 (CPU backend): rasterize disjoint horizontal scanline band on one CPU core
 * Pure-glyph city + 3D rain + faces + clouds interleaved cleanly back-to-front (ZERO polygon blocks!) */
static void run_cpu_band_worker(struct output_state *out, int tid, int n_workers) {
    struct shm_buf *b = out->pending_buf;
    if (!b || !b->data || !out->bg_pixels) return;

    int w = out->width, h = out->height;
    int stride_px = b->stride / 4;
    int y0 = (h * tid) / n_workers;
    int y1 = (h * (tid + 1)) / n_workers;
    if (y0 >= y1) return;

    uint32_t *dst = (uint32_t *)b->data;
    const struct frame_scene *sc = &out->scene;

    /* 1. Copy this core's horizontal slice of pre-rendered cosmic sky + aurora + starfield,
     *    or render swirling Matrix Wormhole vortex backdrop when plunging through wormhole */
    size_t row_bytes = (size_t)b->stride;
    memcpy((uint8_t *)dst + (size_t)y0 * row_bytes,
           (const uint8_t *)out->bg_pixels + (size_t)y0 * row_bytes,
           (size_t)(y1 - y0) * row_bytes);

    if (sc->wormhole_alpha > 0.01) {
        double wh_a = sc->wormhole_alpha;
        double cx = sc->cx + sc->wormhole_bend_x * sc->fov * 0.22;
        double cy = sc->cy + sc->wormhole_screen_y_off * h + sc->wormhole_bend_y * sc->fov * 0.22;
        double inv_h = 1.0 / (double)(h > 1 ? h : 1);
        double spin = sc->wormhole_spin;
        double scroll = sc->wormhole_scroll;
        for (int y = y0; y < y1; y++) {
            uint32_t *drow = dst + y * stride_px;
            double dy = ((double)y - cy) * inv_h;
            for (int x = 0; x < w; x++) {
                double dx = ((double)x - cx) * inv_h;
                double r = sqrt(dx * dx + dy * dy);
                double ang = atan2(dy, dx);
                double logr = log(r + 0.035);
                double spiral = 0.5 + 0.5 * sin(ang * 4.0 + logr * 8.5 * g_reboot.spin_dir - scroll * 1.45 + spin * 1.2);
                double rings  = 0.5 + 0.5 * sin(logr * 16.0 - scroll * 2.4);
                double rays   = 0.5 + 0.5 * sin(ang * 18.0 + sin(logr * 4.0 - scroll * 1.2));
                rays = rays * rays * rays;
                double core   = exp(-r * 6.8);
                double wall   = smoothstep(r * 1.65) * (1.0 - smoothstep((r - 0.55) / 0.55));
                double glow   = (spiral * 0.50 + rings * 0.28 + rays * 0.22) * wall;

                double vr = g_theme.void_e[0] * 0.6 + g_theme.halo[0] * (glow * 0.65)
                          + g_theme.tier[2][0] * (spiral * rings * 0.48 * wall)
                          + g_theme.tier[4][0] * (rays * 0.26 * wall)
                          + g_theme.tier[3][0] * (core * 1.15);
                double vg = g_theme.void_e[1] * 0.6 + g_theme.halo[1] * (glow * 0.65)
                          + g_theme.tier[2][1] * (spiral * rings * 0.48 * wall)
                          + g_theme.tier[4][1] * (rays * 0.26 * wall)
                          + g_theme.tier[3][1] * (core * 1.15);
                double vb = g_theme.void_e[2] * 0.6 + g_theme.halo[2] * (glow * 0.65)
                          + g_theme.tier[2][2] * (spiral * rings * 0.48 * wall)
                          + g_theme.tier[4][2] * (rays * 0.26 * wall)
                          + g_theme.tier[3][2] * (core * 1.15);
                if ((y % 3) == 0) { vr *= 0.84; vg *= 0.84; vb *= 0.84; }
                if (vr > 1.0) vr = 1.0;
                if (vg > 1.0) vg = 1.0;
                if (vb > 1.0) vb = 1.0;

                if (wh_a >= 0.99) {
                    drow[x] = 0xFF000000u | ((uint32_t)(vr * 255.0) << 16)
                            | ((uint32_t)(vg * 255.0) << 8) | (uint32_t)(vb * 255.0);
                } else {
                    uint32_t p = drow[x];
                    double dr = ((p >> 16) & 0xFF) / 255.0;
                    double dg = ((p >> 8) & 0xFF) / 255.0;
                    double db = (p & 0xFF) / 255.0;
                    dr = dr * (1.0 - wh_a) + vr * wh_a;
                    dg = dg * (1.0 - wh_a) + vg * wh_a;
                    db = db * (1.0 - wh_a) + vb * wh_a;
                    drow[x] = 0xFF000000u | ((uint32_t)(dr * 255.0) << 16)
                            | ((uint32_t)(dg * 255.0) << 8) | (uint32_t)(db * 255.0);
                }
            }
        }
    }

    /* 2. Depth-interleaved volumetric clouds + pure-glyph city, rain & faces (back-to-front!) */
    size_t ci = 0;
    while (ci < out->assembled_cloud_count && out->assembled_clouds[ci].cam_z > 14.0f) {
        blit_cloud_cpu_band(dst, w, stride_px, y0, y1, &out->assembled_clouds[ci++]);
    }
    for (size_t i = 0; i < out->depth_split_far; i++) {
        const struct sprite_inst *sp = &out->sorted_sprites[i];
        blit_sprite_cpu_band(dst, w, stride_px, y0, y1, &g_sprites[sp->tier][sp->gidx],
                             sp->sx, sp->sy, sp->px_size, sp->alpha);
    }
    while (ci < out->assembled_cloud_count && out->assembled_clouds[ci].cam_z > 4.2f) {
        blit_cloud_cpu_band(dst, w, stride_px, y0, y1, &out->assembled_clouds[ci++]);
    }
    for (size_t i = out->depth_split_far; i < out->depth_split_near; i++) {
        const struct sprite_inst *sp = &out->sorted_sprites[i];
        blit_sprite_cpu_band(dst, w, stride_px, y0, y1, &g_sprites[sp->tier][sp->gidx],
                             sp->sx, sp->sy, sp->px_size, sp->alpha);
    }
    for (size_t i = out->depth_split_near; i < out->assembled_sprite_count; i++) {
        const struct sprite_inst *sp = &out->sorted_sprites[i];
        blit_sprite_cpu_band(dst, w, stride_px, y0, y1, &g_sprites[sp->tier][sp->gidx],
                             sp->sx, sp->sy, sp->px_size, sp->alpha);
    }
    while (ci < out->assembled_cloud_count) {
        blit_cloud_cpu_band(dst, w, stride_px, y0, y1, &out->assembled_clouds[ci++]);
    }

    /* 5. Cloud immersion atmospheric gradient veil when flying inside a cloud */
    if (sc->cloud_immersion > 0.01) {
        double veil_rgb[3];
        for (int c = 0; c < 3; c++) {
            veil_rgb[c] = g_theme.halo[c] * (1.0 - sc->cloud_tint_mix) + g_theme.tier[2][c] * sc->cloud_tint_mix;
        }
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, y0, w, y1 - y0, veil_rgb, sc->cloud_immersion * 0.72);
    }

    /* 6. Cached whisper text */
    if (sc->show_whisper && out->whisper_pixels) {
        uint32_t a_scale = (uint32_t)(sc->whisper_alpha * 256.0 + 0.5);
        if (a_scale > 256u) a_scale = 256u;
        int dx0 = (int)llround(sc->whisper_x);
        int dy0 = (int)llround(sc->whisper_y);
        int wy0 = dy0 < y0 ? y0 : dy0;
        int wy1 = dy0 + out->whisper_h; if (wy1 > y1) wy1 = y1;
        int wx0 = dx0 < 0 ? 0 : dx0;
        int wx1 = dx0 + out->whisper_w; if (wx1 > w) wx1 = w;
        for (int y = wy0; y < wy1; y++) {
            const uint32_t *srow = out->whisper_pixels + (y - dy0) * out->whisper_stride_px;
            uint32_t *drow = dst + y * stride_px;
            for (int x = wx0; x < wx1; x++) {
                uint32_t sp = srow[x - dx0];
                if (sp == 0) continue;
                drow[x] = blend_premul_scaled(drow[x], sp, a_scale);
            }
        }
    }

    /* 7. Glitch blackout, tear lines, crimson tide, crash bands, CRT collapse & hard blackout */
    if (sc->glitching) {
        const struct glitch_state *gl = &out->glitch;
        if (gl->blackout) {
            fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, y0, w, y1 - y0, g_theme.void_e, 0.55);
        }
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, (int)gl->slice_y, w, 3, g_theme.tier[4], 0.16);
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, (int)(gl->slice_y + gl->slice_h), w, 2, g_theme.tier[3], 0.12);
    }
    if (sc->crash_severity > 0.05) {
        double sev = sc->crash_severity;
        for (int b_i = 0; b_i < 8; b_i++) {
            uint32_t h1 = hash32((uint32_t)(b_i * 733 + sc->tear_tick * 97));
            if ((h1 % 100u) > (uint32_t)(sev * 68.0)) continue;
            int by = (int)(h1 % (uint32_t)h);
            int bh = 2 + (int)((h1 >> 10) % 10u);
            const double *col = ((h1 & 3u) == 0u) ? g_theme.tier[3] : g_theme.tier[4];
            fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, by, w, bh, col, 0.24 * sev);
        }
    }
    if (sc->tide_alpha > 0.004) {
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, y0, w, y1 - y0, g_theme.tier[4], sc->tide_alpha);
    }
    if (sc->flash_alpha > 0.005) {
        double fcol[3] = {
            g_theme.tier[3][0] * 0.55 + 0.45,
            g_theme.tier[3][1] * 0.55 + 0.45,
            g_theme.tier[3][2] * 0.55 + 0.45,
        };
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, y0, w, y1 - y0, fcol, sc->flash_alpha);
    }
    if (sc->crt_collapse > 0.005) {
        double cc = sc->crt_collapse;
        double black[3] = { 0.0, 0.0, 0.0 };
        double open_h = (cc < 0.65) ? (0.5 * (1.0 - smoothstep(cc / 0.65))) : 0.003;
        double open_w = (cc < 0.65) ? 0.5 : (0.5 * (1.0 - smoothstep((cc - 0.65) / 0.35)));
        int cy_i = h / 2;
        int half_h = (int)(open_h * h);
        if (half_h < 2) half_h = 2;
        int half_w = (int)(open_w * w);
        int cx_i = w / 2;
        /* Black shutters closing vertically & horizontally */
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, 0, w, cy_i - half_h, black, 1.0);
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, cy_i + half_h, w, h - (cy_i + half_h), black, 1.0);
        if (half_w < cx_i) {
            fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, cy_i - half_h, cx_i - half_w, half_h * 2, black, 1.0);
            fill_rect_cpu_band(dst, w, stride_px, y0, y1, cx_i + half_w, cy_i - half_h, w - (cx_i + half_w), half_h * 2, black, 1.0);
        }
        /* Blazing center CRT collapse phosphor line / spark */
        double line_a = (cc < 0.92) ? 0.95 : ((1.0 - cc) / 0.08);
        if (line_a > 0.01 && half_w > 1) {
            int lh = (cc < 0.65) ? 4 : 6;
            fill_rect_cpu_band(dst, w, stride_px, y0, y1, cx_i - half_w, cy_i - lh / 2, half_w * 2, lh, g_theme.tier[3], line_a);
        }
    }
    if (sc->blackout_alpha > 0.005) {
        double black[3] = { 0.0, 0.0, 0.0 };
        fill_rect_cpu_band(dst, w, stride_px, y0, y1, 0, y0, w, y1 - y0, black, sc->blackout_alpha);
    }

    /* 8. Span-clipped heartbeat vignette */
    if (out->vig_alpha && out->vig_left && out->vig_right && sc->vig_alpha > 0.005 && sc->blackout_alpha < 0.99) {
        uint32_t va_scale = (uint32_t)(sc->vig_alpha * 256.0 + 0.5);
        if (va_scale > 256u) va_scale = 256u;
        for (int y = y0; y < y1; y++) {
            uint32_t *drow = dst + y * stride_px;
            const uint8_t *vrow = out->vig_alpha + (size_t)y * (size_t)w;
            int l_end = out->vig_left[y], r_start = out->vig_right[y];
            for (int x = 0; x < l_end; x++) {
                uint32_t k = 256u - ((uint32_t)vrow[x] * va_scale >> 8);
                uint32_t d = drow[x];
                drow[x] = 0xFF000000u
                        | ((((d & 0x00FF00FFu) * k) >> 8) & 0x00FF00FFu)
                        | ((((d & 0x0000FF00u) * k) >> 8) & 0x0000FF00u);
            }
            for (int x = r_start; x < w; x++) {
                uint32_t k = 256u - ((uint32_t)vrow[x] * va_scale >> 8);
                uint32_t d = drow[x];
                drow[x] = 0xFF000000u
                        | ((((d & 0x00FF00FFu) * k) >> 8) & 0x00FF00FFu)
                        | ((((d & 0x0000FF00u) * k) >> 8) & 0x0000FF00u);
            }
        }
    }

    /* 9. Crisp Crash Panic / BIOS Hard Reboot console overlay ON TOP of blackout */
    if (sc->show_reboot_ui && out->reboot_pixels && sc->reboot_ui_alpha > 0.01) {
        uint32_t a_scale = (uint32_t)(sc->reboot_ui_alpha * 256.0 + 0.5);
        if (a_scale > 256u) a_scale = 256u;
        bool is_panic = (sc->reboot_ui_stage < 10);
        int dx0 = is_panic ? ((w - out->reboot_w) / 2) : (int)(w * 0.07);
        int dy0 = is_panic ? (int)(h * 0.14) : (int)(h * 0.12);
        if (is_panic && sc->crash_severity > 0.25) {
            dx0 += (int)(((int)(hash32(sc->tear_tick * 313u) % 21u) - 10) * sc->crash_severity);
        }
        int wy0 = dy0 < y0 ? y0 : dy0;
        int wy1 = dy0 + out->reboot_h; if (wy1 > y1) wy1 = y1;
        int wx0 = dx0 < 0 ? 0 : dx0;
        int wx1 = dx0 + out->reboot_w; if (wx1 > w) wx1 = w;
        for (int y = wy0; y < wy1; y++) {
            const uint32_t *srow = out->reboot_pixels + (y - dy0) * out->reboot_stride_px;
            uint32_t *drow = dst + y * stride_px;
            for (int x = wx0; x < wx1; x++) {
                uint32_t sp = srow[x - dx0];
                if (sp == 0) continue;
                drow[x] = blend_premul_scaled(drow[x], sp, a_scale);
            }
        }
    }
}

/* ============================================================================
 * WORKER POOL IMPLEMENTATION (ALL CPU CORES)
 * ============================================================================ */

static void *worker_thread_main(void *arg) {
    int tid = (int)(intptr_t)arg;
    uint64_t seen_gen = 0;

    for (;;) {
        pthread_mutex_lock(&g_pool.mtx);
        while (!g_pool.shutdown && g_pool.generation == seen_gen) {
            pthread_cond_wait(&g_pool.cv_start, &g_pool.mtx);
        }
        if (g_pool.shutdown) {
            pthread_mutex_unlock(&g_pool.mtx);
            break;
        }
        seen_gen = g_pool.generation;
        int active = g_pool.active_workers;
        enum pool_job_type jtype = g_pool.job_type;
        struct output_state *out = g_pool.cur_out;
        pthread_mutex_unlock(&g_pool.mtx);

        if (tid < active) {
            if (jtype == JOB_PROJECT_SCENE) {
                run_project_worker(out, tid, active);
            } else if (jtype == JOB_RASTER_CPU_BANDS) {
                run_cpu_band_worker(out, tid, active);
            }
            pthread_mutex_lock(&g_pool.mtx);
            g_pool.remaining--;
            if (g_pool.remaining == 0) {
                pthread_cond_signal(&g_pool.cv_done);
            }
            pthread_mutex_unlock(&g_pool.mtx);
        }
    }
    return NULL;
}

static void init_worker_pool(void) {
    memset(&g_pool, 0, sizeof(g_pool));
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > MAX_WORKERS) ncpu = MAX_WORKERS;
    g_pool.num_workers = (int)ncpu;

    pthread_mutex_init(&g_pool.mtx, NULL);
    pthread_cond_init(&g_pool.cv_start, NULL);
    pthread_cond_init(&g_pool.cv_done, NULL);

    for (int i = 0; i < g_pool.num_workers; i++) {
        g_pool.worker_sprites[i] = malloc(MAX_WORKER_SPRITES * sizeof(struct sprite_inst));
    }
    /* Worker 0 runs on the calling main thread (zero extra wakeup!), workers 1..N-1 are persistent pthreads */
    for (int i = 1; i < g_pool.num_workers; i++) {
        pthread_create(&g_pool.threads[i], NULL, worker_thread_main, (void *)(intptr_t)i);
    }
    g_pool.initialized = true;
    fprintf(stderr, "matrix-wallpaper: all-core CPU worker pool active (%d logical CPU threads)\n",
            g_pool.num_workers);
}

static void destroy_worker_pool(void) {
    if (!g_pool.initialized) return;
    pthread_mutex_lock(&g_pool.mtx);
    g_pool.shutdown = true;
    pthread_cond_broadcast(&g_pool.cv_start);
    pthread_mutex_unlock(&g_pool.mtx);

    for (int i = 1; i < g_pool.num_workers; i++) {
        pthread_join(g_pool.threads[i], NULL);
    }
    for (int i = 0; i < g_pool.num_workers; i++) {
        free(g_pool.worker_sprites[i]);
        g_pool.worker_sprites[i] = NULL;
    }
    pthread_cond_destroy(&g_pool.cv_done);
    pthread_cond_destroy(&g_pool.cv_start);
    pthread_mutex_destroy(&g_pool.mtx);
    g_pool.initialized = false;
}

static void dispatch_pool_job(struct output_state *out, enum pool_job_type jtype, int want_workers) {
    int n = want_workers;
    if (n > g_pool.num_workers) n = g_pool.num_workers;
    if (n < 1) n = 1;

    if (n == 1) {
        if (jtype == JOB_PROJECT_SCENE) run_project_worker(out, 0, 1);
        else if (jtype == JOB_RASTER_CPU_BANDS) run_cpu_band_worker(out, 0, 1);
        return;
    }

    pthread_mutex_lock(&g_pool.mtx);
    g_pool.cur_out = out;
    g_pool.job_type = jtype;
    g_pool.active_workers = n;
    g_pool.remaining = n - 1;
    g_pool.generation++;
    pthread_cond_broadcast(&g_pool.cv_start);
    pthread_mutex_unlock(&g_pool.mtx);

    /* Main thread executes slice 0 concurrently with all worker threads 1..n-1 */
    if (jtype == JOB_PROJECT_SCENE) run_project_worker(out, 0, n);
    else if (jtype == JOB_RASTER_CPU_BANDS) run_cpu_band_worker(out, 0, n);

    pthread_mutex_lock(&g_pool.mtx);
    while (g_pool.remaining > 0) {
        pthread_cond_wait(&g_pool.cv_done, &g_pool.mtx);
    }
    pthread_mutex_unlock(&g_pool.mtx);
}

/* Hyperbolic shifted depth bucket: 0 = farthest (Z_CITY_FAR), 255 = nearest (Z_NEAR) */
static inline int depth_to_bucket(float z) {
    if (z <= (float)Z_NEAR) return DEPTH_BUCKETS - 1;
    if (z >= (float)Z_CITY_FAR) return 0;
    const float inv_near = 1.0f / ((float)Z_NEAR + 2.5f);
    const float inv_far  = 1.0f / ((float)Z_CITY_FAR + 2.5f);
    float t = ((1.0f / (z + 2.5f)) - inv_far) / (inv_near - inv_far);
    int b = (int)(t * (float)(DEPTH_BUCKETS - 1) + 0.5f);
    if (b < 0) b = 0;
    if (b >= DEPTH_BUCKETS) b = DEPTH_BUCKETS - 1;
    return b;
}

/* Parallel 3D glyph projection across CPU cores + O(N) 256-bucket back-to-front depth sort */
static void prepare_projected_frame(struct output_state *out) {
    /* Cap GPU projection threads to 4 (eliminates futex wakeup storms on high-core CPUs while staying <0.4ms!) */
    int n_proj = g_pool.num_workers;
    int max_proj = g_use_gpu ? 4 : 8;
    if (n_proj > max_proj) n_proj = max_proj;
    dispatch_pool_job(out, JOB_PROJECT_SCENE, n_proj);

    /* Gather all worker slices */
    size_t total = 0;
    for (int t = 0; t < n_proj; t++) {
        size_t cnt = g_pool.worker_sprite_counts[t];
        if (total + cnt > MAX_SPRITE_INST) cnt = MAX_SPRITE_INST - total;
        if (cnt > 0) {
            memcpy(out->assembled_sprites + total, g_pool.worker_sprites[t], cnt * sizeof(struct sprite_inst));
            total += cnt;
        }
    }

    /* O(N) 256-bucket counting sort back-to-front (interleaves buildings, double-skins, rain & faces!) */
    uint32_t counts[DEPTH_BUCKETS];
    uint32_t offsets[DEPTH_BUCKETS];
    memset(counts, 0, sizeof(counts));
    for (size_t i = 0; i < total; i++) {
        counts[depth_to_bucket(out->assembled_sprites[i].cam_z)]++;
    }
    uint32_t sum = 0;
    for (int b = 0; b < DEPTH_BUCKETS; b++) {
        offsets[b] = sum;
        sum += counts[b];
    }
    int b_far  = depth_to_bucket(14.0f);
    int b_near = depth_to_bucket(4.2f);
    out->depth_split_far  = offsets[b_far];
    out->depth_split_near = offsets[b_near];

    for (size_t i = 0; i < total; i++) {
        int b = depth_to_bucket(out->assembled_sprites[i].cam_z);
        out->sorted_sprites[offsets[b]++] = out->assembled_sprites[i];
    }
    out->assembled_sprite_count = total;
    project_clouds_list(out);
}

static void init_output_cpu(struct app_state *app, struct output_state *out, int width, int height) {
    if (out->width == width && out->height == height && out->bg_pixels && out->bufs[0].wl_buf) return;
    out->width = width;
    out->height = height;
    for (int k = 0; k < NUM_SHM_BUFS; k++) {
        create_shm_buf(app->shm, &out->bufs[k], width, height);
    }
    rebuild_output_bg_cpu(out);
}

/* ============================================================================
 * OPTION B: GPU-ACCELERATED WAYLAND RENDERER (EGL + OpenGL ES 3.0 + 24-bit Z-BUFFER)
 *  - Hardware 24-bit depth buffer for true 3D skyscraper occlusion & rain weaving
 *  - Procedural neon street-grid plane + glowing skyscraper edge rim shading
 *  - Procedural multi-octave FBM volumetric gradient clouds in hardware GLSL
 *  - Parallel all-core CPU geometry preparation feeding the RTX 5060 GPU!
 * ============================================================================ */

#ifdef HAVE_EGL_GLES

static const char *VS_FULLSCREEN =
    "#version 300 es\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0,\n"
    "                  (gl_VertexID == 2) ? 3.0 : -1.0);\n"
    "    gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";

static const char *FS_BG =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform vec2 u_res;\n"
    "uniform vec3 u_void_c;\n"
    "uniform vec3 u_void_m;\n"
    "uniform vec3 u_void_e;\n"
    "uniform vec3 u_halo;\n"
    "uniform vec3 u_primary;\n"
    "uniform vec3 u_bright;\n"
    "uniform vec3 u_glitch;\n"
    "uniform float u_time;\n"
    "uniform float u_yaw;\n"
    "uniform float u_pitch;\n"
    "uniform vec2 u_roll;\n"
    "uniform float u_wormhole;\n"
    "uniform vec2 u_wh_center;\n"
    "uniform float u_wh_spin;\n"
    "out vec4 fragColor;\n"
    "float h21(vec2 p) {\n"
    "    p = fract(p * vec2(127.1, 311.7));\n"
    "    p += dot(p, p + 34.5);\n"
    "    return fract(p.x * p.y);\n"
    "}\n"
    "float vnoise(vec2 p) {\n"
    "    vec2 i = floor(p);\n"
    "    vec2 f = fract(p);\n"
    "    vec2 u = f * f * (3.0 - 2.0 * f);\n"
    "    return mix(mix(h21(i), h21(i + vec2(1.0, 0.0)), u.x),\n"
    "               mix(h21(i + vec2(0.0, 1.0)), h21(i + vec2(1.0, 1.0)), u.x), u.y);\n"
    "}\n"
    "float fbm3(vec2 p) {\n"
    "    return 0.54 * vnoise(p) + 0.30 * vnoise(p * 2.04 + 5.7) + 0.16 * vnoise(p * 4.11 + 11.3);\n"
    "}\n"
    "float star_layer(vec2 uv, float scale, float density, float t) {\n"
    "    vec2 gv = fract(uv * scale) - 0.5;\n"
    "    vec2 id = floor(uv * scale);\n"
    "    float rnd = h21(id);\n"
    "    if (rnd < density) return 0.0;\n"
    "    vec2 off = vec2(h21(id + 13.1), h21(id + 29.7)) - 0.5;\n"
    "    float d = length(gv - off * 0.72);\n"
    "    float star = smoothstep(0.11, 0.012, d);\n"
    "    float tw = 0.55 + 0.45 * sin(t * (1.5 + rnd * 3.5) + rnd * 40.0);\n"
    "    return star * tw * ((rnd - density) / (1.0 - density));\n"
    "}\n"
    "void main() {\n"
    "    vec2 p = vec2(gl_FragCoord.x, u_res.y - gl_FragCoord.y);\n"
    "    vec2 rel = p - u_res * 0.5;\n"
    "    /* View-locked sky coordinates (rolls, pitches & pans smoothly with camera flight!) */\n"
    "    vec2 unrolled = vec2(rel.x * u_roll.x + rel.y * u_roll.y,\n"
    "                        -rel.x * u_roll.y + rel.y * u_roll.x);\n"
    "    vec2 sky = unrolled / max(u_res.y, 1.0);\n"
    "    sky.x -= u_yaw * 0.65;\n"
    "    sky.y -= u_pitch * 0.55;\n"
    "    /* Deep cosmic zenith -> horizon -> abyssal canyon depth gradient */\n"
    "    float sy = clamp(sky.y + 0.5, 0.0, 1.0);\n"
    "    vec3 col = (sy < 0.55)\n"
    "        ? mix(u_void_e * 0.85, u_void_c * 1.15, smoothstep(0.0, 0.55, sy))\n"
    "        : mix(u_void_c * 1.15, u_void_e * 0.65, smoothstep(0.55, 1.0, sy));\n"
    "    /* Upper-sky animated FBM cyber-nebula & aurora ribbons */\n"
    "    float upper_mask = smoothstep(0.68, 0.05, sy);\n"
    "    vec2 n_uv = vec2(sky.x * 2.1 + u_time * 0.018, sky.y * 2.8 - u_time * 0.008);\n"
    "    float neb1 = fbm3(n_uv);\n"
    "    float neb2 = fbm3(n_uv * 1.7 + vec2(neb1 * 1.35, -u_time * 0.014));\n"
    "    float aurora_band = exp(-pow((sy - (0.24 + 0.09 * sin(sky.x * 2.8 + u_time * 0.14) + 0.06 * neb1)) / 0.14, 2.0));\n"
    "    float aurora = aurora_band * smoothstep(0.28, 0.82, neb2);\n"
    "    vec3 aur_col = mix(u_halo, mix(u_primary, u_glitch, smoothstep(0.45, 0.85, neb1) * 0.55), 0.60);\n"
    "    col += aur_col * (aurora * 0.34 * upper_mask);\n"
    "    col += u_bright * (pow(aurora, 2.4) * 0.22 * upper_mask);\n"
    "    col += u_void_c * (neb1 * 0.38 * upper_mask);\n"
    "    /* Multi-layer view-locked twinkling starfield */\n"
    "    float star_mask = smoothstep(0.66, 0.10, sy) * (1.0 - aurora * 0.25);\n"
    "    float s1 = star_layer(sky, 22.0, 0.915, u_time);\n"
    "    float s2 = star_layer(sky + vec2(3.7, 1.9), 42.0, 0.940, u_time * 1.3);\n"
    "    col += mix(u_bright, u_primary, 0.22) * (s1 * 1.05 * star_mask);\n"
    "    col += mix(u_bright, u_glitch, 0.18)  * (s2 * 0.80 * star_mask);\n"
    "    /* Deep abyssal canyon mist glow below the city (replaces flat road!) */\n"
    "    float hd = sy - 0.66;\n"
    "    float mist = exp(-(hd * hd) / 0.042);\n"
    "    col += u_halo * (mist * 0.20);\n"
    "    float abyss_dark = smoothstep(0.68, 1.0, sy);\n"
    "    col = mix(col, u_void_e * 0.60, abyss_dark * 0.55);\n"
    "    /* Swirling Polar FBM Matrix Wormhole Vortex & Singularity Core during Hard Reboot */\n"
    "    if (u_wormhole > 0.005) {\n"
    "        vec2 vp = (p - (u_res * 0.5 + u_wh_center * u_res.y)) / max(u_res.y, 1.0);\n"
    "        float r = length(vp);\n"
    "        float ang = atan(vp.y, vp.x);\n"
    "        float logr = log(r + 0.032);\n"
    "        vec2 puv = vec2(ang * 1.2732 + logr * 1.9 - u_wh_spin * 0.65, logr * 2.8 - u_time * 3.8);\n"
    "        float wf1 = fbm3(puv);\n"
    "        float wf2 = fbm3(puv * 1.85 + vec2(wf1 * 1.2, -u_time * 2.4));\n"
    "        float spiral = 0.5 + 0.5 * sin(ang * 4.0 + logr * 9.0 + wf1 * 2.4 - u_wh_spin * 2.0 - u_time * 4.5);\n"
    "        float rings  = 0.5 + 0.5 * sin(logr * 18.0 - u_time * 13.0);\n"
    "        float rays   = pow(vnoise(vec2(ang * 14.0 + u_wh_spin, logr * 1.6 - u_time * 8.5)), 2.6);\n"
    "        float wall   = smoothstep(0.02, 0.42, r) * (1.0 - smoothstep(0.55, 1.15, r));\n"
    "        float core   = exp(-r * 6.5);\n"
    "        vec3 wcol = u_void_e * 0.45;\n"
    "        wcol += u_halo * (wall * (0.38 * spiral + 0.34 * wf2 + 0.18 * rings));\n"
    "        wcol += u_primary * (wall * spiral * (0.42 * wf2 + 0.25 * rings));\n"
    "        wcol += u_glitch * (wall * rays * 0.45);\n"
    "        wcol += mix(u_bright, vec3(1.0), 0.35) * (core * 1.25);\n"
    "        col = mix(col, wcol, u_wormhole);\n"
    "    }\n"
    "    float row = floor(p.y);\n"
    "    if (mod(row, 3.0) < 0.5) col *= 0.82;\n"
    "    fragColor = vec4(col, 1.0);\n"
    "}\n";

/* Instanced Matrix glyphs (pure-glyph 3D city, 3D rain, traffic, coalescing faces) */
static const char *VS_SPRITE =
    "#version 300 es\n"
    "precision highp float;\n"
    "layout(location = 0) in vec4 a_pos_sz_a;\n"
    "layout(location = 1) in vec4 a_uv_z;\n"     /* u0, v0, 0, 0 */
    "uniform vec2 u_res;\n"
    "uniform vec2 u_uv_span;\n"
    "out vec2 v_uv;\n"
    "out float v_alpha;\n"
    "void main() {\n"
    "    vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
    "    vec2 px = a_pos_sz_a.xy + (c - 0.5) * a_pos_sz_a.z;\n"
    "    vec2 ndc = vec2((px.x / u_res.x) * 2.0 - 1.0, 1.0 - (px.y / u_res.y) * 2.0);\n"
    "    gl_Position = vec4(ndc, 0.0, 1.0);\n"
    "    v_uv = a_uv_z.xy + c * u_uv_span;\n"
    "    v_alpha = a_pos_sz_a.w;\n"
    "}\n";

static const char *FS_SPRITE =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "in vec2 v_uv;\n"
    "in float v_alpha;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    vec4 tex = texture(u_tex, v_uv);\n"
    "    if (tex.a < 0.01) discard;\n"
    "    fragColor = tex * v_alpha;\n"
    "}\n";

/* Procedural 3D Volumetric Gradient Clouds (FBM noise + multi-stop theme gradient) */
static const char *VS_CLOUD =
    "#version 300 es\n"
    "precision highp float;\n"
    "layout(location = 0) in vec4 a_pos_r_a;\n"  /* sx, sy, px_radius, alpha */
    "layout(location = 1) in vec4 a_meta;\n"     /* ndc_z, seed, tint_mix, pad */
    "uniform vec2 u_res;\n"
    "out vec2 v_local;\n"
    "out float v_alpha;\n"
    "out float v_seed;\n"
    "out float v_tint;\n"
    "void main() {\n"
    "    vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
    "    vec2 local = c * 2.0 - 1.0;\n"
    "    vec2 px = a_pos_r_a.xy + local * a_pos_r_a.z;\n"
    "    vec2 ndc = vec2((px.x / u_res.x) * 2.0 - 1.0, 1.0 - (px.y / u_res.y) * 2.0);\n"
    "    gl_Position = vec4(ndc, 0.0, 1.0);\n"
    "    v_local = local;\n"
    "    v_alpha = a_pos_r_a.w;\n"
    "    v_seed  = a_meta.y;\n"
    "    v_tint  = a_meta.z;\n"
    "}\n";

static const char *FS_CLOUD =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform float u_time;\n"
    "uniform vec3 u_c_top;\n"
    "uniform vec3 u_c_mid;\n"
    "uniform vec3 u_c_bot;\n"
    "uniform vec3 u_c_glitch;\n"
    "in vec2 v_local;\n"
    "in float v_alpha;\n"
    "in float v_seed;\n"
    "in float v_tint;\n"
    "out vec4 fragColor;\n"
    "float h21(vec2 p) {\n"
    "    p = fract(p * vec2(123.34, 456.21));\n"
    "    p += dot(p, p + 45.32);\n"
    "    return fract(p.x * p.y);\n"
    "}\n"
    "float vnoise(vec2 p) {\n"
    "    vec2 i = floor(p);\n"
    "    vec2 f = fract(p);\n"
    "    vec2 u = f * f * (3.0 - 2.0 * f);\n"
    "    return mix(mix(h21(i), h21(i + vec2(1.0, 0.0)), u.x),\n"
    "               mix(h21(i + vec2(0.0, 1.0)), h21(i + vec2(1.0, 1.0)), u.x), u.y);\n"
    "}\n"
    "void main() {\n"
    "    vec2 q = vec2(v_local.x * 0.90, v_local.y * 1.15);\n"
    "    float r = length(q);\n"
    "    if (r >= 1.0) discard;\n"
    "    vec2 uv = q * 2.5 + vec2(v_seed, v_seed * 0.73) + vec2(u_time * 0.08, -u_time * 0.03);\n"
    "    float fbm = 0.54 * vnoise(uv) + 0.30 * vnoise(uv * 2.05 + 7.1) + 0.16 * vnoise(uv * 4.1 + 13.7);\n"
    "    float radial = 1.0 - smoothstep(0.08, 0.96, r);\n"
    "    float rim_cut = 1.0 - smoothstep(0.58, 0.98, r);\n"
    "    float dens = clamp(radial * (0.38 + 0.96 * smoothstep(0.18, 0.88, fbm)) * rim_cut, 0.0, 1.0);\n"
    "    float gy = clamp(v_local.y * 0.5 + 0.5, 0.0, 1.0);\n"
    "    vec3 top_col = mix(u_c_top, u_c_glitch, 0.16 + v_tint * 0.36);\n"
    "    vec3 col = (gy < 0.42)\n"
    "        ? mix(top_col, u_c_mid, gy / 0.42)\n"
    "        : mix(u_c_mid, u_c_bot, (gy - 0.42) / 0.58);\n"
    "    col *= (0.72 + 0.52 * fbm);\n"
    "    float a = dens * v_alpha;\n"
    "    fragColor = vec4(col * a, a);\n"
    "}\n";

static const char *VS_WHISPER =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform vec2 u_res;\n"
    "uniform vec4 u_rect;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
    "    vec2 px = u_rect.xy + c * u_rect.zw;\n"
    "    vec2 ndc = vec2((px.x / u_res.x) * 2.0 - 1.0, 1.0 - (px.y / u_res.y) * 2.0);\n"
    "    gl_Position = vec4(ndc, 0.0, 1.0);\n"
    "    v_uv = c;\n"
    "}\n";

static const char *FS_WHISPER =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_alpha;\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    fragColor = texture(u_tex, v_uv) * u_alpha;\n"
    "}\n";

static const char *FS_POST =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform vec2 u_res;\n"
    "uniform vec3 u_void_e;\n"
    "uniform vec3 u_tier4;\n"
    "uniform vec3 u_tier3;\n"
    "uniform vec3 u_halo;\n"
    "uniform vec3 u_primary;\n"
    "uniform float u_glitch;\n"
    "uniform float u_blackout;\n"
    "uniform float u_slice_y;\n"
    "uniform float u_slice_h;\n"
    "uniform float u_tide_alpha;\n"
    "uniform float u_vig_alpha;\n"
    "uniform float u_cloud_veil;\n"
    "uniform float u_cloud_tint;\n"
    "uniform float u_time;\n"
    "uniform float u_crash;\n"
    "uniform float u_crt_collapse;\n"
    "uniform float u_flash;\n"
    "uniform float u_blackout_full;\n"
    "out vec4 fragColor;\n"
    "float h11(float n) { return fract(sin(n * 127.1 + 311.7) * 43758.5453123); }\n"
    "vec4 over_straight(vec4 dst, vec3 col, float a) {\n"
    "    return vec4(col * a, a) + dst * (1.0 - a);\n"
    "}\n"
    "void main() {\n"
    "    vec2 p = vec2(gl_FragCoord.x, u_res.y - gl_FragCoord.y);\n"
    "    vec4 acc = vec4(0.0);\n"
    "    if (u_cloud_veil > 0.005) {\n"
    "        float gy = p.y / max(u_res.y, 1.0);\n"
    "        vec3 c_top = mix(u_tier3, u_tier4, u_cloud_tint * 0.28);\n"
    "        vec3 c_veil = mix(c_top, mix(u_halo, u_primary, 0.5), gy);\n"
    "        float rad_soft = 0.72 + 0.28 * (1.0 - length((p - u_res * 0.5) / u_res));\n"
    "        acc = over_straight(acc, c_veil, u_cloud_veil * rad_soft * 0.75);\n"
    "    }\n"
    "    if (u_glitch > 0.5) {\n"
    "        if (u_blackout > 0.5) acc = over_straight(acc, u_void_e, 0.55);\n"
    "        if (p.y >= u_slice_y && p.y < u_slice_y + 3.0) acc = over_straight(acc, u_tier4, 0.16);\n"
    "        float y2 = u_slice_y + u_slice_h;\n"
    "        if (p.y >= y2 && p.y < y2 + 2.0) acc = over_straight(acc, u_tier3, 0.12);\n"
    "    }\n"
    "    /* Violent multi-band crash static & signal tear strips */\n"
    "    if (u_crash > 0.04) {\n"
    "        float band = floor(p.y / 14.0);\n"
    "        float tk = floor(u_time * 24.0);\n"
    "        float rnd = h11(band * 19.3 + tk * 73.1);\n"
    "        if (rnd > 1.0 - u_crash * 0.24) {\n"
    "            vec3 ccol = (fract(rnd * 17.0) < 0.35) ? u_tier3 : u_tier4;\n"
    "            acc = over_straight(acc, ccol, u_crash * 0.28);\n"
    "        }\n"
    "        float noise_px = h11(floor(p.x * 0.25) + floor(p.y * 0.5) * 131.0 + tk * 29.0);\n"
    "        if (noise_px > 1.0 - u_crash * 0.09) {\n"
    "            acc = over_straight(acc, u_tier3, u_crash * 0.22);\n"
    "        }\n"
    "    }\n"
    "    if (u_tide_alpha > 0.004) {\n"
    "        acc = over_straight(acc, u_tier4, u_tide_alpha);\n"
    "    }\n"
    "    if (u_flash > 0.005) {\n"
    "        vec3 fcol = mix(u_tier3, vec3(1.0), 0.45);\n"
    "        acc = over_straight(acc, fcol, u_flash);\n"
    "    }\n"
    "    /* Classic CRT hard-crash power-off shutter collapse -> glowing scanline -> center spark */\n"
    "    if (u_crt_collapse > 0.005) {\n"
    "        vec2 n = (p - u_res * 0.5) / max(u_res, vec2(1.0));\n"
    "        float c = u_crt_collapse;\n"
    "        float open_h = (c < 0.65) ? (0.5 * (1.0 - smoothstep(0.0, 1.0, c / 0.65))) : 0.0025;\n"
    "        float open_w = (c < 0.65) ? 0.5 : (0.5 * (1.0 - smoothstep(0.0, 1.0, (c - 0.65) / 0.35)));\n"
    "        float out_y = smoothstep(open_h, open_h + 0.012, abs(n.y));\n"
    "        float out_x = smoothstep(open_w, open_w + 0.016, abs(n.x));\n"
    "        float shut = clamp(max(out_y, out_x), 0.0, 1.0);\n"
    "        acc = over_straight(acc, vec3(0.0), shut);\n"
    "        float beam_y = exp(-pow(n.y / max(open_h * 0.6 + 0.0035, 0.0035), 2.0));\n"
    "        float beam_x = 1.0 - smoothstep(open_w * 0.85, open_w + 0.03, abs(n.x));\n"
    "        float spark_fade = (c < 0.90) ? 1.0 : (1.0 - (c - 0.90) / 0.10);\n"
    "        float beam = beam_y * beam_x * spark_fade * (0.45 + 0.55 * smoothstep(0.20, 0.75, c));\n"
    "        if (beam > 0.005) acc = over_straight(acc, mix(u_tier3, vec3(1.0), 0.55), clamp(beam, 0.0, 1.0));\n"
    "    }\n"
    "    if (u_blackout_full > 0.005) {\n"
    "        float scan = (mod(floor(p.y), 3.0) < 0.5) ? 1.0 : 0.96;\n"
    "        acc = over_straight(acc, vec3(0.0), clamp(u_blackout_full * scan, 0.0, 1.0));\n"
    "    }\n"
    "    float d = length(p - u_res * 0.5);\n"
    "    float rad = length(u_res);\n"
    "    float vt = clamp((d - rad * 0.30) / (rad * 0.32), 0.0, 1.0);\n"
    "    float va = vt * 0.85 * u_vig_alpha * (1.0 - u_blackout_full);\n"
    "    if (va > 0.001) acc = over_straight(acc, vec3(0.0), va);\n"
    "    fragColor = acc;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), NULL, log);
        fprintf(stderr, "matrix-wallpaper: GLSL compile error: %s\n", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint link_program(const char *vs_src, const char *fs_src) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    if (!vs) return 0;
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!fs) { glDeleteShader(vs); return 0; }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        fprintf(stderr, "matrix-wallpaper: GLSL link error: %s\n", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

static bool gpu_make_utility_current(struct gpu_state *gpu) {
    EGLSurface surf = gpu->has_surfaceless ? EGL_NO_SURFACE : gpu->dummy_surface;
    return eglMakeCurrent(gpu->display, surf, surf, gpu->context) == EGL_TRUE;
}

static void gpu_upload_glyph_atlas(struct gpu_state *gpu) {
    if (!gpu->initialized) return;
    if (!gpu_make_utility_current(gpu)) return;

    uint8_t *rgba = calloc((size_t)ATLAS_W * (size_t)ATLAS_H, 4);
    if (!rgba) return;

    for (int tier = 0; tier < 5; tier++) {
        for (int i = 0; i < NUM_GLYPHS; i++) {
            int slot = tier * NUM_GLYPHS + i;
            int col = slot % ATLAS_COLS;
            int row = slot / ATLAS_COLS;
            int ox = col * ATLAS_CELL + ATLAS_PAD;
            int oy = row * ATLAS_CELL + ATLAS_PAD;
            const struct sprite_info *si = &g_sprites[tier][i];
            if (!si->pixels) continue;
            for (int y = 0; y < SPRITE_SIZE; y++) {
                const uint32_t *srow = si->pixels + y * si->stride_px;
                uint8_t *drow = rgba + ((size_t)(oy + y) * ATLAS_W + (size_t)ox) * 4;
                for (int x = 0; x < SPRITE_SIZE; x++) {
                    uint32_t p = srow[x];
                    drow[x * 4 + 0] = (uint8_t)((p >> 16) & 0xFF);
                    drow[x * 4 + 1] = (uint8_t)((p >> 8) & 0xFF);
                    drow[x * 4 + 2] = (uint8_t)(p & 0xFF);
                    drow[x * 4 + 3] = (uint8_t)((p >> 24) & 0xFF);
                }
            }
        }
    }

    if (!gpu->atlas_tex) glGenTextures(1, &gpu->atlas_tex);
    glBindTexture(GL_TEXTURE_2D, gpu->atlas_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 2);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ATLAS_W, ATLAS_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glGenerateMipmap(GL_TEXTURE_2D);
    free(rgba);
}

static void destroy_gpu(struct gpu_state *gpu) {
    if (!gpu->initialized) return;
    if (gpu->display != EGL_NO_DISPLAY) {
        if (gpu->context != EGL_NO_CONTEXT && gpu_make_utility_current(gpu)) {
            if (gpu->atlas_tex)      glDeleteTextures(1, &gpu->atlas_tex);
            glDeleteBuffers(VBO_RING_LEN, gpu->sprite_vbos);
            if (gpu->sprite_vao)     glDeleteVertexArrays(1, &gpu->sprite_vao);
            glDeleteBuffers(VBO_RING_LEN, gpu->cloud_vbos);
            if (gpu->cloud_vao)      glDeleteVertexArrays(1, &gpu->cloud_vao);
            if (gpu->empty_vao)      glDeleteVertexArrays(1, &gpu->empty_vao);
            if (gpu->bg_prog)        glDeleteProgram(gpu->bg_prog);
            if (gpu->sprite_prog)    glDeleteProgram(gpu->sprite_prog);
            if (gpu->cloud_prog)     glDeleteProgram(gpu->cloud_prog);
            if (gpu->whisper_prog)   glDeleteProgram(gpu->whisper_prog);
            if (gpu->post_prog)      glDeleteProgram(gpu->post_prog);
        }
        eglMakeCurrent(gpu->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (gpu->dummy_surface != EGL_NO_SURFACE) eglDestroySurface(gpu->display, gpu->dummy_surface);
        if (gpu->context != EGL_NO_CONTEXT) eglDestroyContext(gpu->display, gpu->context);
        eglTerminate(gpu->display);
    }
    free(gpu->spr_gpu_buf);
    free(gpu->cl_gpu_buf);
    free(gpu->tex_upload_buf);
    memset(gpu, 0, sizeof(*gpu));
}

static bool init_gpu(struct app_state *app) {
    struct gpu_state *gpu = &app->gpu;
    memset(gpu, 0, sizeof(*gpu));
    gpu->display = EGL_NO_DISPLAY;
    gpu->context = EGL_NO_CONTEXT;
    gpu->dummy_surface = EGL_NO_SURFACE;

    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get_platform_display) {
        gpu->display = get_platform_display(EGL_PLATFORM_WAYLAND_KHR, app->display, NULL);
    }
    if (gpu->display == EGL_NO_DISPLAY) {
        gpu->display = eglGetDisplay((EGLNativeDisplayType)app->display);
    }
    if (gpu->display == EGL_NO_DISPLAY) {
        fprintf(stderr, "matrix-wallpaper: EGL display unavailable, falling back to CPU\n");
        return false;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(gpu->display, &major, &minor)) return false;
    if (!eglBindAPI(EGL_OPENGL_ES_API)) { eglTerminate(gpu->display); return false; }

    const char *exts = eglQueryString(gpu->display, EGL_EXTENSIONS);
    gpu->has_surfaceless = (exts && strstr(exts, "EGL_KHR_surfaceless_context") != NULL);

    /* Request 24-bit hardware depth buffer (fallback 16-bit) for true 3D city occlusion */
    EGLint surf_bits = EGL_WINDOW_BIT | (gpu->has_surfaceless ? 0 : EGL_PBUFFER_BIT);
    EGLint cfg_candidates[3][17] = {
        { EGL_SURFACE_TYPE, surf_bits, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
          EGL_DEPTH_SIZE, 24, EGL_NONE },
        { EGL_SURFACE_TYPE, surf_bits, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
          EGL_DEPTH_SIZE, 24, EGL_NONE },
        { EGL_SURFACE_TYPE, surf_bits, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
          EGL_DEPTH_SIZE, 16, EGL_NONE },
    };
    EGLint num_cfg = 0;
    for (int c = 0; c < 3 && num_cfg < 1; c++) {
        eglChooseConfig(gpu->display, cfg_candidates[c], &gpu->config, 1, &num_cfg);
    }
    if (num_cfg < 1) {
        fprintf(stderr, "matrix-wallpaper: no depth-buffered GLES3 EGL config found, falling back to CPU\n");
        eglTerminate(gpu->display);
        return false;
    }

    EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    gpu->context = eglCreateContext(gpu->display, gpu->config, EGL_NO_CONTEXT, ctx_attribs);
    if (gpu->context == EGL_NO_CONTEXT) { eglTerminate(gpu->display); return false; }

    if (!gpu->has_surfaceless) {
        EGLint pb_attribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        gpu->dummy_surface = eglCreatePbufferSurface(gpu->display, gpu->config, pb_attribs);
        if (gpu->dummy_surface == EGL_NO_SURFACE) {
            eglDestroyContext(gpu->display, gpu->context);
            eglTerminate(gpu->display);
            return false;
        }
    }

    if (!gpu_make_utility_current(gpu)) { destroy_gpu(gpu); return false; }

    const char *gl_vendor   = (const char *)glGetString(GL_VENDOR);
    const char *gl_renderer = (const char *)glGetString(GL_RENDERER);
    const char *gl_version  = (const char *)glGetString(GL_VERSION);
    fprintf(stderr, "matrix-wallpaper: GPU backend active — EGL %d.%d | %s | %s | %s\n",
            major, minor,
            gl_vendor ? gl_vendor : "?",
            gl_renderer ? gl_renderer : "?",
            gl_version ? gl_version : "?");

    if (g_renderer_pref == RENDERER_AUTO && gl_renderer &&
        (strstr(gl_renderer, "llvmpipe") || strstr(gl_renderer, "softpipe") || strstr(gl_renderer, "swrast"))) {
        fprintf(stderr, "matrix-wallpaper: software GL (%s) detected — using all-core CPU backend\n", gl_renderer);
        gpu->initialized = true;
        destroy_gpu(gpu);
        return false;
    }

    gpu->bg_prog      = link_program(VS_FULLSCREEN, FS_BG);
    gpu->sprite_prog  = link_program(VS_SPRITE,     FS_SPRITE);
    gpu->cloud_prog   = link_program(VS_CLOUD,      FS_CLOUD);
    gpu->whisper_prog = link_program(VS_WHISPER,    FS_WHISPER);
    gpu->post_prog    = link_program(VS_FULLSCREEN, FS_POST);
    if (!gpu->bg_prog || !gpu->sprite_prog || !gpu->cloud_prog || !gpu->whisper_prog || !gpu->post_prog) {
        gpu->initialized = true;
        destroy_gpu(gpu);
        return false;
    }

    gpu->bg_u_res     = glGetUniformLocation(gpu->bg_prog, "u_res");
    gpu->bg_u_void_c  = glGetUniformLocation(gpu->bg_prog, "u_void_c");
    gpu->bg_u_void_m  = glGetUniformLocation(gpu->bg_prog, "u_void_m");
    gpu->bg_u_void_e  = glGetUniformLocation(gpu->bg_prog, "u_void_e");
    gpu->bg_u_halo    = glGetUniformLocation(gpu->bg_prog, "u_halo");
    gpu->bg_u_primary = glGetUniformLocation(gpu->bg_prog, "u_primary");
    gpu->bg_u_bright  = glGetUniformLocation(gpu->bg_prog, "u_bright");
    gpu->bg_u_glitch  = glGetUniformLocation(gpu->bg_prog, "u_glitch");
    gpu->bg_u_time    = glGetUniformLocation(gpu->bg_prog, "u_time");
    gpu->bg_u_yaw       = glGetUniformLocation(gpu->bg_prog, "u_yaw");
    gpu->bg_u_pitch     = glGetUniformLocation(gpu->bg_prog, "u_pitch");
    gpu->bg_u_roll      = glGetUniformLocation(gpu->bg_prog, "u_roll");
    gpu->bg_u_wormhole  = glGetUniformLocation(gpu->bg_prog, "u_wormhole");
    gpu->bg_u_wh_center = glGetUniformLocation(gpu->bg_prog, "u_wh_center");
    gpu->bg_u_wh_spin   = glGetUniformLocation(gpu->bg_prog, "u_wh_spin");

    gpu->spr_u_res     = glGetUniformLocation(gpu->sprite_prog, "u_res");
    gpu->spr_u_uv_span = glGetUniformLocation(gpu->sprite_prog, "u_uv_span");
    gpu->spr_u_tex     = glGetUniformLocation(gpu->sprite_prog, "u_tex");

    gpu->cl_u_res      = glGetUniformLocation(gpu->cloud_prog, "u_res");
    gpu->cl_u_time     = glGetUniformLocation(gpu->cloud_prog, "u_time");
    gpu->cl_u_c_top    = glGetUniformLocation(gpu->cloud_prog, "u_c_top");
    gpu->cl_u_c_mid    = glGetUniformLocation(gpu->cloud_prog, "u_c_mid");
    gpu->cl_u_c_bot    = glGetUniformLocation(gpu->cloud_prog, "u_c_bot");
    gpu->cl_u_c_glitch = glGetUniformLocation(gpu->cloud_prog, "u_c_glitch");

    gpu->wh_u_res   = glGetUniformLocation(gpu->whisper_prog, "u_res");
    gpu->wh_u_rect  = glGetUniformLocation(gpu->whisper_prog, "u_rect");
    gpu->wh_u_alpha = glGetUniformLocation(gpu->whisper_prog, "u_alpha");
    gpu->wh_u_tex   = glGetUniformLocation(gpu->whisper_prog, "u_tex");

    gpu->post_u_res        = glGetUniformLocation(gpu->post_prog, "u_res");
    gpu->post_u_void_e     = glGetUniformLocation(gpu->post_prog, "u_void_e");
    gpu->post_u_tier4      = glGetUniformLocation(gpu->post_prog, "u_tier4");
    gpu->post_u_tier3      = glGetUniformLocation(gpu->post_prog, "u_tier3");
    gpu->post_u_halo       = glGetUniformLocation(gpu->post_prog, "u_halo");
    gpu->post_u_primary    = glGetUniformLocation(gpu->post_prog, "u_primary");
    gpu->post_u_glitch     = glGetUniformLocation(gpu->post_prog, "u_glitch");
    gpu->post_u_blackout   = glGetUniformLocation(gpu->post_prog, "u_blackout");
    gpu->post_u_slice_y    = glGetUniformLocation(gpu->post_prog, "u_slice_y");
    gpu->post_u_slice_h    = glGetUniformLocation(gpu->post_prog, "u_slice_h");
    gpu->post_u_tide_alpha = glGetUniformLocation(gpu->post_prog, "u_tide_alpha");
    gpu->post_u_vig_alpha     = glGetUniformLocation(gpu->post_prog, "u_vig_alpha");
    gpu->post_u_cloud_veil    = glGetUniformLocation(gpu->post_prog, "u_cloud_veil");
    gpu->post_u_cloud_tint    = glGetUniformLocation(gpu->post_prog, "u_cloud_tint");
    gpu->post_u_time          = glGetUniformLocation(gpu->post_prog, "u_time");
    gpu->post_u_crash         = glGetUniformLocation(gpu->post_prog, "u_crash");
    gpu->post_u_crt_collapse  = glGetUniformLocation(gpu->post_prog, "u_crt_collapse");
    gpu->post_u_flash         = glGetUniformLocation(gpu->post_prog, "u_flash");
    gpu->post_u_blackout_full = glGetUniformLocation(gpu->post_prog, "u_blackout_full");

    glGenVertexArrays(1, &gpu->empty_vao);
    glGenVertexArrays(1, &gpu->sprite_vao);
    glGenBuffers(VBO_RING_LEN, gpu->sprite_vbos);
    glGenVertexArrays(1, &gpu->cloud_vao);
    glGenBuffers(VBO_RING_LEN, gpu->cloud_vbos);
    gpu->vbo_ring_idx = 0;

    gpu->spr_gpu_buf = malloc(MAX_SPRITE_INST * sizeof(struct gpu_sprite_vertex_inst));
    gpu->cl_gpu_buf  = malloc(MAX_CLOUD_PUFFS * sizeof(struct gpu_cloud_vertex_inst));
    if (!gpu->spr_gpu_buf || !gpu->cl_gpu_buf) {
        gpu->initialized = true;
        destroy_gpu(gpu);
        return false;
    }

    /* Pre-allocate fixed 3-slot VBO rings ONCE -> ZERO per-frame GPU allocation/orphaning churn! */
    glBindVertexArray(gpu->sprite_vao);
    for (int r = 0; r < VBO_RING_LEN; r++) {
        glBindBuffer(GL_ARRAY_BUFFER, gpu->sprite_vbos[r]);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(MAX_SPRITE_INST * sizeof(struct gpu_sprite_vertex_inst)), NULL, GL_DYNAMIC_DRAW);
    }
    glBindBuffer(GL_ARRAY_BUFFER, gpu->sprite_vbos[0]);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_sprite_vertex_inst), (void *)0);
    glVertexAttribDivisor(0, 1);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_sprite_vertex_inst), (void *)(4 * sizeof(float)));
    glVertexAttribDivisor(1, 1);

    glBindVertexArray(gpu->cloud_vao);
    for (int r = 0; r < VBO_RING_LEN; r++) {
        glBindBuffer(GL_ARRAY_BUFFER, gpu->cloud_vbos[r]);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(MAX_CLOUD_PUFFS * sizeof(struct gpu_cloud_vertex_inst)), NULL, GL_DYNAMIC_DRAW);
    }
    glBindBuffer(GL_ARRAY_BUFFER, gpu->cloud_vbos[0]);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_cloud_vertex_inst), (void *)0);
    glVertexAttribDivisor(0, 1);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_cloud_vertex_inst), (void *)(4 * sizeof(float)));
    glVertexAttribDivisor(1, 1);
    glBindVertexArray(0);

    gpu->initialized = true;
    gpu_upload_glyph_atlas(gpu);
    return true;
}

static void destroy_output_gpu(struct app_state *app, struct output_state *out) {
    struct gpu_state *gpu = &app->gpu;
    if (gpu->initialized) {
        if ((out->whisper_tex || out->reboot_tex) && gpu_make_utility_current(gpu)) {
            if (out->whisper_tex) { glDeleteTextures(1, &out->whisper_tex); out->whisper_tex = 0; }
            if (out->reboot_tex)  { glDeleteTextures(1, &out->reboot_tex);  out->reboot_tex = 0;  }
        }
        if (out->egl_surface != EGL_NO_SURFACE && out->egl_surface != NULL) {
            if (eglGetCurrentSurface(EGL_DRAW) == out->egl_surface) {
                eglMakeCurrent(gpu->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            eglDestroySurface(gpu->display, out->egl_surface);
            out->egl_surface = EGL_NO_SURFACE;
        }
    }
    if (out->egl_window) {
        wl_egl_window_destroy(out->egl_window);
        out->egl_window = NULL;
    }
}

static bool init_output_gpu(struct app_state *app, struct output_state *out, int width, int height) {
    struct gpu_state *gpu = &app->gpu;
    if (out->egl_window && out->egl_surface != EGL_NO_SURFACE && out->egl_surface != NULL) {
        if (out->width != width || out->height != height) {
            wl_egl_window_resize(out->egl_window, width, height, 0, 0);
            out->width = width;
            out->height = height;
        }
        return true;
    }
    out->width = width;
    out->height = height;
    out->egl_window = wl_egl_window_create(out->surface, width, height);
    if (!out->egl_window) return false;
    out->egl_surface = eglCreateWindowSurface(gpu->display, gpu->config,
                                              (EGLNativeWindowType)out->egl_window, NULL);
    if (out->egl_surface == EGL_NO_SURFACE) {
        wl_egl_window_destroy(out->egl_window);
        out->egl_window = NULL;
        return false;
    }
    if (eglMakeCurrent(gpu->display, out->egl_surface, out->egl_surface, gpu->context)) {
        eglSwapInterval(gpu->display, 0);
    }
    return true;
}

static void gpu_draw_sprite_slice(struct gpu_state *gpu, GLuint vbo, int w, int h, size_t start, size_t count) {
    if (count == 0) return;
    glUseProgram(gpu->sprite_prog);
    glUniform2f(gpu->spr_u_res, (float)w, (float)h);
    glUniform2f(gpu->spr_u_uv_span, (float)SPRITE_SIZE / (float)ATLAS_W, (float)SPRITE_SIZE / (float)ATLAS_H);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gpu->atlas_tex);
    glUniform1i(gpu->spr_u_tex, 0);
    glBindVertexArray(gpu->sprite_vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    size_t off = start * sizeof(struct gpu_sprite_vertex_inst);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_sprite_vertex_inst), (void *)off);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_sprite_vertex_inst), (void *)(off + 4 * sizeof(float)));
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, (GLsizei)count);
}

static void gpu_draw_cloud_slice(struct gpu_state *gpu, GLuint vbo, int w, int h, double elapsed, size_t start, size_t count) {
    if (count == 0) return;
    glUseProgram(gpu->cloud_prog);
    glUniform2f(gpu->cl_u_res, (float)w, (float)h);
    glUniform1f(gpu->cl_u_time, (float)elapsed);
    glUniform3f(gpu->cl_u_c_top,    (float)g_theme.tier[3][0], (float)g_theme.tier[3][1], (float)g_theme.tier[3][2]);
    glUniform3f(gpu->cl_u_c_mid,    (float)g_theme.tier[2][0], (float)g_theme.tier[2][1], (float)g_theme.tier[2][2]);
    glUniform3f(gpu->cl_u_c_bot,    (float)g_theme.void_c[0],  (float)g_theme.void_c[1],  (float)g_theme.void_c[2]);
    glUniform3f(gpu->cl_u_c_glitch, (float)g_theme.tier[4][0], (float)g_theme.tier[4][1], (float)g_theme.tier[4][2]);
    glBindVertexArray(gpu->cloud_vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    size_t off = start * sizeof(struct gpu_cloud_vertex_inst);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_cloud_vertex_inst), (void *)off);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct gpu_cloud_vertex_inst), (void *)(off + 4 * sizeof(float)));
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, (GLsizei)count);
}

static const struct wl_callback_listener frame_cb_listener;

static void render_output_gpu(struct app_state *app, struct output_state *out, bool arm_frame_cb) {
    struct gpu_state *gpu = &app->gpu;
    if (!out->egl_surface || out->egl_surface == EGL_NO_SURFACE) return;
    if (!eglMakeCurrent(gpu->display, out->egl_surface, out->egl_surface, gpu->context)) return;

    if (out->whisper.active && out->whisper.dirty_tex) {
        bake_whisper_surface(out);
    }
    if (out->scene.show_reboot_ui && out->scene.reboot_ui_stage > 0) {
        bake_reboot_ui_surface(out, out->scene.reboot_ui_stage);
    }

    const struct frame_scene *sc = &out->scene;
    int w = out->width, h = out->height;
    glViewport(0, 0, w, h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);

    /* 1. Detailed Cyber-Cosmic Night Sky: view-locked stars, animated FBM aurora, searchlights & canyon abyss */
    glDisable(GL_BLEND);
    glUseProgram(gpu->bg_prog);
    glUniform2f(gpu->bg_u_res, (float)w, (float)h);
    glUniform3f(gpu->bg_u_void_c,  (float)g_theme.void_c[0],  (float)g_theme.void_c[1],  (float)g_theme.void_c[2]);
    glUniform3f(gpu->bg_u_void_m,  (float)g_theme.void_m[0],  (float)g_theme.void_m[1],  (float)g_theme.void_m[2]);
    glUniform3f(gpu->bg_u_void_e,  (float)g_theme.void_e[0],  (float)g_theme.void_e[1],  (float)g_theme.void_e[2]);
    glUniform3f(gpu->bg_u_halo,    (float)g_theme.halo[0],    (float)g_theme.halo[1],    (float)g_theme.halo[2]);
    glUniform3f(gpu->bg_u_primary, (float)g_theme.tier[2][0], (float)g_theme.tier[2][1], (float)g_theme.tier[2][2]);
    glUniform3f(gpu->bg_u_bright,  (float)g_theme.tier[3][0], (float)g_theme.tier[3][1], (float)g_theme.tier[3][2]);
    glUniform3f(gpu->bg_u_glitch,  (float)g_theme.tier[4][0], (float)g_theme.tier[4][1], (float)g_theme.tier[4][2]);
    glUniform1f(gpu->bg_u_time,  (float)out->elapsed);
    glUniform1f(gpu->bg_u_yaw,      (float)sc->yaw);
    glUniform1f(gpu->bg_u_pitch,    (float)sc->pitch);
    glUniform2f(gpu->bg_u_roll,     (float)sc->cr_rol, (float)sc->sr_rol);
    glUniform1f(gpu->bg_u_wormhole, (float)sc->wormhole_alpha);
    glUniform2f(gpu->bg_u_wh_center,(float)(sc->wormhole_bend_x * 0.22),
                (float)(sc->wormhole_screen_y_off + sc->wormhole_bend_y * 0.22));
    glUniform1f(gpu->bg_u_wh_spin,  (float)sc->wormhole_spin);
    glBindVertexArray(gpu->empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    /* 2. Upload O(N) depth-sorted pure-glyph sprites + clouds into persistent 3-slot VBO ring (ZERO per-frame alloc!) */
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    gpu->vbo_ring_idx = (gpu->vbo_ring_idx + 1) % VBO_RING_LEN;
    GLuint cur_spr_vbo = gpu->sprite_vbos[gpu->vbo_ring_idx];
    GLuint cur_cl_vbo  = gpu->cloud_vbos[gpu->vbo_ring_idx];

    size_t n_spr = out->assembled_sprite_count;
    if (n_spr > 0) {
        for (size_t i = 0; i < n_spr; i++) {
            const struct sprite_inst *s = &out->sorted_sprites[i];
            struct gpu_sprite_vertex_inst *g = &gpu->spr_gpu_buf[i];
            g->sx = s->sx; g->sy = s->sy; g->px_size = s->px_size; g->alpha = s->alpha;
            g->u0 = s->u0; g->v0 = s->v0; g->ndc_z = 0.0f; g->pad = 0.0f;
        }
        glBindBuffer(GL_ARRAY_BUFFER, cur_spr_vbo);
        glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(n_spr * sizeof(struct gpu_sprite_vertex_inst)), gpu->spr_gpu_buf);
    }

    size_t n_cl = out->assembled_cloud_count;
    size_t cl_far_end = 0, cl_mid_end = 0;
    if (n_cl > 0) {
        for (size_t i = 0; i < n_cl; i++) {
            const struct cloud_inst *c = &out->assembled_clouds[i];
            struct gpu_cloud_vertex_inst *gc = &gpu->cl_gpu_buf[i];
            gc->sx = c->sx; gc->sy = c->sy; gc->px_radius = c->px_radius; gc->alpha = c->alpha;
            gc->ndc_z = 0.0f; gc->seed = c->seed; gc->tint_mix = c->tint_mix; gc->pad = 0.0f;
            if (c->cam_z > 14.0f) cl_far_end = i + 1;
            if (c->cam_z > 4.2f)  cl_mid_end = i + 1;
        }
        if (cl_mid_end < cl_far_end) cl_mid_end = cl_far_end;
        glBindBuffer(GL_ARRAY_BUFFER, cur_cl_vbo);
        glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(n_cl * sizeof(struct gpu_cloud_vertex_inst)), gpu->cl_gpu_buf);
    }

    /* 3. Back-to-front depth-interleaved pure-glyph skyscrapers, rain, faces & gradient clouds (ZERO blocks!) */
    gpu_draw_cloud_slice(gpu, cur_cl_vbo, w, h, out->elapsed, 0, cl_far_end);
    gpu_draw_sprite_slice(gpu, cur_spr_vbo, w, h, 0, out->depth_split_far);
    gpu_draw_cloud_slice(gpu, cur_cl_vbo, w, h, out->elapsed, cl_far_end, cl_mid_end - cl_far_end);
    gpu_draw_sprite_slice(gpu, cur_spr_vbo, w, h, out->depth_split_far, out->depth_split_near - out->depth_split_far);
    gpu_draw_sprite_slice(gpu, cur_spr_vbo, w, h, out->depth_split_near, n_spr - out->depth_split_near);
    gpu_draw_cloud_slice(gpu, cur_cl_vbo, w, h, out->elapsed, cl_mid_end, n_cl - cl_mid_end);

    /* 4. Screen-space Whispers + Post pass (cloud immersion veil, glitches, tide, heartbeat vignette) */

    if (sc->show_whisper && out->whisper_tex && out->whisper_tex_w > 0 && out->whisper_tex_h > 0) {
        glUseProgram(gpu->whisper_prog);
        glUniform2f(gpu->wh_u_res, (float)w, (float)h);
        glUniform4f(gpu->wh_u_rect, (float)sc->whisper_x, (float)sc->whisper_y,
                    (float)out->whisper_tex_w, (float)out->whisper_tex_h);
        glUniform1f(gpu->wh_u_alpha, (float)sc->whisper_alpha);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, out->whisper_tex);
        glUniform1i(gpu->wh_u_tex, 0);
        glBindVertexArray(gpu->empty_vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    glUseProgram(gpu->post_prog);
    glUniform2f(gpu->post_u_res, (float)w, (float)h);
    glUniform3f(gpu->post_u_void_e,  (float)g_theme.void_e[0],  (float)g_theme.void_e[1],  (float)g_theme.void_e[2]);
    glUniform3f(gpu->post_u_tier4,   (float)g_theme.tier[4][0], (float)g_theme.tier[4][1], (float)g_theme.tier[4][2]);
    glUniform3f(gpu->post_u_tier3,   (float)g_theme.tier[3][0], (float)g_theme.tier[3][1], (float)g_theme.tier[3][2]);
    glUniform3f(gpu->post_u_halo,    (float)g_theme.halo[0],    (float)g_theme.halo[1],    (float)g_theme.halo[2]);
    glUniform3f(gpu->post_u_primary, (float)g_theme.tier[2][0], (float)g_theme.tier[2][1], (float)g_theme.tier[2][2]);
    glUniform1f(gpu->post_u_glitch,     sc->glitching ? 1.0f : 0.0f);
    glUniform1f(gpu->post_u_blackout,   out->glitch.blackout ? 1.0f : 0.0f);
    glUniform1f(gpu->post_u_slice_y,    (float)out->glitch.slice_y);
    glUniform1f(gpu->post_u_slice_h,    (float)out->glitch.slice_h);
    glUniform1f(gpu->post_u_tide_alpha, (float)sc->tide_alpha);
    glUniform1f(gpu->post_u_vig_alpha,     (float)sc->vig_alpha);
    glUniform1f(gpu->post_u_cloud_veil,    (float)sc->cloud_immersion);
    glUniform1f(gpu->post_u_cloud_tint,    (float)sc->cloud_tint_mix);
    glUniform1f(gpu->post_u_time,          (float)out->elapsed);
    glUniform1f(gpu->post_u_crash,         (float)sc->crash_severity);
    glUniform1f(gpu->post_u_crt_collapse,  (float)sc->crt_collapse);
    glUniform1f(gpu->post_u_flash,         (float)sc->flash_alpha);
    glUniform1f(gpu->post_u_blackout_full, (float)sc->blackout_alpha);
    glBindVertexArray(gpu->empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    /* 5. Crisp Crash Panic / BIOS Hard Reboot console overlay drawn cleanly ON TOP of blackout */
    if (sc->show_reboot_ui && out->reboot_tex && out->reboot_tex_w > 0 && out->reboot_tex_h > 0 &&
        sc->reboot_ui_alpha > 0.01) {
        bool is_panic = (sc->reboot_ui_stage < 10);
        float rx = is_panic ? ((float)(w - out->reboot_tex_w) * 0.5f) : ((float)w * 0.07f);
        float ry = is_panic ? ((float)h * 0.14f) : ((float)h * 0.12f);
        if (is_panic && sc->crash_severity > 0.25) {
            rx += (float)(((int)(hash32(sc->tear_tick * 313u) % 21u) - 10) * sc->crash_severity);
        }
        glUseProgram(gpu->whisper_prog);
        glUniform2f(gpu->wh_u_res, (float)w, (float)h);
        glUniform4f(gpu->wh_u_rect, rx, ry, (float)out->reboot_tex_w, (float)out->reboot_tex_h);
        glUniform1f(gpu->wh_u_alpha, (float)sc->reboot_ui_alpha);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, out->reboot_tex);
        glUniform1i(gpu->wh_u_tex, 0);
        glBindVertexArray(gpu->empty_vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    if (out->frame_cb) { wl_callback_destroy(out->frame_cb); out->frame_cb = NULL; }
    if (arm_frame_cb) {
        out->frame_cb = wl_surface_frame(out->surface);
        wl_callback_add_listener(out->frame_cb, &frame_cb_listener, out);
        out->frame_ready = false;
    } else {
        out->frame_ready = true;
    }

    eglSwapBuffers(gpu->display, out->egl_surface);
    out->last_commit_ns = now_ns();
}
#endif /* HAVE_EGL_GLES */

/* ============================================================================
 * FRAME PACING, STATS & WAYLAND PROTOCOL LIFECYCLE
 * ============================================================================ */

static void frame_cb_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)time;
    struct output_state *out = data;
    if (out->frame_cb == cb) out->frame_cb = NULL;
    wl_callback_destroy(cb);
    out->frame_ready = true;
}

static const struct wl_callback_listener frame_cb_listener = {
    .done = frame_cb_done,
};

static bool refresh_battery_status(int64_t t_ns) {
    if (g_last_power_check_ns != 0 && (t_ns - g_last_power_check_ns) < 10000000000LL) {
        return g_on_battery;
    }
    g_last_power_check_ns = t_ns;
    const char *ac_paths[] = {
        "/sys/class/power_supply/AC/online",
        "/sys/class/power_supply/AC0/online",
        "/sys/class/power_supply/ACAD/online",
        "/sys/class/power_supply/ADP0/online",
        "/sys/class/power_supply/ADP1/online",
        "/sys/class/power_supply/Mains/online",
    };
    bool found_ac = false;
    bool ac_online = false;
    for (size_t i = 0; i < sizeof(ac_paths) / sizeof(ac_paths[0]); i++) {
        FILE *f = fopen(ac_paths[i], "r");
        if (f) {
            found_ac = true;
            int v = 1;
            if (fscanf(f, "%d", &v) == 1 && v != 0) ac_online = true;
            fclose(f);
            if (ac_online) break;
        }
    }
    g_on_battery = found_ac && !ac_online;
    return g_on_battery;
}

static int64_t output_target_period_ns(const struct output_state *out) {
    int eff_ms = g_frame_ms;
    if (!g_use_gpu && g_cli_frame_ms < 0 && eff_ms < CPU_AUTO_FRAME_MS) {
        eff_ms = CPU_AUTO_FRAME_MS;
    }
    /* On laptop battery, smoothly pace at 30 FPS unless user explicitly forced --fps */
    if (g_on_battery && g_cli_frame_ms < 0 && eff_ms < 33) {
        eff_ms = 33;
    }
    if (eff_ms <= 0) return 0;
    double hz = (out->refresh_mhz > 1000) ? ((double)out->refresh_mhz / 1000.0) : 60.0;
    int div = (int)llround(hz * (double)eff_ms / 1000.0);
    if (div < 1) div = 1;
    if (div == 1) return 0;
    return (int64_t)llround((double)div * 1e9 / hz);
}

static void record_output_stats(struct output_state *out, int64_t t_ns) {
    if (!g_log_stats) return;
    struct output_stats *st = &out->stats;
    if (st->window_start_ns == 0) {
        st->window_start_ns = t_ns;
        st->last_present_ns = t_ns;
        st->min_dt_ms = 1e9;
        st->max_dt_ms = 0.0;
        st->sum_dt_ms = 0.0;
        st->frames = 0;
        st->hitch_count = 0;
        return;
    }
    double dt_ms = (double)(t_ns - st->last_present_ns) * 1e-6;
    st->last_present_ns = t_ns;
    st->frames++;
    if (dt_ms < st->min_dt_ms) st->min_dt_ms = dt_ms;
    if (dt_ms > st->max_dt_ms) st->max_dt_ms = dt_ms;
    st->sum_dt_ms += dt_ms;

    int64_t period_ns = output_target_period_ns(out);
    double expected_ms = (period_ns > 0)
        ? ((double)period_ns * 1e-6)
        : (1000.0 / ((out->refresh_mhz > 1000) ? ((double)out->refresh_mhz / 1000.0) : 60.0));
    if (dt_ms > expected_ms * 1.65) st->hitch_count++;

    double win_s = (double)(t_ns - st->window_start_ns) * 1e-9;
    if (win_s >= 3.0 && st->frames > 0) {
        double fps = (double)st->frames / win_s;
        double avg = st->sum_dt_ms / (double)st->frames;
        fprintf(stderr,
                "matrix-wallpaper [stats/%s %dT]: output %u (%dx%d @ %.1fHz) | %.1f FPS | dt min/avg/max = %.2f/%.2f/%.2f ms | sprites=%zu clouds=%zu | hitches=%llu\n",
                g_use_gpu ? "GPU+AllCore" : "CPU-AllCore",
                g_pool.num_workers,
                out->global_name, out->width, out->height,
                (out->refresh_mhz > 1000 ? out->refresh_mhz / 1000.0 : 60.0),
                fps, st->min_dt_ms, avg, st->max_dt_ms,
                out->assembled_sprite_count, out->assembled_cloud_count,
                (unsigned long long)st->hitch_count);
        st->window_start_ns = t_ns;
        st->min_dt_ms = 1e9;
        st->max_dt_ms = 0.0;
        st->sum_dt_ms = 0.0;
        st->frames = 0;
        st->hitch_count = 0;
    }
}

static void set_surface_opaque(struct app_state *app, struct output_state *out, int width, int height) {
    if (!app->compositor || !out->surface || width <= 0 || height <= 0) return;
    struct wl_region *opaque = wl_compositor_create_region(app->compositor);
    wl_region_add(opaque, 0, 0, width, height);
    wl_surface_set_opaque_region(out->surface, opaque);
    wl_region_destroy(opaque);
}

static void mark_output_wake(struct output_state *out) {
    if (!out->configured || !out->surface) return;
    if (!g_paused && out->frame_cb && out->last_commit_ns > 0 &&
        (now_ns() - out->last_commit_ns) < 500000000LL) {
        return;
    }
    out->needs_redraw = true;
    out->frame_ready = true;
}

static void surface_enter(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)surface; (void)output;
    struct output_state *out = data;
    fprintf(stderr, "matrix-wallpaper: output %u surface_enter\n", out->global_name);
    mark_output_wake(out);
}

static void surface_leave(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)surface; (void)output;
    struct output_state *out = data;
    fprintf(stderr, "matrix-wallpaper: output %u surface_leave\n", out->global_name);
}

static const struct wl_surface_listener surface_listener = {
    .enter = surface_enter,
    .leave = surface_leave,
};

static void output_geometry(void *data, struct wl_output *wl_output,
                            int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make, const char *model, int32_t transform) {
    (void)data; (void)wl_output; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *wl_output,
                        uint32_t flags, int32_t width, int32_t height, int32_t refresh) {
    (void)wl_output; (void)width; (void)height;
    struct output_state *out = data;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && refresh > 0 && out->refresh_mhz != refresh) {
        out->refresh_mhz = refresh;
        fprintf(stderr, "matrix-wallpaper: output %u mode %dx%d @ %.3f Hz\n",
                out->global_name, width, height, refresh / 1000.0);
    }
}

static void output_scale(void *data, struct wl_output *wl_output, int32_t factor) {
    (void)data; (void)wl_output; (void)factor;
}

static void output_done(void *data, struct wl_output *wl_output) {
    (void)wl_output;
    mark_output_wake((struct output_state *)data);
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

static void layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                                    uint32_t serial, uint32_t width, uint32_t height) {
    struct output_state *out = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    fprintf(stderr, "matrix-wallpaper: output %u configure %ux%u (%.1f Hz, %s)\n",
            out->global_name, width, height,
            (out->refresh_mhz > 0 ? out->refresh_mhz / 1000.0 : 60.0),
            g_use_gpu ? "GPU+AllCore" : "CPU-AllCore");
    if (width > 0 && height > 0) {
        init_output_scene_state(out);
        set_surface_opaque(&g_app, out, (int)width, (int)height);
        bool ok = true;
#ifdef HAVE_EGL_GLES
        if (g_use_gpu) {
            ok = init_output_gpu(&g_app, out, (int)width, (int)height);
            if (!ok) {
                fprintf(stderr, "matrix-wallpaper: GPU window init failed for output %u, using CPU fallback\n",
                        out->global_name);
                g_use_gpu = false;
                init_output_cpu(&g_app, out, (int)width, (int)height);
                ok = true;
            }
        } else
#endif
        {
            init_output_cpu(&g_app, out, (int)width, (int)height);
        }
        if (ok) {
            if (out->frame_cb) { wl_callback_destroy(out->frame_cb); out->frame_cb = NULL; }
            out->frame_ready = true;
            out->configured = true;
            out->needs_redraw = true;
            out->last_render_ns = 0;
            out->next_frame_ns = 0;
        }
    }
}

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)ls;
    struct output_state *out = data;
    fprintf(stderr, "matrix-wallpaper: output %u layer_surface_closed\n", out->global_name);
    out->configured = false;
    out->frame_ready = false;
    out->needs_redraw = false;
    if (out->frame_cb) { wl_callback_destroy(out->frame_cb); out->frame_cb = NULL; }
#ifdef HAVE_EGL_GLES
    destroy_output_gpu(&g_app, out);
#endif
    if (out->layer_surface) { zwlr_layer_surface_v1_destroy(out->layer_surface); out->layer_surface = NULL; }
    if (out->surface) { wl_surface_destroy(out->surface); out->surface = NULL; }
    for (int k = 0; k < NUM_SHM_BUFS; k++) destroy_shm_buf(&out->bufs[k]);
    destroy_cpu_caches(out);
    out->width = 0; out->height = 0;
    if (out->in_use && out->wl_output) out->needs_recreate = true;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

static void setup_output_layer(struct app_state *app, struct output_state *out) {
    if (!app->compositor || !app->layer_shell || !out->wl_output || out->layer_surface) return;

    out->surface = wl_compositor_create_surface(app->compositor);
    wl_surface_add_listener(out->surface, &surface_listener, out);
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
    if (out->frame_cb) { wl_callback_destroy(out->frame_cb); out->frame_cb = NULL; }
#ifdef HAVE_EGL_GLES
    destroy_output_gpu(&g_app, out);
#endif
    for (int k = 0; k < NUM_SHM_BUFS; k++) destroy_shm_buf(&out->bufs[k]);
    destroy_cpu_caches(out);
    free(out->assembled_sprites); out->assembled_sprites = NULL;
    free(out->sorted_sprites);    out->sorted_sprites    = NULL;
    if (out->whisper_surf) { cairo_surface_destroy(out->whisper_surf); out->whisper_surf = NULL; }
    if (out->reboot_surf)  { cairo_surface_destroy(out->reboot_surf);  out->reboot_surf = NULL;  }
    if (out->layer_surface) { zwlr_layer_surface_v1_destroy(out->layer_surface); out->layer_surface = NULL; }
    if (out->surface) { wl_surface_destroy(out->surface); out->surface = NULL; }
    if (out->wl_output) { wl_output_destroy(out->wl_output); out->wl_output = NULL; }
    out->configured = false;
    out->needs_recreate = false;
    out->needs_redraw = false;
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
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            if (!app->outputs[i].in_use) {
                struct output_state *out = &app->outputs[i];
                memset(out, 0, sizeof(*out));
                out->in_use = true;
                out->global_name = name;
                out->refresh_mhz = 60000;
                out->wl_output = wl_registry_bind(reg, name, &wl_output_interface, version < 3 ? version : 3);
                wl_output_add_listener(out->wl_output, &output_listener, out);
                fprintf(stderr, "matrix-wallpaper: output %u added (slot %d)\n", name, i);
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
            fprintf(stderr, "matrix-wallpaper: output %u removed\n", name);
            destroy_output_state(&app->outputs[i]);
            break;
        }
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void render_due_outputs(struct app_state *app, int64_t t_ns) {
    /* Periodically check AC vs battery (every 10s) and advance synchronized Hard Reboot controller */
    refresh_battery_status(t_ns);
    update_global_reboot(t_ns, 0.0);

    for (int i = 0; i < MAX_OUTPUTS; i++) {
        struct output_state *out = &app->outputs[i];
        if (!out->in_use) continue;
        if (out->needs_recreate) {
            out->needs_recreate = false;
            setup_output_layer(app, out);
            continue;
        }
        if (!out->configured || !out->surface) continue;

        bool due = false;
        if (g_paused) {
            due = out->needs_redraw;
        } else if (out->needs_redraw) {
            due = true;
        } else if (out->frame_ready) {
            int64_t period_ns = output_target_period_ns(out);
            if (period_ns == 0 || out->next_frame_ns == 0 || t_ns >= out->next_frame_ns - 2000000LL) {
                due = true;
            }
        }
        if (!due) continue;

        if (!g_use_gpu) {
            struct shm_buf *b = NULL;
            for (int k = 0; k < NUM_SHM_BUFS; k++) {
                if (!out->bufs[k].busy && out->bufs[k].wl_buf) { b = &out->bufs[k]; break; }
            }
            if (!b) {
                if (out->last_commit_ns > 0 && (t_ns - out->last_commit_ns) > 2000000000LL &&
                    out->width > 0 && out->height > 0) {
                    for (int k = 0; k < NUM_SHM_BUFS; k++) create_shm_buf(app->shm, &out->bufs[k], out->width, out->height);
                    b = &out->bufs[0];
                } else {
                    continue;
                }
            }
            out->pending_buf = b;
        }

        double dt;
        if (out->last_render_ns == 0) {
            double hz = (out->refresh_mhz > 1000) ? ((double)out->refresh_mhz / 1000.0) : 60.0;
            dt = 1.0 / hz;
        } else {
            dt = (double)(t_ns - out->last_render_ns) * 1e-9;
            if (dt > 0.10 || dt <= 0.0) {
                int64_t period_ns = output_target_period_ns(out);
                dt = (period_ns > 0) ? ((double)period_ns * 1e-9) : (1.0 / 60.0);
            }
        }
        out->last_render_ns = t_ns;

        int64_t period_ns = output_target_period_ns(out);
        if (period_ns > 0 && !g_paused) {
            if (out->next_frame_ns == 0 || (t_ns - out->next_frame_ns) > (period_ns * 3) / 2) {
                out->next_frame_ns = t_ns + period_ns;
            } else {
                out->next_frame_ns += period_ns;
            }
        } else {
            out->next_frame_ns = 0;
        }

        out->needs_redraw = false;
        update_output_scene(out, dt);
        prepare_projected_frame(out); /* Runs in parallel across CPU cores! */

#ifdef HAVE_EGL_GLES
        if (g_use_gpu) {
            render_output_gpu(app, out, !g_paused);
            record_output_stats(out, now_ns());
            continue;
        }
#endif
        if (out->whisper.active && out->whisper.dirty_tex) {
            bake_whisper_surface(out);
        }
        if (out->scene.show_reboot_ui && out->scene.reboot_ui_stage > 0) {
            bake_reboot_ui_surface(out, out->scene.reboot_ui_stage);
        }
        /* All-core scanline-striped rasterization across EVERY logical CPU thread! */
        dispatch_pool_job(out, JOB_RASTER_CPU_BANDS, g_pool.num_workers);

        struct shm_buf *b = out->pending_buf;
        out->pending_buf = NULL;
        if (!b || !out->surface) continue;

        if (out->frame_cb) { wl_callback_destroy(out->frame_cb); out->frame_cb = NULL; }
        if (!g_paused) {
            out->frame_cb = wl_surface_frame(out->surface);
            wl_callback_add_listener(out->frame_cb, &frame_cb_listener, out);
            out->frame_ready = false;
        } else {
            out->frame_ready = true;
        }
        b->busy = true;
        int64_t c_ns = now_ns();
        out->last_commit_ns = c_ns;
        wl_surface_attach(out->surface, b->wl_buf, 0, 0);
        wl_surface_damage_buffer(out->surface, 0, 0, out->width, out->height);
        wl_surface_commit(out->surface);
        record_output_stats(out, c_ns);
    }
}

static int compute_poll_timeout_ms(const struct app_state *app, int64_t t_ns) {
    if (g_paused) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            if (app->outputs[i].in_use && app->outputs[i].configured && app->outputs[i].needs_redraw) return 0;
        }
        return -1;
    }

    int64_t min_wait_ns = -1;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        const struct output_state *out = &app->outputs[i];
        if (!out->in_use) continue;
        if (out->needs_recreate) return 0;
        if (!out->configured) continue;
        if (out->needs_redraw) return 0;

        if (out->frame_ready) {
            int64_t period_ns = output_target_period_ns(out);
            if (period_ns == 0) return 0;
            int64_t wait_ns = (out->next_frame_ns - 2000000LL) - t_ns;
            if (wait_ns <= 0) return 0;
            if (min_wait_ns < 0 || wait_ns < min_wait_ns) min_wait_ns = wait_ns;
        }
    }
    if (min_wait_ns < 0) return 500;
    int ms = (int)(min_wait_ns / 1000000LL);
    return ms < 1 ? 1 : ms;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [OPTIONS]\n"
        "  --auto               Use GPU (EGL/GLES3) + all-core CPU pool, fallback to all-core CPU\n"
        "  --gpu                Prefer GPU + all-core CPU backend\n"
        "  --cpu                Force all-core CPU (SHM scanline-striped) backend\n"
        "  --renderer=MODE      auto | gpu | cpu\n"
        "  --fps=N              Target FPS (0 = native monitor VSync)\n"
        "  --city / --no-city   Toggle 3D Matrix city street flythrough\n"
        "  --clouds / --no-clouds Toggle procedural volumetric gradient clouds\n"
        "  --reboot / --no-reboot Toggle periodic Hard Reboot / Wormhole crash cycle\n"
        "  --reboot-now         Start a Hard Reboot cycle immediately on launch\n"
        "  --reboot-interval=S  Min seconds between Hard Reboots (default 300..600s / 5-10 min)\n"
        "  --preview-png=PATH   Render a 1920x1080 preview PNG and exit\n"
        "  --preview-sec=S      Timestamp in seconds for --preview-png (default 2.0)\n"
        "  --stats              Log per-monitor FPS & frame-time stats every 3s\n"
        "  --help               Show this help\n",
        prog);
}

int main(int argc, char **argv) {
    const char *preview_png = NULL;
    double preview_sec = 2.0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--auto") == 0 || strcmp(argv[i], "--renderer=auto") == 0) {
            g_cli_renderer_pref = RENDERER_AUTO; g_cli_renderer_forced = true;
        } else if (strcmp(argv[i], "--gpu") == 0 || strcmp(argv[i], "--renderer=gpu") == 0) {
            g_cli_renderer_pref = RENDERER_GPU;  g_cli_renderer_forced = true;
        } else if (strcmp(argv[i], "--cpu") == 0 || strcmp(argv[i], "--renderer=cpu") == 0) {
            g_cli_renderer_pref = RENDERER_CPU;  g_cli_renderer_forced = true;
        } else if (strncmp(argv[i], "--fps=", 6) == 0) {
            int fps = atoi(argv[i] + 6);
            g_cli_frame_ms = (fps <= 0) ? 0 : (int)llround(1000.0 / (double)fps);
        } else if (strcmp(argv[i], "--city") == 0) {
            g_cli_city_forced = true; g_cli_show_city = true;
        } else if (strcmp(argv[i], "--no-city") == 0) {
            g_cli_city_forced = true; g_cli_show_city = false;
        } else if (strcmp(argv[i], "--clouds") == 0) {
            g_cli_clouds_forced = true; g_cli_show_clouds = true;
        } else if (strcmp(argv[i], "--no-clouds") == 0) {
            g_cli_clouds_forced = true; g_cli_show_clouds = false;
        } else if (strcmp(argv[i], "--reboot") == 0) {
            g_cli_reboot_forced = true; g_cli_enable_reboot = true;
        } else if (strcmp(argv[i], "--no-reboot") == 0) {
            g_cli_reboot_forced = true; g_cli_enable_reboot = false;
        } else if (strcmp(argv[i], "--reboot-now") == 0) {
            g_cli_reboot_forced = true; g_cli_enable_reboot = true; g_cli_reboot_now = true;
        } else if (strncmp(argv[i], "--reboot-interval=", 18) == 0) {
            double iv = atof(argv[i] + 18);
            if (iv < 30.0) iv = 30.0;
            g_reboot_min_sec = iv;
            g_reboot_max_sec = iv * 2.0;
        } else if (strncmp(argv[i], "--preview-png=", 14) == 0) {
            preview_png = argv[i] + 14;
        } else if (strncmp(argv[i], "--preview-sec=", 14) == 0) {
            preview_sec = atof(argv[i] + 14);
        } else if (strcmp(argv[i], "--stats") == 0) {
            g_log_stats = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }
    if (getenv("MATRIX_STATS") && atoi(getenv("MATRIX_STATS")) != 0) g_log_stats = true;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);

    load_theme_colors();
    init_glyph_sprites();
    init_worker_pool();
    g_app.whisper_font = pango_font_description_from_string("DejaVu Sans Mono Bold 18");
    g_app.reboot_font  = pango_font_description_from_string("DejaVu Sans Mono Bold 17");

    if (preview_png) {
        init_reboot_controller(true);
        struct output_state *out = &g_app.outputs[0];
        memset(out, 0, sizeof(*out));
        out->global_name = 64;
        out->width = 1920;
        out->height = 1080;
        init_output_scene_state(out);
        rebuild_output_bg_cpu(out);
        cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, out->width, out->height);
        struct shm_buf fake_buf;
        memset(&fake_buf, 0, sizeof(fake_buf));
        fake_buf.data = cairo_image_surface_get_data(surf);
        fake_buf.stride = cairo_image_surface_get_stride(surf);
        fake_buf.size = (size_t)fake_buf.stride * (size_t)out->height;
        out->pending_buf = &fake_buf;
        int steps = (int)(preview_sec / 0.033);
        if (steps < 1) steps = 1;
        for (int f = 0; f < steps; f++) {
            update_global_reboot(0, 0.033);
            update_output_scene(out, 0.033);
        }
        if (out->scene.show_reboot_ui && out->scene.reboot_ui_stage > 0) {
            bake_reboot_ui_surface(out, out->scene.reboot_ui_stage);
        }
        prepare_projected_frame(out);
        dispatch_pool_job(out, JOB_RASTER_CPU_BANDS, g_pool.num_workers);
        cairo_surface_mark_dirty(surf);
        cairo_surface_write_to_png(surf, preview_png);
        cairo_surface_destroy(surf);
        destroy_cpu_caches(out);
        if (out->reboot_surf) cairo_surface_destroy(out->reboot_surf);
        if (out->whisper_surf) cairo_surface_destroy(out->whisper_surf);
        free(out->assembled_sprites);
        free(out->sorted_sprites);
        pango_font_description_free(g_app.whisper_font);
        pango_font_description_free(g_app.reboot_font);
        destroy_worker_pool();
        destroy_glyph_sprites();
        return 0;
    }

    init_reboot_controller(false);

    g_app.display = wl_display_connect(NULL);
    if (!g_app.display) {
        fprintf(stderr, "matrix-wallpaper: failed to connect to Wayland display\n");
        pango_font_description_free(g_app.whisper_font);
        destroy_worker_pool();
        destroy_glyph_sprites();
        return 1;
    }

#ifdef HAVE_EGL_GLES
    if (g_renderer_pref != RENDERER_CPU) {
        g_use_gpu = init_gpu(&g_app);
    } else {
        g_use_gpu = false;
        fprintf(stderr, "matrix-wallpaper: all-core CPU backend forced (--cpu / renderer=cpu)\n");
    }
#else
    g_use_gpu = false;
#endif
    if (!g_use_gpu) {
        fprintf(stderr, "matrix-wallpaper: all-core CPU backend active (%d threads, scanline-striped SWAR)\n",
                g_pool.num_workers);
    }

    g_app.registry = wl_display_get_registry(g_app.display);
    wl_registry_add_listener(g_app.registry, &registry_listener, &g_app);
    wl_display_roundtrip(g_app.display);

    if (!g_app.compositor || !g_app.shm || !g_app.layer_shell) {
        fprintf(stderr, "matrix-wallpaper: missing Wayland/layer-shell globals\n");
#ifdef HAVE_EGL_GLES
        destroy_gpu(&g_app.gpu);
#endif
        pango_font_description_free(g_app.whisper_font);
        destroy_worker_pool();
        destroy_glyph_sprites();
        return 1;
    }

    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_app.outputs[i].in_use) setup_output_layer(&g_app, &g_app.outputs[i]);
    }
    wl_display_roundtrip(g_app.display);

    int wl_fd = wl_display_get_fd(g_app.display);

    while (g_running) {
        int64_t t_ns = now_ns();
        if (g_reload_colors) {
            g_reload_colors = 0;
            load_theme_colors();
            init_glyph_sprites();
#ifdef HAVE_EGL_GLES
            if (g_use_gpu) gpu_upload_glyph_atlas(&g_app.gpu);
#endif
            for (int i = 0; i < MAX_OUTPUTS; i++) {
                struct output_state *out = &g_app.outputs[i];
                if (out->in_use && out->configured) {
                    if (!g_use_gpu) rebuild_output_bg_cpu(out);
                    out->whisper.dirty_tex = out->whisper.active;
                    out->reboot_ui_stage_cached = -1;
                    out->needs_redraw = true;
                    out->next_frame_ns = 0;
                    for (int j = 0; j < NUM_STREAMS; j++) out->order[j] = j;
                }
            }
        }
        render_due_outputs(&g_app, t_ns);

        while (wl_display_prepare_read(g_app.display) != 0) {
            if (wl_display_dispatch_pending(g_app.display) < 0) { g_running = 0; break; }
        }
        if (!g_running) break;

        bool need_flush = false;
        if (wl_display_flush(g_app.display) < 0) {
            if (errno == EAGAIN) need_flush = true;
            else { wl_display_cancel_read(g_app.display); break; }
        }

        int timeout = compute_poll_timeout_ms(&g_app, now_ns());
        struct pollfd pfd = { .fd = wl_fd, .events = POLLIN | (need_flush ? POLLOUT : 0) };
        int ret = poll(&pfd, 1, timeout);
        if (ret > 0) {
            if (pfd.revents & (POLLERR | POLLHUP)) { wl_display_cancel_read(g_app.display); break; }
            if (pfd.revents & POLLIN) {
                if (wl_display_read_events(g_app.display) < 0) break;
                if (wl_display_dispatch_pending(g_app.display) < 0) break;
            } else {
                wl_display_cancel_read(g_app.display);
            }
            if (pfd.revents & POLLOUT) {
                if (wl_display_flush(g_app.display) < 0 && errno != EAGAIN) break;
            }
        } else {
            wl_display_cancel_read(g_app.display);
        }
    }

    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_app.outputs[i].in_use) destroy_output_state(&g_app.outputs[i]);
    }
#ifdef HAVE_EGL_GLES
    destroy_gpu(&g_app.gpu);
#endif
    if (g_app.whisper_font) pango_font_description_free(g_app.whisper_font);
    if (g_app.reboot_font)  pango_font_description_free(g_app.reboot_font);
    destroy_worker_pool();
    destroy_glyph_sprites();
    if (g_app.layer_shell) zwlr_layer_shell_v1_destroy(g_app.layer_shell);
    if (g_app.shm) wl_shm_destroy(g_app.shm);
    if (g_app.compositor) wl_compositor_destroy(g_app.compositor);
    if (g_app.registry) wl_registry_destroy(g_app.registry);
    wl_display_disconnect(g_app.display);
    return 0;
}
