/*
 * COLCHIX AI — 60 FPS Bare-Metal Framebuffer Boot Splash ("Neural Convergence")
 *
 * Pure C + musl, zero external libraries.
 * - Dynamic resolution & stride via FBIOGET_VSCREENINFO + FBIOGET_FSCREENINFO
 * - Off-screen RAM back-buffer + single memcpy per frame (zero flicker)
 * - Locks /dev/tty1 to KD_GRAPHICS while drawing; guaranteed black clear + KD_TEXT restore
 * - Strictly wall-clock driven (CLOCK_MONOTONIC, 1.85s default, any-key skip, 3s watchdog)
 * - Sub-pixel anti-aliased SDF geometric vector typography ("COLCHIX AI")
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

/* Xiaolin Wu anti-aliased additive line for razor-sharp neural synapse connections */
static void draw_line_aa(fb_ctx_t *fb, float x0, float y0, float x1, float y1,
                         float r, float g, float b, float alpha) {
    if (alpha <= 0.002f) return;
    int steep = fabsf(y1 - y0) > fabsf(x1 - x0);
    if (steep) {
        float tmp;
        tmp = x0; x0 = y0; y0 = tmp;
        tmp = x1; x1 = y1; y1 = tmp;
    }
    if (x0 > x1) {
        float tmp;
        tmp = x0; x0 = x1; x1 = tmp;
        tmp = y0; y0 = y1; y1 = tmp;
    }
    float dx = x1 - x0;
    float dy = y1 - y0;
    float grad = (dx < 1e-4f) ? 0.0f : dy / dx;

    int xstart = (int)floorf(x0 + 0.5f);
    int xend = (int)floorf(x1 + 0.5f);
    float intery = y0 + grad * ((float)xstart - x0);

    for (int x = xstart; x <= xend; x++) {
        int iy = (int)floorf(intery);
        float frac = intery - (float)iy;
        float a1 = (1.0f - frac) * alpha;
        float a2 = frac * alpha;
        if (steep) {
            blend_pixel_add(fb, iy,     x, r * a1, g * a1, b * a1);
            blend_pixel_add(fb, iy + 1, x, r * a2, g * a2, b * a2);
        } else {
            blend_pixel_add(fb, x, iy,     r * a1, g * a1, b * a1);
            blend_pixel_add(fb, x, iy + 1, r * a2, g * a2, b * a2);
        }
        intery += grad;
    }
}

/* Soft anti-aliased glowing disc / node */
static void draw_glow_node(fb_ctx_t *fb, float cx, float cy, float core_r, float halo_r,
                           float cr, float cg, float cb, float hr, float hg, float hb,
                           float intensity) {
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

    float inv_halo2 = 1.0f / (halo_r * halo_r * 0.22f + 1e-4f);
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y - cy;
        float dy2 = dy * dy;
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - cx;
            float d2 = dx * dx + dy2;
            if (d2 > halo_r * halo_r) continue;
            float d = sqrtf(d2);
            float halo = expf(-d2 * inv_halo2) * 0.65f;
            float core = smoothstep(core_r + 1.0f, core_r - 0.6f, d);
            float r = (hr * halo + cr * core) * intensity;
            float g = (hg * halo + cg * core) * intensity;
            float b = (hb * halo + cb * core) * intensity;
            blend_pixel_add(fb, x, y, r, g, b);
        }
    }
}

/* Crisp anti-aliased circular ring (precision orbit & radial inference pulse) */
static void draw_ring(fb_ctx_t *fb, float cx, float cy, float radius, float thickness,
                      float r, float g, float b, float alpha) {
    if (alpha <= 0.002f || radius <= 0.5f) return;
    float outer = radius + thickness + 1.5f;
    float inner = radius - thickness - 1.5f;
    if (inner < 0.0f) inner = 0.0f;
    float outer2 = outer * outer;
    float inner2 = inner * inner;

    int x0 = (int)floorf(cx - outer);
    int x1 = (int)ceilf(cx + outer);
    int y0 = (int)floorf(cy - outer);
    int y1 = (int)ceilf(cy + outer);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= fb->w) x1 = fb->w - 1;
    if (y1 >= fb->h) y1 = fb->h - 1;

    float inv_t2 = 1.0f / (thickness * thickness * 0.6f + 0.25f);
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y - cy;
        float dy2 = dy * dy;
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - cx;
            float d2 = dx * dx + dy2;
            if (d2 > outer2 || d2 < inner2) continue;
            float dist = fabsf(sqrtf(d2) - radius);
            float w = expf(-(dist * dist) * inv_t2) * alpha;
            if (w > 0.004f) {
                blend_pixel_add(fb, x, y, r * w, g * w, b * w);
            }
        }
    }
}

/* ---- SDF Sub-Pixel Anti-Aliased Geometric Vector Font for "COLCHIX AI" ---- */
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

/* Pre-rendered anti-aliased Colchix brand emblem (rounded emerald square + white X + center bar) */
typedef struct {
    int size;
    uint8_t *rgba; /* 4 bytes per pixel: R, G, B, A (0..255) */
} emblem_t;

static void build_colchix_emblem(emblem_t *em, float radius) {
    int half = (int)ceilf(radius * 0.78f) + 6;
    em->size = half * 2;
    em->rgba = (uint8_t *)calloc((size_t)em->size * (size_t)em->size * 4u, 1);
    if (!em->rgba) return;

    float S = radius * 0.68f;        /* half-width of rounded emerald square */
    float cr = S * 0.34f;            /* corner radius matching Colchix icon */
    float arm = S * 0.44f;           /* X arm reach */
    float bar = S * 0.36f;           /* center horizontal hairline reach */
    float x_r = S * 0.072f;          /* bold white X half-stroke */
    float b_r = S * 0.032f;          /* subtle mint center bar half-stroke */

    for (int y = 0; y < em->size; y++) {
        float py = (float)(y - half) + 0.5f;
        for (int x = 0; x < em->size; x++) {
            float px = (float)(x - half) + 0.5f;
            float d_box = sd_rounded_box(px, py, S, S, cr);
            float cov_box = smoothstep(1.2f, -1.2f, d_box);
            if (cov_box <= 0.001f) continue;

            /* Base deep Colchix emerald (#096B4F) + subtle crisp rim (#2EE5A5) */
            float rim = smoothstep(2.4f, 0.0f, fabsf(d_box + 0.6f)) * 0.42f;
            float r = 9.0f + 37.0f * rim;
            float g = 107.0f + 122.0f * rim;
            float b = 79.0f + 86.0f * rim;

            /* Subtle sage-mint horizontal center bar */
            float d_bar = sd_segment(px, py, -bar, 0.0f, bar, 0.0f) - b_r;
            float cov_bar = smoothstep(1.1f, -1.1f, d_bar);
            if (cov_bar > 0.0f) {
                r = r * (1.0f - cov_bar) + 128.0f * cov_bar;
                g = g * (1.0f - cov_bar) + 198.0f * cov_bar;
                b = b * (1.0f - cov_bar) + 178.0f * cov_bar;
            }

            /* Bold crisp pure white X with rounded caps */
            float d1 = sd_segment(px, py, -arm, -arm, arm, arm);
            float d2 = sd_segment(px, py,  arm, -arm, -arm, arm);
            float d_x = (d1 < d2 ? d1 : d2) - x_r;
            float cov_x = smoothstep(1.1f, -1.1f, d_x);
            if (cov_x > 0.0f) {
                r = r * (1.0f - cov_x) + 252.0f * cov_x;
                g = g * (1.0f - cov_x) + 255.0f * cov_x;
                b = b * (1.0f - cov_x) + 254.0f * cov_x;
            }

            size_t idx = ((size_t)y * (size_t)em->size + (size_t)x) * 4u;
            em->rgba[idx + 0] = (uint8_t)clampf(r + 0.5f, 0.0f, 255.0f);
            em->rgba[idx + 1] = (uint8_t)clampf(g + 0.5f, 0.0f, 255.0f);
            em->rgba[idx + 2] = (uint8_t)clampf(b + 0.5f, 0.0f, 255.0f);
            em->rgba[idx + 3] = (uint8_t)clampf(cov_box * 255.0f + 0.5f, 0.0f, 255.0f);
        }
    }
}

static void blit_emblem_alpha(fb_ctx_t *fb, const emblem_t *em, int cx, int cy, float alpha) {
    if (!em->rgba || alpha <= 0.002f) return;
    int ox = cx - em->size / 2;
    int oy = cy - em->size / 2;
    for (int y = 0; y < em->size; y++) {
        int dy = oy + y;
        if ((unsigned)dy >= (unsigned)fb->h) continue;
        const uint8_t *row = em->rgba + (size_t)y * (size_t)em->size * 4u;
        for (int x = 0; x < em->size; x++) {
            uint8_t a8 = row[x * 4 + 3];
            if (!a8) continue;
            int dx = ox + x;
            if ((unsigned)dx >= (unsigned)fb->w) continue;
            float a = ((float)a8 / 255.0f) * alpha;
            float sr = (float)row[x * 4 + 0];
            float sg = (float)row[x * 4 + 1];
            float sb = (float)row[x * 4 + 2];
            uint8_t *p = fb->buf + (size_t)dy * (size_t)fb->stride + (size_t)dx * (size_t)fb->bytes_pp;
            if (fb->fast_bgra32) {
                p[0] = (uint8_t)((float)p[0] * (1.0f - a) + sb * a + 0.5f);
                p[1] = (uint8_t)((float)p[1] * (1.0f - a) + sg * a + 0.5f);
                p[2] = (uint8_t)((float)p[2] * (1.0f - a) + sr * a + 0.5f);
                p[3] = 0xFF;
            } else {
                blend_pixel_add(fb, dx, dy, sr * a, sg * a, sb * a);
            }
        }
    }
}

/* Signed distance to circular arc centered at (cx,cy), radius rad, excluding gap around angle 0 (+/- half_gap_rad) */
static inline float sd_arc_c(float px, float py, float cx, float cy, float rad, float cos_gap, float sin_gap) {
    float x = px - cx;
    float y = fabsf(py - cy);
    /* If point lies in the right-side opening wedge (x > 0 and angle < half_gap), distance is to arc endpoint */
    if (x > 0.0f && y * cos_gap < x * sin_gap) {
        float ex = rad * cos_gap;
        float ey = rad * sin_gap;
        float dx = x - ex, dy = y - ey;
        return sqrtf(dx * dx + dy * dy);
    }
    return fabsf(sqrtf(x * x + y * y) - rad);
}

static float glyph_sdf(char ch, float u, float v) {
    /* u in [0, w_norm], v in [0, 1] */
    float d = 1e6f;
    float t;
    switch (ch) {
        case 'C':
            d = sd_arc_c(u, v, 0.48f, 0.50f, 0.44f, cosf(0.72f), sinf(0.72f));
            break;
        case 'O':
            d = fabsf(sqrtf((u - 0.48f) * (u - 0.48f) + (v - 0.50f) * (v - 0.50f)) - 0.44f);
            break;
        case 'L':
            d = sd_segment(u, v, 0.14f, 0.06f, 0.14f, 0.94f);
            t = sd_segment(u, v, 0.14f, 0.94f, 0.78f, 0.94f);
            if (t < d) d = t;
            break;
        case 'H':
            d = sd_segment(u, v, 0.14f, 0.06f, 0.14f, 0.94f);
            t = sd_segment(u, v, 0.80f, 0.06f, 0.80f, 0.94f);
            if (t < d) d = t;
            t = sd_segment(u, v, 0.14f, 0.50f, 0.80f, 0.50f);
            if (t < d) d = t;
            break;
        case 'I':
            d = sd_segment(u, v, 0.18f, 0.06f, 0.18f, 0.94f);
            break;
        case 'X':
            d = sd_segment(u, v, 0.12f, 0.06f, 0.82f, 0.94f);
            t = sd_segment(u, v, 0.82f, 0.06f, 0.12f, 0.94f);
            if (t < d) d = t;
            break;
        case 'A':
            d = sd_segment(u, v, 0.47f, 0.06f, 0.10f, 0.94f);
            t = sd_segment(u, v, 0.47f, 0.06f, 0.84f, 0.94f);
            if (t < d) d = t;
            t = sd_segment(u, v, 0.24f, 0.66f, 0.70f, 0.66f);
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
        case ' ': return 0.52f;
        case 'L': return 0.86f;
        default:  return 0.96f;
    }
}

typedef struct {
    int w;
    int h;
    uint8_t *alpha;  /* 0..255 coverage */
    uint8_t *accent; /* 0 = crisp white (COLCHIX), 1 = ice-cyan (AI) */
} wordmark_t;

static void build_wordmark(wordmark_t *wm, const char *text, float glyph_h) {
    float tracking = 0.22f;
    float total_u = 0.0f;
    size_t len = strlen(text);
    for (size_t i = 0; i < len; i++) {
        total_u += glyph_advance(text[i]);
        if (i + 1 < len && text[i] != ' ' && text[i + 1] != ' ') total_u += tracking;
    }

    int pad = (int)ceilf(glyph_h * 0.20f) + 4;
    wm->w = (int)ceilf(total_u * glyph_h) + pad * 2;
    wm->h = (int)ceilf(glyph_h) + pad * 2;
    wm->alpha = (uint8_t *)calloc((size_t)wm->w * (size_t)wm->h, 1);
    wm->accent = (uint8_t *)calloc((size_t)wm->w * (size_t)wm->h, 1);
    if (!wm->alpha || !wm->accent) return;

    float stroke_half = 0.052f; /* clean refined geometric stroke thickness */
    float aa_px = 1.15f / glyph_h;

    float cur_u = 0.0f;
    int seen_space = 0;
    for (size_t i = 0; i < len; i++) {
        char ch = text[i];
        float adv = glyph_advance(ch);
        if (ch == ' ') {
            seen_space = 1;
            cur_u += adv;
            continue;
        }
        int gx0 = pad + (int)floorf((cur_u - 0.15f) * glyph_h);
        int gx1 = pad + (int)ceilf((cur_u + adv + 0.15f) * glyph_h);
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
                    if (c8 > wm->alpha[idx]) {
                        wm->alpha[idx] = c8;
                        wm->accent[idx] = (uint8_t)(seen_space ? 1 : 0);
                    }
                }
            }
        }
        cur_u += adv;
        if (i + 1 < len && text[i + 1] != ' ') cur_u += tracking;
    }
}

static void blit_wordmark(fb_ctx_t *fb, const wordmark_t *wm, int ox, int oy, float alpha) {
    if (!wm->alpha || alpha <= 0.002f) return;
    for (int y = 0; y < wm->h; y++) {
        int dy = oy + y;
        if ((unsigned)dy >= (unsigned)fb->h) continue;
        const uint8_t *arow = wm->alpha + (size_t)y * (size_t)wm->w;
        const uint8_t *crow = wm->accent + (size_t)y * (size_t)wm->w;
        for (int x = 0; x < wm->w; x++) {
            uint8_t a8 = arow[x];
            if (!a8) continue;
            int dx = ox + x;
            if ((unsigned)dx >= (unsigned)fb->w) continue;
            float a = ((float)a8 / 255.0f) * alpha;
            if (crow[x]) {
                /* Colchix bright emerald accent for "AI" */
                blend_pixel_add(fb, dx, dy, 46.0f * a, 229.0f * a, 165.0f * a);
            } else {
                /* Crisp pure white for "COLCHIX" */
                blend_pixel_add(fb, dx, dy, 245.0f * a, 255.0f * a, 250.0f * a);
            }
        }
    }
}

/* ---- Compact 5x7 Bitmap Font for Subtle Hardware Telemetry Line ---- */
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
        case 'K': { uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; memcpy(rows,g,7); break; }
        case 'L': { uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; memcpy(rows,g,7); break; }
        case 'M': { uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'N': { uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'O': { uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
        case 'P': { uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; memcpy(rows,g,7); break; }
        case 'R': { uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; memcpy(rows,g,7); break; }
        case 'S': { uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(rows,g,7); break; }
        case 'T': { uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
        case 'U': { uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
        case 'V': { uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(rows,g,7); break; }
        case 'W': { uint8_t g[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; memcpy(rows,g,7); break; }
        case 'X': { uint8_t g[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; memcpy(rows,g,7); break; }
        case 'Y': { uint8_t g[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
        case '0': { uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; memcpy(rows,g,7); break; }
        case '1': { uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,g,7); break; }
        case '2': { uint8_t g[7]={0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}; memcpy(rows,g,7); break; }
        case '4': { uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; memcpy(rows,g,7); break; }
        case '6': { uint8_t g[7]={0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
        case '_': { uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x00,0x1F}; memcpy(rows,g,7); break; }
        case '-': { uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(rows,g,7); break; }
        case '.': { uint8_t g[7]={0x00,0x00,0x00,0x04,0x00,0x00,0x00}; memcpy(rows,g,7); break; } /* middle dot */
        default: break;
    }
}

static void draw_telemetry(fb_ctx_t *fb, const char *str, int cx, int y_top,
                           int scale, float r, float g, float b, float alpha) {
    if (alpha <= 0.002f) return;
    size_t len = strlen(str);
    int char_step = 7 * scale;
    int total_w = (int)len * char_step - 2 * scale;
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
                            blend_pixel_add(fb, gx + rx * scale + sx, y_top + ry * scale + sy,
                                            r * alpha, g * alpha, b * alpha);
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
    }
}

/* Neural constellation nodes */
#define INNER_NODES 8
#define OUTER_NODES 16
#define TOTAL_NODES (1 + INNER_NODES + OUTER_NODES)

typedef struct {
    float sx, sy;   /* initial scattered latent position (relative to center) */
    float tx, ty;   /* converged precision target position (relative to center) */
    float phase;
    int ring;       /* 0 = center, 1 = inner, 2 = outer */
} node_t;

static float hash01(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return (float)(x & 0xFFFFu) / 65535.0f;
}

static void init_nodes(node_t nodes[TOTAL_NODES], float R) {
    /* Node 0: Central nucleus */
    nodes[0].tx = 0.0f;
    nodes[0].ty = 0.0f;
    nodes[0].sx = 0.0f;
    nodes[0].sy = 0.0f;
    nodes[0].phase = 0.0f;
    nodes[0].ring = 0;

    for (int i = 0; i < INNER_NODES; i++) {
        int idx = 1 + i;
        float a = (float)i * (2.0f * (float)M_PI / INNER_NODES) - (float)M_PI * 0.5f;
        float r_t = R * 0.52f;
        nodes[idx].tx = cosf(a) * r_t;
        nodes[idx].ty = sinf(a) * r_t;
        float sa = a + (hash01((uint32_t)idx * 17u + 3u) - 0.5f) * 1.15f;
        float sr = R * (1.45f + hash01((uint32_t)idx * 31u + 7u) * 1.15f);
        nodes[idx].sx = cosf(sa) * sr;
        nodes[idx].sy = sinf(sa) * sr;
        nodes[idx].phase = hash01((uint32_t)idx * 43u) * 6.28f;
        nodes[idx].ring = 1;
    }

    for (int i = 0; i < OUTER_NODES; i++) {
        int idx = 1 + INNER_NODES + i;
        float a = (float)i * (2.0f * (float)M_PI / OUTER_NODES) - (float)M_PI * 0.5f;
        float r_t = R * 1.00f;
        nodes[idx].tx = cosf(a) * r_t;
        nodes[idx].ty = sinf(a) * r_t;
        float sa = a + (hash01((uint32_t)idx * 23u + 11u) - 0.5f) * 1.35f;
        float sr = R * (1.85f + hash01((uint32_t)idx * 37u + 19u) * 1.65f);
        nodes[idx].sx = cosf(sa) * sr;
        nodes[idx].sy = sinf(sa) * sr;
        nodes[idx].phase = hash01((uint32_t)idx * 59u) * 6.28f;
        nodes[idx].ring = 2;
    }
}

static void usage(void) {
    printf("Usage: colchix-splash [--duration MS] [--no-tty-lock] [--help]\n");
    printf("60 FPS native /dev/fb0 Neural Convergence boot splash for Colchix AI.\n");
}

int main(int argc, char **argv) {
    double duration = 1.85;
    int lock_tty = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("colchix-splash 1.0 (Skylake AVX2 /dev/fb0)\n");
            return 0;
        } else if (strcmp(argv[i], "--no-tty-lock") == 0) {
            lock_tty = 0;
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            int ms = atoi(argv[++i]);
            if (ms >= 300 && ms <= 10000) duration = (double)ms / 1000.0;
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
    alarm((unsigned int)ceil(duration) + 2u);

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

    /* Optional mmap fallback if pwrite is unavailable on a non-DRM fbdev driver */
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

    /* Precompute layout scaled cleanly to actual panel resolution */
    float min_dim = (float)(fb.w < fb.h ? fb.w : fb.h);
    float cx = (float)fb.w * 0.5f;
    float cy = (float)fb.h * 0.415f;
    float R = min_dim * 0.145f;

    node_t nodes[TOTAL_NODES];
    init_nodes(nodes, R);

    float word_h = clampf(min_dim * 0.052f, 24.0f, 84.0f);
    wordmark_t wm;
    build_wordmark(&wm, "COLCHIX AI", word_h);
    emblem_t em;
    build_colchix_emblem(&em, R);

    int sub_scale = (min_dim >= 1300.0f) ? 3 : ((min_dim >= 900.0f) ? 2 : 1);
    int word_y = (int)(cy + R * 1.42f);
    int div_y = word_y + wm.h + (int)(min_dim * 0.012f);
    int sub_y = div_y + (int)(min_dim * 0.022f);
    int div_hw = (int)(R * 1.55f);

    double t_start = now_sec();
    const double frame_dt = 1.0 / 60.0;

    float cur_x[TOTAL_NODES];
    float cur_y[TOTAL_NODES];

    while (!g_stop) {
        double frame_begin = now_sec();
        double elapsed = frame_begin - t_start;
        if (elapsed >= duration) break;

        /* Normalized timeline u in [0, 1] scaled against 1.85s reference choreography */
        float u = (float)(elapsed / duration);
        float t = u * 1.85f;

        /* Global master envelope: fast crisp fade-in, smooth fade-out at end */
        float master = smoothstep(0.0f, 0.12f, t) * (1.0f - smoothstep(1.56f, 1.85f, t));

        /* Clear off-screen back-buffer to pure black */
        memset(g_backbuf, 0, g_frame_bytes);

        /* Phase 1: Neural node convergence (0.00s -> 0.72s) */
        float conv = ease_out_cubic(t / 0.72f);
        float rot = (1.0f - conv) * 0.48f + t * 0.045f;
        float cos_r = cosf(rot);
        float sin_r = sinf(rot);

        for (int i = 0; i < TOTAL_NODES; i++) {
            float lx = nodes[i].sx + (nodes[i].tx - nodes[i].sx) * conv;
            float ly = nodes[i].sy + (nodes[i].ty - nodes[i].sy) * conv;
            cur_x[i] = cx + lx * cos_r - ly * sin_r;
            cur_y[i] = cy + lx * sin_r + ly * cos_r;
        }

        /* Precision geometric guide rings fade in as constellation locks (Colchix emerald) */
        float ring_a = smoothstep(0.35f, 0.85f, t) * 0.26f * master;
        draw_ring(&fb, cx, cy, R, 1.1f, 46.0f, 229.0f, 165.0f, ring_a);
        draw_ring(&fb, cx, cy, R * 0.52f, 0.9f, 9.0f, 135.0f, 98.0f, ring_a * 0.85f);

        /* Neural synapse edges (inner ring, outer ring, inner<->outer, center<->inner) */
        float link_a = smoothstep(0.22f, 0.78f, t) * master;
        float pulse_boost = 1.0f + 0.75f * expf(-powf((t - 0.82f) / 0.16f, 2.0f));
        if (link_a > 0.005f) {
            for (int i = 0; i < INNER_NODES; i++) {
                int a_idx = 1 + i;
                int b_idx = 1 + ((i + 1) % INNER_NODES);
                /* Center to inner */
                draw_line_aa(&fb, cur_x[0], cur_y[0], cur_x[a_idx], cur_y[a_idx],
                             46.0f, 229.0f, 165.0f, link_a * 0.36f * pulse_boost);
                /* Inner ring polygon */
                draw_line_aa(&fb, cur_x[a_idx], cur_y[a_idx], cur_x[b_idx], cur_y[b_idx],
                             16.0f, 170.0f, 125.0f, link_a * 0.28f * pulse_boost);
                /* Inner to two nearest outer nodes */
                int o1 = 1 + INNER_NODES + (i * 2);
                int o2 = 1 + INNER_NODES + ((i * 2 + 1) % OUTER_NODES);
                int o0 = 1 + INNER_NODES + ((i * 2 + OUTER_NODES - 1) % OUTER_NODES);
                draw_line_aa(&fb, cur_x[a_idx], cur_y[a_idx], cur_x[o1], cur_y[o1],
                             46.0f, 229.0f, 165.0f, link_a * 0.30f * pulse_boost);
                draw_line_aa(&fb, cur_x[a_idx], cur_y[a_idx], cur_x[o2], cur_y[o2],
                             12.0f, 145.0f, 105.0f, link_a * 0.20f * pulse_boost);
                draw_line_aa(&fb, cur_x[a_idx], cur_y[a_idx], cur_x[o0], cur_y[o0],
                             12.0f, 145.0f, 105.0f, link_a * 0.20f * pulse_boost);
            }
            for (int i = 0; i < OUTER_NODES; i++) {
                int a_idx = 1 + INNER_NODES + i;
                int b_idx = 1 + INNER_NODES + ((i + 1) % OUTER_NODES);
                draw_line_aa(&fb, cur_x[a_idx], cur_y[a_idx], cur_x[b_idx], cur_y[b_idx],
                             18.0f, 165.0f, 120.0f, link_a * 0.20f);
            }
        }

        /* Phase 2: Radial inference pulse outward (0.70s -> 1.38s) */
        if (t >= 0.70f && t <= 1.42f) {
            float pu = (t - 0.70f) / 0.68f;
            float pr = ease_out_cubic(pu) * R * 2.35f;
            float pa = (1.0f - pu) * (1.0f - pu) * 0.85f * master;
            draw_ring(&fb, cx, cy, pr, clampf(R * 0.032f, 2.0f, 6.0f),
                      46.0f, 229.0f, 165.0f, pa);
            if (pu > 0.10f) {
                float pu2 = (pu - 0.10f) / 0.90f;
                float pr2 = ease_out_cubic(pu2) * R * 1.85f;
                float pa2 = (1.0f - pu2) * (1.0f - pu2) * 0.40f * master;
                draw_ring(&fb, cx, cy, pr2, clampf(R * 0.018f, 1.2f, 3.5f),
                          200.0f, 255.0f, 235.0f, pa2);
            }
        }

        /* Render glowing neural nodes */
        float node_scale = clampf(min_dim / 900.0f, 0.75f, 1.8f);
        for (int i = 1; i < TOTAL_NODES; i++) {
            float shimmer = 0.85f + 0.15f * sinf(t * 7.0f + nodes[i].phase);
            float core_r = (nodes[i].ring == 1 ? 2.6f : 1.9f) * node_scale;
            float halo_r = (nodes[i].ring == 1 ? 11.0f : 7.5f) * node_scale;
            float inten = master * shimmer * (nodes[i].ring == 1 ? 0.95f : 0.78f);
            draw_glow_node(&fb, cur_x[i], cur_y[i], core_r, halo_r,
                           242.0f, 255.0f, 248.0f,
                           36.0f, 215.0f, 155.0f, inten);
        }

        /* Central nucleus bloom + crisp Colchix emerald badge reveal */
        float nuc_a = smoothstep(0.18f, 0.72f, t) * master;
        float nuc_flash = 1.0f + 0.9f * expf(-powf((t - 0.74f) / 0.15f, 2.0f));
        draw_glow_node(&fb, cur_x[0], cur_y[0],
                       4.6f * node_scale, 30.0f * node_scale * (0.85f + 0.25f * nuc_flash),
                       255.0f, 255.0f, 255.0f,
                       46.0f, 229.0f, 165.0f, clampf(nuc_a * nuc_flash, 0.0f, 1.2f));

        float em_a = smoothstep(0.62f, 0.96f, t) * master;
        if (em_a > 0.002f) {
            blit_emblem_alpha(&fb, &em, (int)cx, (int)cy, em_a);
        }

        /* Phase 3: Crisp "COLCHIX AI" vector wordmark + hardware telemetry bar */
        float text_u = smoothstep(0.74f, 1.16f, t);
        if (text_u > 0.002f) {
            float slide = (1.0f - ease_out_cubic((t - 0.74f) / 0.42f)) * (min_dim * 0.016f);
            int wx = (int)cx - wm.w / 2;
            int wy = word_y + (int)slide;
            blit_wordmark(&fb, &wm, wx, wy, text_u * master);

            float div_u = smoothstep(0.84f, 1.22f, t);
            draw_divider(&fb, (int)cx, div_y, (int)((float)div_hw * ease_out_cubic(div_u)),
                         46.0f, 229.0f, 165.0f, div_u * 0.55f * master);

            float sub_u = smoothstep(0.90f, 1.28f, t);
            draw_telemetry(&fb, "COLCHIX_OS  .  THEMIS  .  AVX2 16G  .  LOCAL-FIRST",
                           (int)cx, sub_y, sub_scale,
                           132.0f, 178.0f, 160.0f, sub_u * master);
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
    free(wm.accent);
    free(em.rgba);
    cleanup_all();
    return 0;
}
