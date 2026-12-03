/*
 * COLCHIX AI — 60 FPS Bare-Metal Framebuffer Boot Splash ("Monolith Ignition")
 *
 * Pure C + musl, zero external libraries.
 * - Dynamic resolution & stride via FBIOGET_VSCREENINFO + FBIOGET_FSCREENINFO
 * - Off-screen RAM back-buffer + pwrite() + FBIOPAN_DISPLAY (flushes Intel i915drmfb FBC)
 * - Locks /dev/tty1 to KD_GRAPHICS while drawing; guaranteed black clear + KD_TEXT restore
 * - Strictly wall-clock driven (CLOCK_MONOTONIC, 3.80s default, any-key skip, 8s watchdog)
 * - Precision laser-etched Colchix emerald monolith, animated X mark, specular COLCHIX wordmark,
 *   startup quote ("WHERE NO QUESTION CAN'T GO UNANSWERED"), and minimal emerald boot progress track.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static volatile sig_atomic_t g_stop = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

/* Global cleanup state so KD_TEXT and blank framebuffer are ALWAYS restored */
static int g_tty_fd = -1;
static int g_tty_in_graphics = 0;
static struct termios g_orig_termios;
static int g_termios_saved = 0;
static int g_fb_fd = -1;
static uint8_t *g_fb_mem = NULL;
static size_t g_fb_map_len = 0;
static uint8_t *g_backbuf = NULL;
static size_t g_frame_bytes = 0;
static struct fb_var_screeninfo g_vinfo;
static int g_vinfo_valid = 0;

/* Present g_backbuf to /dev/fb0 using pwrite() + FBIOPAN_DISPLAY so Linux 6.12
 * i915drmfb (__FB_DEFAULT_DEFERRED_OPS_RDWR -> drm_fb_helper_damage_range)
 * invalidates Intel FBC and flushes the frontbuffer cleanly every frame. */
static void present_frame(void) {
    if (g_fb_fd < 0 || !g_backbuf || g_frame_bytes == 0) return;

    size_t off = 0;
    int pwrite_ok = 1;
    while (off < g_frame_bytes) {
        ssize_t n = pwrite(g_fb_fd, g_backbuf + off, g_frame_bytes - off, (off_t)off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            pwrite_ok = 0;
            break;
        }
        off += (size_t)n;
    }

    if (!pwrite_ok && g_fb_mem && g_fb_mem != MAP_FAILED) {
        memcpy(g_fb_mem, g_backbuf, g_frame_bytes);
    }

    if (g_vinfo_valid) {
        (void)ioctl(g_fb_fd, FBIOPAN_DISPLAY, &g_vinfo);
    }
}

static void cleanup_all(void) {
    if (g_fb_fd >= 0 && g_frame_bytes > 0) {
        if (g_backbuf) {
            memset(g_backbuf, 0, g_frame_bytes);
            present_frame();
        } else if (g_fb_mem && g_fb_mem != MAP_FAILED) {
            memset(g_fb_mem, 0, g_frame_bytes);
        }
    }
    if (g_tty_fd >= 0) {
        if (g_tty_in_graphics) {
            ioctl(g_tty_fd, KDSETMODE, KD_TEXT);
            g_tty_in_graphics = 0;
        }
        if (g_termios_saved) {
            tcflush(g_tty_fd, TCIFLUSH);
            tcsetattr(g_tty_fd, TCSANOW, &g_orig_termios);
            g_termios_saved = 0;
        }
        close(g_tty_fd);
        g_tty_fd = -1;
    }
    if (g_fb_mem && g_fb_mem != MAP_FAILED) {
        munmap(g_fb_mem, g_fb_map_len);
        g_fb_mem = NULL;
    }
    if (g_fb_fd >= 0) {
        close(g_fb_fd);
        g_fb_fd = -1;
    }
    free(g_backbuf);
    g_backbuf = NULL;
}

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstep(float e0, float e1, float x) {
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline float ease_out_cubic(float t) {
    t = clampf(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

static inline float ease_in_out_cubic(float t) {
    t = clampf(t, 0.0f, 1.0f);
    return t < 0.5f ? (4.0f * t * t * t) : (1.0f - powf(-2.0f * t + 2.0f, 3.0f) * 0.5f);
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* Framebuffer descriptor */
typedef struct {
    int w;
    int h;
    int stride;
    int bpp;
    int bytes_pp;
    uint32_t r_off, r_len;
    uint32_t g_off, g_len;
    uint32_t b_off, b_len;
    int fast_bgra32; /* XRGB8888 little-endian (B,G,R,X) — standard Intel i915 */
    int fast_rgba32;
    uint8_t *buf;
} fb_ctx_t;

static inline uint32_t pack_rgb(const fb_ctx_t *fb, uint8_t r, uint8_t g, uint8_t b) {
    uint32_t rv = ((uint32_t)r >> (8 - fb->r_len)) << fb->r_off;
    uint32_t gv = ((uint32_t)g >> (8 - fb->g_len)) << fb->g_off;
    uint32_t bv = ((uint32_t)b >> (8 - fb->b_len)) << fb->b_off;
    return rv | gv | bv;
}

static inline void blend_pixel_add(fb_ctx_t *fb, int x, int y, float r, float g, float b) {
    if ((unsigned)x >= (unsigned)fb->w || (unsigned)y >= (unsigned)fb->h) return;
    int ri = (int)(r + 0.5f);
    int gi = (int)(g + 0.5f);
    int bi = (int)(b + 0.5f);
    if (ri <= 0 && gi <= 0 && bi <= 0) return;

    uint8_t *p = fb->buf + (size_t)y * (size_t)fb->stride + (size_t)x * (size_t)fb->bytes_pp;
    if (fb->fast_bgra32) {
        int nb = p[0] + bi; p[0] = nb > 255 ? 255 : (uint8_t)nb;
        int ng = p[1] + gi; p[1] = ng > 255 ? 255 : (uint8_t)ng;
        int nr = p[2] + ri; p[2] = nr > 255 ? 255 : (uint8_t)nr;
        p[3] = 0xFF;
    } else if (fb->fast_rgba32) {
        int nr = p[0] + ri; p[0] = nr > 255 ? 255 : (uint8_t)nr;
        int ng = p[1] + gi; p[1] = ng > 255 ? 255 : (uint8_t)ng;
        int nb = p[2] + bi; p[2] = nb > 255 ? 255 : (uint8_t)nb;
        p[3] = 0xFF;
    } else if (fb->bytes_pp == 4) {
        uint32_t cur;
        memcpy(&cur, p, 4);
        uint8_t cr = (uint8_t)(((cur >> fb->r_off) & ((1u << fb->r_len) - 1u)) << (8 - fb->r_len));
        uint8_t cg = (uint8_t)(((cur >> fb->g_off) & ((1u << fb->g_len) - 1u)) << (8 - fb->g_len));
        uint8_t cb = (uint8_t)(((cur >> fb->b_off) & ((1u << fb->b_len) - 1u)) << (8 - fb->b_len));
        int nr = cr + ri; if (nr > 255) nr = 255;
        int ng = cg + gi; if (ng > 255) ng = 255;
        int nb = cb + bi; if (nb > 255) nb = 255;
        uint32_t nv = pack_rgb(fb, (uint8_t)nr, (uint8_t)ng, (uint8_t)nb);
        memcpy(p, &nv, 4);
    } else if (fb->bytes_pp == 3) {
        int nb = p[0] + bi; p[0] = nb > 255 ? 255 : (uint8_t)nb;
        int ng = p[1] + gi; p[1] = ng > 255 ? 255 : (uint8_t)ng;
        int nr = p[2] + ri; p[2] = nr > 255 ? 255 : (uint8_t)nr;
    } else if (fb->bytes_pp == 2) {
        uint16_t cur;
        memcpy(&cur, p, 2);
        uint8_t cr = (uint8_t)(((cur >> fb->r_off) & ((1u << fb->r_len) - 1u)) << (8 - fb->r_len));
        uint8_t cg = (uint8_t)(((cur >> fb->g_off) & ((1u << fb->g_len) - 1u)) << (8 - fb->g_len));
        uint8_t cb = (uint8_t)(((cur >> fb->b_off) & ((1u << fb->b_len) - 1u)) << (8 - fb->b_len));
        int nr = cr + ri; if (nr > 255) nr = 255;
        int ng = cg + gi; if (ng > 255) ng = 255;
        int nb = cb + bi; if (nb > 255) nb = 255;
        uint16_t nv = (uint16_t)pack_rgb(fb, (uint8_t)nr, (uint8_t)ng, (uint8_t)nb);
        memcpy(p, &nv, 2);
    }
}

static inline void blend_pixel_over(fb_ctx_t *fb, int x, int y, float sr, float sg, float sb, float a) {
    if ((unsigned)x >= (unsigned)fb->w || (unsigned)y >= (unsigned)fb->h || a <= 0.002f) return;
    if (a > 1.0f) a = 1.0f;
    float inv = 1.0f - a;
    uint8_t *p = fb->buf + (size_t)y * (size_t)fb->stride + (size_t)x * (size_t)fb->bytes_pp;
    if (fb->fast_bgra32) {
        p[0] = (uint8_t)clampf((float)p[0] * inv + sb * a + 0.5f, 0.0f, 255.0f);
        p[1] = (uint8_t)clampf((float)p[1] * inv + sg * a + 0.5f, 0.0f, 255.0f);
        p[2] = (uint8_t)clampf((float)p[2] * inv + sr * a + 0.5f, 0.0f, 255.0f);
        p[3] = 0xFF;
    } else if (fb->fast_rgba32) {
        p[0] = (uint8_t)clampf((float)p[0] * inv + sr * a + 0.5f, 0.0f, 255.0f);
        p[1] = (uint8_t)clampf((float)p[1] * inv + sg * a + 0.5f, 0.0f, 255.0f);
        p[2] = (uint8_t)clampf((float)p[2] * inv + sb * a + 0.5f, 0.0f, 255.0f);
        p[3] = 0xFF;
    } else {
        blend_pixel_add(fb, x, y, sr * a, sg * a, sb * a);
    }
}

/* ---- SDF Primitives ---- */
static inline float sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float h = clampf((pax * bax + pay * bay) / (bax * bax + bay * bay + 1e-6f), 0.0f, 1.0f);
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

static inline float sd_rounded_box(float px, float py, float bx, float by, float r) {
    float qx = fabsf(px) - bx + r;
    float qy = fabsf(py) - by + r;
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f) inside = 0.0f;
    return sqrtf(ox * ox + oy * oy) + inside - r;
}

/* Soft anti-aliased glowing laser spark */
static void draw_spark(fb_ctx_t *fb, float cx, float cy, float core_r, float halo_r,
                       float cr, float cg, float cb, float hr, float hg, float hb, float intensity) {
    if (intensity <= 0.002f) return;
    int rad = (int)ceilf(halo_r);
    int x0 = (int)floorf(cx) - rad;
    int x1 = (int)ceilf(cx) + rad;
    int y0 = (int)floorf(cy) - rad;
    int y1 = (int)ceilf(cy) + rad;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= fb->w) x1 = fb->w - 1;
    if (y1 >= fb->h) y1 = fb->h - 1;

    float inv_halo2 = 1.0f / (halo_r * halo_r * 0.20f + 1e-4f);
    float halo_r2 = halo_r * halo_r;
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y - cy;
        float dy2 = dy * dy;
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - cx;
            float d2 = dx * dx + dy2;
            if (d2 > halo_r2) continue;
            float d = sqrtf(d2);
            float halo = expf(-d2 * inv_halo2) * 0.72f;
            float core = smoothstep(core_r + 1.0f, core_r - 0.6f, d);
            blend_pixel_add(fb, x, y,
                            (hr * halo + cr * core) * intensity,
                            (hg * halo + cg * core) * intensity,
                            (hb * halo + cb * core) * intensity);
        }
    }
}

/* Anti-aliased SDF capsule stroke (for live animated Colchix X & horizontal bar) */
static void draw_capsule_over(fb_ctx_t *fb, float ax, float ay, float bx, float by,
                              float radius, float sr, float sg, float sb, float alpha) {
    if (alpha <= 0.002f) return;
    float minx = (ax < bx ? ax : bx) - radius - 2.0f;
    float maxx = (ax > bx ? ax : bx) + radius + 2.0f;
    float miny = (ay < by ? ay : by) - radius - 2.0f;
    float maxy = (ay > by ? ay : by) + radius + 2.0f;
    int x0 = (int)floorf(minx); if (x0 < 0) x0 = 0;
    int x1 = (int)ceilf(maxx);  if (x1 >= fb->w) x1 = fb->w - 1;
    int y0 = (int)floorf(miny); if (y0 < 0) y0 = 0;
    int y1 = (int)ceilf(maxy);  if (y1 >= fb->h) y1 = fb->h - 1;

    for (int y = y0; y <= y1; y++) {
        float py = (float)y + 0.5f;
        for (int x = x0; x <= x1; x++) {
            float px = (float)x + 0.5f;
            float d = sd_segment(px, py, ax, ay, bx, by) - radius;
            float cov = smoothstep(1.1f, -1.1f, d);
            if (cov > 0.002f) {
                blend_pixel_over(fb, x, y, sr, sg, sb, cov * alpha);
            }
        }
    }
}

/* Anti-aliased glowing laser stroke (for rounded-square perimeter trace) */
static void draw_laser_segment(fb_ctx_t *fb, float ax, float ay, float bx, float by,
                               float radius, float r, float g, float b, float alpha) {
    if (alpha <= 0.002f) return;
    float pad = radius + 2.5f;
    int x0 = (int)floorf((ax < bx ? ax : bx) - pad); if (x0 < 0) x0 = 0;
    int x1 = (int)ceilf((ax > bx ? ax : bx) + pad);  if (x1 >= fb->w) x1 = fb->w - 1;
    int y0 = (int)floorf((ay < by ? ay : by) - pad); if (y0 < 0) y0 = 0;
    int y1 = (int)ceilf((ay > by ? ay : by) + pad);  if (y1 >= fb->h) y1 = fb->h - 1;

    for (int y = y0; y <= y1; y++) {
        float py = (float)y + 0.5f;
        for (int x = x0; x <= x1; x++) {
            float px = (float)x + 0.5f;
            float d = sd_segment(px, py, ax, ay, bx, by);
            float core = smoothstep(radius + 1.0f, radius - 0.8f, d);
            float glow = expf(-(d * d) / (radius * radius * 3.5f + 1.5f)) * 0.40f;
            float w = (core + glow) * alpha;
            if (w > 0.004f) {
                blend_pixel_add(fb, x, y, r * w, g * w, b * w);
            }
        }
    }
}

/* Single calm expanding rounded-square glass ripple */
static void draw_rounded_box_ring(fb_ctx_t *fb, float cx, float cy, float half_s, float cr,
                                  float thickness, float r, float g, float b, float alpha) {
    if (alpha <= 0.002f) return;
    float outer = half_s + thickness + 3.0f;
    float inner_skip = half_s - cr - thickness - 3.0f;
    int x0 = (int)floorf(cx - outer); if (x0 < 0) x0 = 0;
    int x1 = (int)ceilf(cx + outer);  if (x1 >= fb->w) x1 = fb->w - 1;
    int y0 = (int)floorf(cy - outer); if (y0 < 0) y0 = 0;
    int y1 = (int)ceilf(cy + outer);  if (y1 >= fb->h) y1 = fb->h - 1;

    float inv_t2 = 1.0f / (thickness * thickness * 0.75f + 0.3f);
    for (int y = y0; y <= y1; y++) {
        float py = (float)y + 0.5f - cy;
        float apy = fabsf(py);
        for (int x = x0; x <= x1; x++) {
            float px = (float)x + 0.5f - cx;
            if (apy < inner_skip && fabsf(px) < inner_skip) continue;
            float d = fabsf(sd_rounded_box(px, py, half_s, half_s, cr));
            if (d > thickness + 3.0f) continue;
            float w = expf(-(d * d) * inv_t2) * alpha;
            if (w > 0.004f) {
                blend_pixel_add(fb, x, y, r * w, g * w, b * w);
            }
        }
    }
}

/* ---- Pre-rendered Ambient Emerald Aura (fast integer blit per frame) ---- */
typedef struct {
    int w;
    int h;
    int ox;
    int oy;
    uint8_t *inten; /* 0..255 smooth studio emerald radial atmosphere */
} aura_t;

static void build_ambient_aura(aura_t *au, int cx, int cy, float radius) {
    int rx = (int)ceilf(radius * 1.45f);
    int ry = (int)ceilf(radius * 1.15f);
    au->w = rx * 2;
    au->h = ry * 2;
    au->ox = cx - rx;
    au->oy = cy - ry;
    au->inten = (uint8_t *)calloc((size_t)au->w * (size_t)au->h, 1);
    if (!au->inten) return;

    float inv_rx = 1.0f / (float)rx;
    float inv_ry = 1.0f / (float)ry;
    for (int y = 0; y < au->h; y++) {
        float ny = ((float)(y - ry) + 0.5f) * inv_ry;
        float ny2 = ny * ny;
        for (int x = 0; x < au->w; x++) {
            float nx = ((float)(x - rx) + 0.5f) * inv_rx;
            float d2 = nx * nx + ny2;
            if (d2 >= 1.0f) continue;
            float v = expf(-d2 * 3.1f) * (1.0f - d2);
            au->inten[(size_t)y * (size_t)au->w + (size_t)x] =
                (uint8_t)clampf(v * 255.0f + 0.5f, 0.0f, 255.0f);
        }
    }
}

static void blit_ambient_aura(fb_ctx_t *fb, const aura_t *au, float intensity) {
    if (!au->inten || intensity <= 0.002f) return;
    /* Subtle obsidian-emerald studio backdrop (#083B2C peak) */
    int sc_r = (int)(10.0f * intensity);
    int sc_g = (int)(66.0f * intensity);
    int sc_b = (int)(48.0f * intensity);
    if (sc_r <= 0 && sc_g <= 0 && sc_b <= 0) return;

    int y0 = au->oy < 0 ? -au->oy : 0;
    int y1 = (au->oy + au->h > fb->h) ? (fb->h - au->oy) : au->h;
    int x0 = au->ox < 0 ? -au->ox : 0;
    int x1 = (au->ox + au->w > fb->w) ? (fb->w - au->ox) : au->w;

    for (int y = y0; y < y1; y++) {
        int dy = au->oy + y;
        const uint8_t *irow = au->inten + (size_t)y * (size_t)au->w;
        uint8_t *dst = fb->buf + (size_t)dy * (size_t)fb->stride;
        if (fb->fast_bgra32) {
            for (int x = x0; x < x1; x++) {
                uint32_t v = irow[x];
                if (!v) continue;
                uint8_t *p = dst + (size_t)(au->ox + x) * 4u;
                p[0] = (uint8_t)((v * (uint32_t)sc_b) >> 8);
                p[1] = (uint8_t)((v * (uint32_t)sc_g) >> 8);
                p[2] = (uint8_t)((v * (uint32_t)sc_r) >> 8);
                p[3] = 0xFF;
            }
        } else {
            for (int x = x0; x < x1; x++) {
                uint32_t v = irow[x];
                if (!v) continue;
                float f = (float)v / 255.0f;
                blend_pixel_add(fb, au->ox + x, dy, (float)sc_r * f, (float)sc_g * f, (float)sc_b * f);
            }
        }
    }
}

/* ---- Pre-rendered Colchix Emerald Glass Monolith (Rounded Square Body + Bevel) ---- */
typedef struct {
    int size;
    float half_s;
    float cr;
    uint8_t *rgba; /* R, G, B, A (0..255) */
} monolith_t;

static void build_monolith_body(monolith_t *m, float S) {
    int half = (int)ceilf(S) + 6;
    m->size = half * 2;
    m->half_s = S;
    m->cr = S * 0.34f;
    m->rgba = (uint8_t *)calloc((size_t)m->size * (size_t)m->size * 4u, 1);
    if (!m->rgba) return;

    for (int y = 0; y < m->size; y++) {
        float py = (float)(y - half) + 0.5f;
        for (int x = 0; x < m->size; x++) {
            float px = (float)(x - half) + 0.5f;
            float d = sd_rounded_box(px, py, S, S, m->cr);
            float cov = smoothstep(1.2f, -1.2f, d);
            if (cov <= 0.001f) continue;

            /* Subtle top-left to bottom-right luxury studio glass gradient around Colchix Emerald #096B4F */
            float diag = clampf(((px + py) / (S * 2.4f)) * 0.5f + 0.5f, 0.0f, 1.0f);
            float r = 13.0f * (1.0f - diag) + 6.0f * diag;
            float g = 128.0f * (1.0f - diag) + 84.0f * diag;
            float b = 94.0f * (1.0f - diag) + 62.0f * diag;

            /* Soft top-edge glass bevel catchlight */
            float rim = smoothstep(3.2f, 0.0f, fabsf(d + 1.0f));
            float top_bias = clampf(0.45f - py / (S * 1.8f), 0.15f, 1.0f);
            r += 34.0f * rim * top_bias;
            g += 116.0f * rim * top_bias;
            b += 80.0f * rim * top_bias;

            size_t idx = ((size_t)y * (size_t)m->size + (size_t)x) * 4u;
            m->rgba[idx + 0] = (uint8_t)clampf(r + 0.5f, 0.0f, 255.0f);
            m->rgba[idx + 1] = (uint8_t)clampf(g + 0.5f, 0.0f, 255.0f);
            m->rgba[idx + 2] = (uint8_t)clampf(b + 0.5f, 0.0f, 255.0f);
            m->rgba[idx + 3] = (uint8_t)clampf(cov * 255.0f + 0.5f, 0.0f, 255.0f);
        }
    }
}

/* Blit monolith glass body with smooth upward fill reveal (fill_u in [0, 1]) + subtle diagonal sheen */
static void blit_monolith_fill(fb_ctx_t *fb, const monolith_t *m, int cx, int cy,
                               float fill_u, float sheen_pos, float alpha) {
    if (!m->rgba || alpha <= 0.002f || fill_u <= 0.002f) return;
    int ox = cx - m->size / 2;
    int oy = cy - m->size / 2;
    float feather = (float)m->size * 0.16f;
    float cut_y = (float)m->size * (1.0f - fill_u);

    for (int y = 0; y < m->size; y++) {
        int dy = oy + y;
        if ((unsigned)dy >= (unsigned)fb->h) continue;
        float row_vis = (fill_u >= 0.999f) ? 1.0f : smoothstep(cut_y - feather, cut_y + feather * 0.35f, (float)y);
        if (row_vis <= 0.002f) continue;

        const uint8_t *row = m->rgba + (size_t)y * (size_t)m->size * 4u;
        for (int x = 0; x < m->size; x++) {
            uint8_t a8 = row[x * 4 + 3];
            if (!a8) continue;
            int dx = ox + x;
            if ((unsigned)dx >= (unsigned)fb->w) continue;

            float a = ((float)a8 / 255.0f) * row_vis * alpha;
            float sr = (float)row[x * 4 + 0];
            float sg = (float)row[x * 4 + 1];
            float sb = (float)row[x * 4 + 2];

            /* Subtle sweeping studio glass glint */
            if (sheen_pos > -0.5f && sheen_pos < 1.5f) {
                float u = ((float)x + (float)y * 0.45f) / ((float)m->size * 1.45f);
                float dist = u - sheen_pos;
                float glint = expf(-(dist * dist) * 65.0f) * 0.24f;
                sr += 180.0f * glint;
                sg += 255.0f * glint;
                sb += 225.0f * glint;
            }

            blend_pixel_over(fb, dx, dy, sr, sg, sb, a);
        }
    }
}

/* ---- Precomputed Rounded-Square Perimeter Path for Precision Dual-Laser Trace ---- */
#define PERIM_HALF_N 128

static void build_half_perimeter(float S, float cr, float rx[PERIM_HALF_N + 1], float ry[PERIM_HALF_N + 1]) {
    /* Traces right half clockwise from top-center (0, -S) to bottom-center (0, +S).
     * Left half is exact horizontal mirror (-rx[i], ry[i]). */
    float straight_top = S - cr;
    float arc_len = 0.5f * (float)M_PI * cr;
    float straight_side = 2.0f * (S - cr);
    float total_len = straight_top + arc_len + straight_side + arc_len + straight_top;

    for (int i = 0; i <= PERIM_HALF_N; i++) {
        float s = total_len * ((float)i / (float)PERIM_HALF_N);
        float px, py;
        if (s <= straight_top) {
            px = s;
            py = -S;
        } else if (s <= straight_top + arc_len) {
            float ang = -0.5f * (float)M_PI + (s - straight_top) / cr;
            px = (S - cr) + cosf(ang) * cr;
            py = -(S - cr) + sinf(ang) * cr;
        } else if (s <= straight_top + arc_len + straight_side) {
            px = S;
            py = -(S - cr) + (s - straight_top - arc_len);
        } else if (s <= straight_top + arc_len + straight_side + arc_len) {
            float ang = (s - straight_top - arc_len - straight_side) / cr;
            px = (S - cr) + cosf(ang) * cr;
            py = (S - cr) + sinf(ang) * cr;
        } else {
            float rem = s - (straight_top + arc_len + straight_side + arc_len);
            px = (S - cr) - rem;
            py = S;
        }
        rx[i] = px;
        ry[i] = py;
    }
}

/* ---- SDF Sub-Pixel Anti-Aliased Geometric Vector Font for "COLCHIX" ---- */
static inline float sd_arc_c(float px, float py, float cx, float cy, float rad, float cos_gap, float sin_gap) {
    float x = px - cx;
    float y = fabsf(py - cy);
    if (x > 0.0f && y * cos_gap < x * sin_gap) {
        float ex = rad * cos_gap;
        float ey = rad * sin_gap;
        float dx = x - ex, dy = y - ey;
        return sqrtf(dx * dx + dy * dy);
    }
    return fabsf(sqrtf(x * x + y * y) - rad);
}

static float glyph_sdf(char ch, float u, float v) {
    float d = 1e6f;
    float t;
    switch (ch) {
        case 'C':
            d = sd_arc_c(u, v, 0.48f, 0.50f, 0.43f, cosf(0.72f), sinf(0.72f));
            break;
        case 'O':
            d = fabsf(sqrtf((u - 0.48f) * (u - 0.48f) + (v - 0.50f) * (v - 0.50f)) - 0.43f);
            break;
        case 'L':
            d = sd_segment(u, v, 0.14f, 0.07f, 0.14f, 0.93f);
            t = sd_segment(u, v, 0.14f, 0.93f, 0.78f, 0.93f);
            if (t < d) d = t;
            break;
        case 'H':
            d = sd_segment(u, v, 0.14f, 0.07f, 0.14f, 0.93f);
            t = sd_segment(u, v, 0.80f, 0.07f, 0.80f, 0.93f);
            if (t < d) d = t;
            t = sd_segment(u, v, 0.14f, 0.50f, 0.80f, 0.50f);
            if (t < d) d = t;
            break;
        case 'I':
            d = sd_segment(u, v, 0.18f, 0.07f, 0.18f, 0.93f);
            break;
        case 'X':
            d = sd_segment(u, v, 0.12f, 0.07f, 0.82f, 0.93f);
            t = sd_segment(u, v, 0.82f, 0.07f, 0.12f, 0.93f);
            if (t < d) d = t;
            break;
        default:
            break;
    }
    return d;
}

static float glyph_advance(char ch) {
    switch (ch) {
        case 'I': return 0.36f;
        case 'L': return 0.86f;
        default:  return 0.96f;
    }
}

typedef struct {
    int w;
    int h;
    uint8_t *alpha;
} wordmark_t;

static void build_wordmark(wordmark_t *wm, const char *text, float glyph_h) {
    float tracking = 0.28f;
    float total_u = 0.0f;
    size_t len = strlen(text);
    for (size_t i = 0; i < len; i++) {
        total_u += glyph_advance(text[i]);
        if (i + 1 < len) total_u += tracking;
    }

    int pad = (int)ceilf(glyph_h * 0.20f) + 4;
    wm->w = (int)ceilf(total_u * glyph_h) + pad * 2;
    wm->h = (int)ceilf(glyph_h) + pad * 2;
    wm->alpha = (uint8_t *)calloc((size_t)wm->w * (size_t)wm->h, 1);
    if (!wm->alpha) return;

    float stroke_half = 0.066f; /* crisp bold architectural weight */
    float aa_px = 1.15f / glyph_h;

    float cur_u = 0.0f;
    for (size_t i = 0; i < len; i++) {
        char ch = text[i];
        float adv = glyph_advance(ch);
        int gx0 = pad + (int)floorf((cur_u - 0.16f) * glyph_h);
        int gx1 = pad + (int)ceilf((cur_u + adv + 0.16f) * glyph_h);
        int gy0 = pad - 2;
        int gy1 = pad + (int)ceilf(glyph_h) + 2;
        if (gx0 < 0) gx0 = 0;
        if (gx1 >= wm->w) gx1 = wm->w - 1;
        if (gy0 < 0) gy0 = 0;
        if (gy1 >= wm->h) gy1 = wm->h - 1;

        for (int y = gy0; y <= gy1; y++) {
            float v = ((float)(y - pad) + 0.5f) / glyph_h;
            for (int x = gx0; x <= gx1; x++) {
                float u = ((float)(x - pad) + 0.5f) / glyph_h - cur_u;
                float d = glyph_sdf(ch, u, v) - stroke_half;
                float cov = smoothstep(aa_px, -aa_px, d);
                if (cov > 0.0f) {
                    size_t idx = (size_t)y * (size_t)wm->w + (size_t)x;
                    uint8_t c8 = (uint8_t)(cov * 255.0f + 0.5f);
                    if (c8 > wm->alpha[idx]) wm->alpha[idx] = c8;
                }
            }
        }
        cur_u += adv + tracking;
    }
}

static void blit_wordmark_shimmer(fb_ctx_t *fb, const wordmark_t *wm, int ox, int oy,
                                  float alpha, float glint_pos) {
    if (!wm->alpha || alpha <= 0.002f) return;
    float inv_w = 1.0f / (float)(wm->w > 1 ? wm->w : 1);
    for (int y = 0; y < wm->h; y++) {
        int dy = oy + y;
        if ((unsigned)dy >= (unsigned)fb->h) continue;
        const uint8_t *arow = wm->alpha + (size_t)y * (size_t)wm->w;
        for (int x = 0; x < wm->w; x++) {
            uint8_t a8 = arow[x];
            if (!a8) continue;
            int dx = ox + x;
            if ((unsigned)dx >= (unsigned)fb->w) continue;
            float a = ((float)a8 / 255.0f) * alpha;
            float r = 238.0f, g = 250.0f, b = 245.0f;
            if (glint_pos > -0.35f && glint_pos < 1.35f) {
                float u = (float)x * inv_w;
                float dist = u - glint_pos;
                float s = expf(-(dist * dist) * 55.0f);
                /* Luminous emerald-white sweep across COLCHIX */
                r = r * (1.0f - 0.55f * s) + 120.0f * s;
                g = g + (255.0f - g) * s;
                b = b * (1.0f - 0.15f * s) + 45.0f * s;
            }
            blend_pixel_over(fb, dx, dy, r, g, b, a);
        }
    }
}

/* ---- Full 5x7 Bitmap Font (A-Z, 0-9, punctuation) for Quote & Telemetry ---- */
static void get_glyph_5x7(char c, uint8_t rows[7]) {
    memset(rows, 0, 7);
    switch (c) {
        case 'A': { uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'B': { uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; memcpy(rows,g,7); break; }
        case 'C': { uint8_t g[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; memcpy(rows,g,7); break; }
        case 'D': { uint8_t g[7]={0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}; memcpy(rows,g,7); break; }
        case 'E': { uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; memcpy(rows,g,7); break; }
        case 'F': { uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; memcpy(rows,g,7); break; }
        case 'G': { uint8_t g[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; memcpy(rows,g,7); break; }
        case 'H': { uint8_t g[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'I': { uint8_t g[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,g,7); break; }
        case 'J': { uint8_t g[7]={0x07,0x02,0x02,0x02,0x02,0x12,0x0C}; memcpy(rows,g,7); break; }
        case 'K': { uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; memcpy(rows,g,7); break; }
        case 'L': { uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; memcpy(rows,g,7); break; }
        case 'M': { uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'N': { uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'O': { uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
        case 'P': { uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; memcpy(rows,g,7); break; }
        case 'Q': { uint8_t g[7]={0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; memcpy(rows,g,7); break; }
        case 'R': { uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; memcpy(rows,g,7); break; }
        case 'S': { uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(rows,g,7); break; }
        case 'T': { uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
        case 'U': { uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
        case 'V': { uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(rows,g,7); break; }
        case 'W': { uint8_t g[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; memcpy(rows,g,7); break; }
        case 'X': { uint8_t g[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'Y': { uint8_t g[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
        case 'Z': { uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; memcpy(rows,g,7); break; }
        case '0': { uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; memcpy(rows,g,7); break; }
        case '1': { uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,g,7); break; }
        case '2': { uint8_t g[7]={0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}; memcpy(rows,g,7); break; }
        case '3': { uint8_t g[7]={0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}; memcpy(rows,g,7); break; }
        case '4': { uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; memcpy(rows,g,7); break; }
        case '5': { uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; memcpy(rows,g,7); break; }
        case '6': { uint8_t g[7]={0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
        case '7': { uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; memcpy(rows,g,7); break; }
        case '8': { uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
        case '9': { uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}; memcpy(rows,g,7); break; }
        case '\'': { uint8_t g[7]={0x04,0x04,0x08,0x00,0x00,0x00,0x00}; memcpy(rows,g,7); break; }
        case '"': { uint8_t g[7]={0x0A,0x0A,0x00,0x00,0x00,0x00,0x00}; memcpy(rows,g,7); break; }
        case '_': { uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x00,0x1F}; memcpy(rows,g,7); break; }
        case '-': { uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(rows,g,7); break; }
        case '.': { uint8_t g[7]={0x00,0x00,0x00,0x04,0x00,0x00,0x00}; memcpy(rows,g,7); break; }
        default: break;
    }
}

static void draw_bitmap_text(fb_ctx_t *fb, const char *str, int cx, int y_top,
                             int scale, int spacing, float r, float g, float b, float alpha) {
    if (alpha <= 0.002f) return;
    size_t len = strlen(str);
    int char_step = (5 + spacing) * scale;
    int total_w = (int)len * char_step - spacing * scale;
    int start_x = cx - total_w / 2;

    for (size_t i = 0; i < len; i++) {
        uint8_t rows[7];
        get_glyph_5x7(str[i], rows);
        int gx = start_x + (int)i * char_step;
        for (int ry = 0; ry < 7; ry++) {
            uint8_t bits = rows[ry];
            if (!bits) continue;
            for (int rx = 0; rx < 5; rx++) {
                if (bits & (1u << (4 - rx))) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            blend_pixel_over(fb, gx + rx * scale + sx, y_top + ry * scale + sy,
                                             r, g, b, alpha);
                        }
                    }
                }
            }
        }
    }
}

/* Subtle horizontal gradient hairline divider */
static void draw_divider(fb_ctx_t *fb, int cx, int y, int half_w,
                         float r, float g, float b, float alpha) {
    if (alpha <= 0.002f || half_w <= 0) return;
    for (int dx = -half_w; dx <= half_w; dx++) {
        float norm = 1.0f - fabsf((float)dx) / (float)half_w;
        float a = norm * norm * alpha;
        blend_pixel_add(fb, cx + dx, y, r * a, g * a, b * a);
        blend_pixel_add(fb, cx + dx, y + 1, r * a * 0.45f, g * a * 0.45f, b * a * 0.45f);
    }
}

/* Minimal macOS/SteamOS-style emerald pill progress track */
static void draw_progress_bar(fb_ctx_t *fb, int cx, int y_mid, int width, int height,
                              float progress, float alpha) {
    if (alpha <= 0.002f || width < 10) return;
    int x0 = cx - width / 2;
    int y0 = y_mid - height / 2;
    int fill_w = (int)((float)width * clampf(progress, 0.0f, 1.0f) + 0.5f);

    for (int dy = 0; dy < height; dy++) {
        int py = y0 + dy;
        for (int dx = 0; dx < width; dx++) {
            int px = x0 + dx;
            if (dx < fill_w) {
                float u = (float)dx / (float)width;
                float r = 12.0f + 34.0f * u;
                float g = 148.0f + 81.0f * u;
                float b = 108.0f + 57.0f * u;
                blend_pixel_over(fb, px, py, r, g, b, alpha);
            } else {
                blend_pixel_over(fb, px, py, 16.0f, 44.0f, 34.0f, alpha * 0.85f);
            }
        }
    }
    if (fill_w > 2 && fill_w < width) {
        draw_spark(fb, (float)(x0 + fill_w), (float)y_mid,
                   (float)height * 0.7f, (float)height * 3.8f,
                   240.0f, 255.0f, 248.0f,
                   46.0f, 229.0f, 165.0f, alpha * 0.85f);
    }
}

static void usage(void) {
    printf("Usage: colchix-splash [--duration MS] [--no-tty-lock] [--help]\n");
    printf("60 FPS native /dev/fb0 Monolith Ignition boot splash for Colchix AI.\n");
}

int main(int argc, char **argv) {
    double duration = 3.80;
    int lock_tty = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("colchix-splash 2.0 (Colchix Monolith Ignition / Skylake AVX2 /dev/fb0)\n");
            return 0;
        } else if (strcmp(argv[i], "--no-tty-lock") == 0) {
            lock_tty = 0;
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            int ms = atoi(argv[++i]);
            if (ms >= 500 && ms <= 15000) duration = (double)ms / 1000.0;
        }
    }

    atexit(cleanup_all);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);

    /* Hard watchdog so boot can NEVER hang even under slow emulation */
    alarm((unsigned int)ceil(duration) + 4u);

    g_fb_fd = open("/dev/fb0", O_RDWR);
    if (g_fb_fd < 0) {
        return 0; /* Headless / no framebuffer -> exit silently */
    }

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
        ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        return 0;
    }
    g_vinfo = vinfo;
    g_vinfo_valid = 1;

    if (vinfo.xres < 320 || vinfo.yres < 200 || vinfo.bits_per_pixel < 16) {
        return 0;
    }

    fb_ctx_t fb;
    memset(&fb, 0, sizeof(fb));
    fb.w = (int)vinfo.xres;
    fb.h = (int)vinfo.yres;
    fb.stride = (int)finfo.line_length;
    fb.bpp = (int)vinfo.bits_per_pixel;
    fb.bytes_pp = fb.bpp / 8;
    fb.r_off = vinfo.red.offset;   fb.r_len = vinfo.red.length;
    fb.g_off = vinfo.green.offset; fb.g_len = vinfo.green.length;
    fb.b_off = vinfo.blue.offset;  fb.b_len = vinfo.blue.length;
    if (fb.r_len == 0 || fb.r_len > 8 || fb.g_len == 0 || fb.g_len > 8 || fb.b_len == 0 || fb.b_len > 8) {
        return 0;
    }
    fb.fast_bgra32 = (fb.bytes_pp == 4 && fb.b_off == 0 && fb.g_off == 8 && fb.r_off == 16);
    fb.fast_rgba32 = (fb.bytes_pp == 4 && fb.r_off == 0 && fb.g_off == 8 && fb.b_off == 16);

    g_frame_bytes = (size_t)fb.stride * (size_t)fb.h;
    g_fb_map_len = finfo.smem_len > g_frame_bytes ? (size_t)finfo.smem_len : g_frame_bytes;

    g_fb_mem = (uint8_t *)mmap(NULL, g_fb_map_len, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
    if (g_fb_mem == MAP_FAILED) {
        g_fb_mem = NULL;
    }

    g_backbuf = (uint8_t *)calloc(1, g_frame_bytes);
    if (!g_backbuf) {
        return 0;
    }
    fb.buf = g_backbuf;

    /* Lock /dev/tty1 into KD_GRAPHICS so blinking cursor & console text never bleed through */
    if (lock_tty) {
        g_tty_fd = open("/dev/tty1", O_RDWR | O_NONBLOCK);
        if (g_tty_fd >= 0) {
            if (tcgetattr(g_tty_fd, &g_orig_termios) == 0) {
                g_termios_saved = 1;
                struct termios raw = g_orig_termios;
                raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
                tcsetattr(g_tty_fd, TCSANOW, &raw);
                tcflush(g_tty_fd, TCIFLUSH);
            }
            if (ioctl(g_tty_fd, KDSETMODE, KD_GRAPHICS) == 0) {
                g_tty_in_graphics = 1;
            }
        }
    }

    /* Precompute layout scaled cleanly to panel resolution */
    float min_dim = (float)(fb.w < fb.h ? fb.w : fb.h);
    float cx = (float)fb.w * 0.5f;
    float cy = (float)fb.h * 0.37f;
    float S = clampf(min_dim * 0.125f, 54.0f, 160.0f);

    aura_t aura;
    build_ambient_aura(&aura, (int)cx, (int)cy, S * 2.55f);

    monolith_t mono;
    build_monolith_body(&mono, S);

    float perim_rx[PERIM_HALF_N + 1];
    float perim_ry[PERIM_HALF_N + 1];
    build_half_perimeter(S, mono.cr, perim_rx, perim_ry);

    float word_h = clampf(min_dim * 0.056f, 24.0f, 84.0f);
    wordmark_t wm;
    build_wordmark(&wm, "COLCHIX", word_h);

    int quote_scale = (min_dim >= 1300.0f) ? 3 : ((min_dim >= 700.0f) ? 2 : 1);
    int sub_scale = (min_dim >= 900.0f) ? 2 : 1;
    int word_y = (int)(cy + S + min_dim * 0.055f);
    int div_y = word_y + wm.h + (int)(min_dim * 0.012f);
    int quote_y = div_y + (int)(min_dim * 0.028f);
    int div_hw = (int)(S * 1.45f);
    int bar_y = (int)((float)fb.h * 0.855f);
    int bar_w = (int)(min_dim * 0.34f);
    int bar_h = (min_dim >= 900.0f) ? 4 : 3;
    int sub_y = bar_y + (int)(min_dim * 0.026f);

    float arm = S * 0.44f;
    float bar_reach = S * 0.37f;
    float x_r = S * 0.072f;
    float b_r = S * 0.032f;

    double t_start = now_sec();
    const double frame_dt = 1.0 / 60.0;

    while (!g_stop) {
        double frame_begin = now_sec();
        double elapsed = frame_begin - t_start;
        if (elapsed >= duration) break;

        /* Normalized timeline scaled to 3.80s reference choreography */
        float u = (float)(elapsed / duration);
        float t = u * 3.80f;

        /* Graceful fade-in (0.00 -> 0.25s) and calm fade-out (3.25 -> 3.80s) */
        float master = smoothstep(0.0f, 0.25f, t) * (1.0f - smoothstep(3.25f, 3.80f, t));

        /* Clear backbuffer to deep OLED black */
        memset(g_backbuf, 0, g_frame_bytes);

        /* Ambient obsidian-emerald studio backdrop gently breathing behind monolith */
        float aura_breath = 0.85f + 0.15f * sinf(t * 2.1f);
        float aura_env = smoothstep(0.05f, 1.35f, t) * aura_breath * master;
        blit_ambient_aura(&fb, &aura, aura_env);

        /* Act I: Filled Colchix emerald glass monolith rises smoothly inside the laser frame (0.58s -> 1.35s) */
        float fill_u = ease_in_out_cubic((t - 0.58f) / 0.77f);
        float mono_sheen = (t >= 1.75f && t <= 2.95f) ? ((t - 1.75f) / 1.20f) * 1.6f - 0.3f : -1.0f;
        if (fill_u > 0.002f) {
            blit_monolith_fill(&fb, &mono, (int)cx, (int)cy, fill_u, mono_sheen, master);
        }

        /* Act I: Dual symmetric laser outline etching around rounded square (0.00s -> 1.20s, fades gently into rim) */
        float trace_u = ease_in_out_cubic(t / 1.08f);
        float laser_a = (1.0f - smoothstep(1.05f, 1.75f, t) * 0.78f) * master;
        if (trace_u > 0.002f && laser_a > 0.004f) {
            float max_f = trace_u * (float)PERIM_HALF_N;
            int max_i = (int)floorf(max_f);
            float frac = max_f - (float)max_i;
            float stroke_r = clampf(S * 0.018f, 1.4f, 3.0f);

            for (int i = 0; i < max_i && i < PERIM_HALF_N; i++) {
                float seg_age = (max_f - (float)i) / (float)PERIM_HALF_N;
                float trail = 0.55f + 0.45f * expf(-seg_age * 5.0f);
                draw_laser_segment(&fb,
                                   cx + perim_rx[i], cy + perim_ry[i],
                                   cx + perim_rx[i + 1], cy + perim_ry[i + 1],
                                   stroke_r, 46.0f, 229.0f, 165.0f, laser_a * trail);
                draw_laser_segment(&fb,
                                   cx - perim_rx[i], cy + perim_ry[i],
                                   cx - perim_rx[i + 1], cy + perim_ry[i + 1],
                                   stroke_r, 46.0f, 229.0f, 165.0f, laser_a * trail);
            }
            /* Leading laser sparks while perimeter is actively tracing */
            if (max_i < PERIM_HALF_N) {
                float tx = perim_rx[max_i] + (perim_rx[max_i + 1] - perim_rx[max_i]) * frac;
                float ty = perim_ry[max_i] + (perim_ry[max_i + 1] - perim_ry[max_i]) * frac;
                draw_laser_segment(&fb, cx + perim_rx[max_i], cy + perim_ry[max_i],
                                   cx + tx, cy + ty, stroke_r, 140.0f, 255.0f, 215.0f, laser_a);
                draw_laser_segment(&fb, cx - perim_rx[max_i], cy + perim_ry[max_i],
                                   cx - tx, cy + ty, stroke_r, 140.0f, 255.0f, 215.0f, laser_a);
                float spark_i = (1.0f - smoothstep(0.95f, 1.0f, trace_u)) * master;
                draw_spark(&fb, cx + tx, cy + ty, 2.8f, 16.0f,
                           255.0f, 255.0f, 255.0f, 46.0f, 229.0f, 165.0f, spark_i);
                draw_spark(&fb, cx - tx, cy + ty, 2.8f, 16.0f,
                           255.0f, 255.0f, 255.0f, 46.0f, 229.0f, 165.0f, spark_i);
            }
        }

        /* Act II: Single calm expanding rounded-square glass pulse when X locks at center (1.50s -> 2.55s) */
        if (t >= 1.50f && t <= 2.60f) {
            float pu = (t - 1.50f) / 1.05f;
            float scale_p = 1.0f + ease_out_cubic(pu) * 0.44f;
            float pa = (1.0f - pu) * (1.0f - pu) * 0.55f * master;
            draw_rounded_box_ring(&fb, cx, cy, S * scale_p, mono.cr * scale_p,
                                  clampf(S * 0.016f, 1.4f, 2.8f),
                                  46.0f, 229.0f, 165.0f, pa);
        }

        /* Act II: Precision sage-mint horizontal center bar expands symmetrically under the X (1.48s -> 2.02s) */
        float bar_u = ease_out_cubic((t - 1.48f) / 0.54f);
        if (bar_u > 0.002f) {
            float cur_bar = bar_reach * bar_u;
            draw_capsule_over(&fb, cx - cur_bar, cy, cx + cur_bar, cy,
                              b_r, 134.0f, 206.0f, 184.0f, master);
        }

        /* Act II: Crisp pure-white Colchix X draws smoothly across the monolith */
        float x1_u = ease_in_out_cubic((t - 1.06f) / 0.54f);
        if (x1_u > 0.002f) {
            float ex = -arm + (2.0f * arm) * x1_u;
            float ey = -arm + (2.0f * arm) * x1_u;
            draw_capsule_over(&fb, cx - arm, cy - arm, cx + ex, cy + ey,
                              x_r, 252.0f, 255.0f, 254.0f, master);
            if (x1_u < 0.98f) {
                draw_spark(&fb, cx + ex, cy + ey, 3.0f, 18.0f,
                           255.0f, 255.0f, 255.0f, 46.0f, 229.0f, 165.0f, (1.0f - x1_u) * 0.9f * master);
            }
        }

        float x2_u = ease_in_out_cubic((t - 1.24f) / 0.54f);
        if (x2_u > 0.002f) {
            float ex = arm - (2.0f * arm) * x2_u;
            float ey = -arm + (2.0f * arm) * x2_u;
            draw_capsule_over(&fb, cx + arm, cy - arm, cx + ex, cy + ey,
                              x_r, 252.0f, 255.0f, 254.0f, master);
            if (x2_u < 0.98f) {
                draw_spark(&fb, cx + ex, cy + ey, 3.0f, 18.0f,
                           255.0f, 255.0f, 255.0f, 46.0f, 229.0f, 165.0f, (1.0f - x2_u) * 0.9f * master);
            }
        }

        /* Act III: Bold geometric "COLCHIX" wordmark + sweeping shimmer + startup quote */
        float wm_u = smoothstep(1.76f, 2.38f, t);
        if (wm_u > 0.002f) {
            float slide = (1.0f - ease_out_cubic((t - 1.76f) / 0.62f)) * (min_dim * 0.018f);
            float glint_pos = (t >= 2.18f && t <= 3.15f) ? ((t - 2.18f) / 0.97f) * 1.6f - 0.3f : -1.0f;
            blit_wordmark_shimmer(&fb, &wm, (int)cx - wm.w / 2, word_y + (int)slide,
                                  wm_u * master, glint_pos);
        }

        float div_u = smoothstep(2.02f, 2.58f, t);
        if (div_u > 0.002f) {
            draw_divider(&fb, (int)cx, div_y, (int)((float)div_hw * ease_out_cubic(div_u)),
                         46.0f, 229.0f, 165.0f, div_u * 0.65f * master);
        }

        float q_u = smoothstep(2.18f, 2.78f, t);
        if (q_u > 0.002f) {
            draw_bitmap_text(&fb, "\"WHERE NO QUESTION CAN'T GO UNANSWERED\"",
                             (int)cx, quote_y, quote_scale, 2,
                             168.0f, 228.0f, 206.0f, q_u * master);
        }

        /* Minimal bottom emerald boot progress track & hardware telemetry */
        float bar_env = smoothstep(0.32f, 0.85f, t) * master;
        float bar_prog = ease_in_out_cubic((t - 0.32f) / 2.85f);
        if (bar_env > 0.002f) {
            draw_progress_bar(&fb, (int)cx, bar_y, bar_w, bar_h, bar_prog, bar_env * 0.92f);
            draw_bitmap_text(&fb, "COLCHIX_OS  .  THEMIS  .  SKYLAKE AVX2  .  LOCAL-FIRST",
                             (int)cx, sub_y, sub_scale, 2,
                             102.0f, 146.0f, 130.0f, bar_env * 0.88f);
        }

        /* Present off-screen back-buffer via pwrite() + FBIOPAN_DISPLAY (triggers i915drmfb FBC flush) */
#ifdef FBIO_WAITFORVSYNC
        {
            int zero = 0;
            (void)ioctl(g_fb_fd, FBIO_WAITFORVSYNC, &zero);
        }
#endif
        present_frame();

        /* Check for any keypress on tty1 to skip immediately */
        if (g_tty_fd >= 0) {
            struct pollfd pfd;
            pfd.fd = g_tty_fd;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                char dummy[16];
                if (read(g_tty_fd, dummy, sizeof(dummy)) > 0) {
                    break;
                }
            }
        }

        /* Pace cleanly to 60 FPS */
        double frame_spent = now_sec() - frame_begin;
        if (frame_spent < frame_dt) {
            double rem = frame_dt - frame_spent;
            struct timespec req;
            req.tv_sec = (time_t)rem;
            req.tv_nsec = (long)((rem - (double)req.tv_sec) * 1e9);
            nanosleep(&req, NULL);
        }
    }

    free(wm.alpha);
    free(mono.rgba);
    free(aura.inten);
    cleanup_all();
    return 0;
}
