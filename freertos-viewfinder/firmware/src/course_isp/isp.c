#include "isp.h"
#include <math.h>
#include <string.h>

typedef struct { int r, g, b; } pixel;

static int clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
static int bound(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int valid_frame(const isp_yuv_frame *f) {
    return f && f->data && f->width >= 2 && !(f->width & 1u) && f->height &&
           f->width <= 65535u && f->height <= 65535u &&
           f->stride >= (size_t)f->width * 2u &&
           (f->order == ISP_YUYV || f->order == ISP_UYVY);
}

void isp_config_default(isp_config *c) {
    unsigned i;
    if (!c) return;
    memset(c, 0, sizeof(*c));
    for (i = 0; i < 3; ++i) { c->gain_q8[i] = 256; c->matrix_q8[i * 3 + i] = 256; }
    for (i = 0; i < 256; ++i) c->gamma_lut[i] = (uint8_t)i;
    c->zoom_q8 = 256;
}

int isp_set_gamma(isp_config *c, float gamma) {
    unsigned i;
    if (!c || !(gamma > 0.0f) || !isfinite(gamma)) return -1;
    for (i = 0; i < 256; ++i)
        c->gamma_lut[i] = (uint8_t)clamp8((int)(powf(i / 255.0f, 1.0f / gamma) * 255.0f + 0.5f));
    return 0;
}

uint8_t isp_black_subtract(uint8_t value, uint8_t black_level) {
    return value > black_level ? (uint8_t)(value - black_level) : 0;
}

static pixel read_pixel(const isp_yuv_frame *f, unsigned x, unsigned y) {
    const uint8_t *p = f->data + (size_t)y * f->stride + (size_t)(x & ~1u) * 2u;
    int yy, u, v;
    pixel out;
    if (f->order == ISP_YUYV) { yy = p[(x & 1u) ? 2 : 0]; u = p[1]; v = p[3]; }
    else { yy = p[(x & 1u) ? 3 : 1]; u = p[0]; v = p[2]; }
    u -= 128; v -= 128;
    out.r = clamp8(yy + 359 * v / 256);
    out.g = clamp8(yy - (88 * u + 183 * v) / 256);
    out.b = clamp8(yy + 454 * u / 256);
    return out;
}

int isp_collect_statistics(const isp_yuv_frame *f, uint8_t black, isp_statistics *s) {
    unsigned x, y;
    if (!valid_frame(f) || !s) return -1;
    memset(s, 0, sizeof(*s));
    for (y = 0; y < f->height; ++y) for (x = 0; x < f->width; ++x) {
        pixel p = read_pixel(f, x, y);
        p.r = isp_black_subtract((uint8_t)p.r, black);
        p.g = isp_black_subtract((uint8_t)p.g, black);
        p.b = isp_black_subtract((uint8_t)p.b, black);
        s->r_sum += (unsigned)p.r; s->g_sum += (unsigned)p.g; s->b_sum += (unsigned)p.b;
        s->y_sum += (unsigned)((77 * p.r + 150 * p.g + 29 * p.b) / 256);
        ++s->count;
    }
    return 0;
}

int isp_estimate_black_level(const isp_yuv_frame *f, uint8_t max_mean,
                             uint8_t *black_level) {
    isp_statistics s;
    uint64_t r, g, b;
    if (!black_level || isp_collect_statistics(f, 0, &s) != 0) return -1;
    r = s.r_sum / s.count; g = s.g_sum / s.count; b = s.b_sum / s.count;
    if (r > max_mean || g > max_mean || b > max_mean) return -1;
    *black_level = (uint8_t)((r + g + b + 1u) / 3u);
    return 0;
}

int isp_gray_world_gains(const isp_statistics *s, uint16_t gains[3]) {
    uint64_t sum[3], mean;
    unsigned i;
    if (!s || !s->count || !gains) return -1;
    sum[0] = s->r_sum; sum[1] = s->g_sum; sum[2] = s->b_sum;
    mean = (sum[0] + sum[1] + sum[2]) / 3;
    for (i = 0; i < 3; ++i) {
        uint64_t g = sum[i] ? (mean * 256u / sum[i]) : 256u;
        gains[i] = (uint16_t)(g < 128u ? 128u : (g > 512u ? 512u : g));
    }
    return 0;
}

uint32_t isp_recommend_exposure(const isp_statistics *s, uint32_t cur,
                                 uint32_t lo, uint32_t hi, uint8_t target) {
    uint64_t avg, next;
    if (!s || !s->count || !lo || lo > hi) return cur;
    if (cur < lo) cur = lo;
    if (cur > hi) cur = hi;
    avg = s->y_sum / s->count;
    if (!avg) avg = 1;
    /* Limit each update to [0.5x, 2x] for a less abrupt controller. */
    next = (uint64_t)cur * target / avg;
    if (next < ((uint64_t)cur + 1u) / 2u) next = ((uint64_t)cur + 1u) / 2u;
    if (next > (uint64_t)cur * 2u) next = (uint64_t)cur * 2u;
    if (next < lo) next = lo;
    if (next > hi) next = hi;
    return (uint32_t)next;
}

static pixel correct(pixel p, const isp_config *c) {
    int v[3], o[3]; unsigned i, j;
    v[0] = isp_black_subtract((uint8_t)p.r, c->black_level);
    v[1] = isp_black_subtract((uint8_t)p.g, c->black_level);
    v[2] = isp_black_subtract((uint8_t)p.b, c->black_level);
    for (i = 0; i < 3; ++i) v[i] = clamp8((int)((int64_t)v[i] * c->gain_q8[i] / 256));
    if (c->matrix_q8[0] == 256 && c->matrix_q8[1] == 0 &&
        c->matrix_q8[2] == 0 && c->matrix_q8[3] == 0 &&
        c->matrix_q8[4] == 256 && c->matrix_q8[5] == 0 &&
        c->matrix_q8[6] == 0 && c->matrix_q8[7] == 0 &&
        c->matrix_q8[8] == 256) {
        o[0] = c->gamma_lut[clamp8(v[0])];
        o[1] = c->gamma_lut[clamp8(v[1])];
        o[2] = c->gamma_lut[clamp8(v[2])];
    } else for (i = 0; i < 3; ++i) {
        int64_t sum = 0;
        for (j = 0; j < 3; ++j) sum += (int64_t)c->matrix_q8[i * 3 + j] * v[j];
        o[i] = c->gamma_lut[clamp8((int)(sum / 256))];
    }
    p.r = o[0]; p.g = o[1]; p.b = o[2];
    return p;
}

/* The normal path keeps the complete 3x3 colour-matrix implementation.  The
 * camera's default matrix is the identity, though, and the 160x120 stream
 * leaves filtering and zoom disabled.  In that common configuration we can
 * process one source YUV pair at a time without the RGB scratch row.  Keeping
 * this as a separate helper also avoids testing the matrix nine times per
 * pixel while retaining the same black-level, gain and gamma operations. */
static int matrix_is_identity(const isp_config *c) {
    return c->matrix_q8[0] == 256 && c->matrix_q8[1] == 0 &&
           c->matrix_q8[2] == 0 && c->matrix_q8[3] == 0 &&
           c->matrix_q8[4] == 256 && c->matrix_q8[5] == 0 &&
           c->matrix_q8[6] == 0 && c->matrix_q8[7] == 0 &&
           c->matrix_q8[8] == 256;
}

static pixel correct_identity(pixel p, const isp_config *c) {
    int r = isp_black_subtract((uint8_t)p.r, c->black_level);
    int g = isp_black_subtract((uint8_t)p.g, c->black_level);
    int b = isp_black_subtract((uint8_t)p.b, c->black_level);
    /* Values are limited to 8-bit input and 9-bit gains, so a 32-bit
     * multiply is sufficient.  The shift is the exact truncating divide by
     * 256 used by the general path and avoids the RP2040's 64-bit helper. */
    r = clamp8((r * (int)c->gain_q8[0]) >> 8);
    g = clamp8((g * (int)c->gain_q8[1]) >> 8);
    b = clamp8((b * (int)c->gain_q8[2]) >> 8);
    p.r = c->gamma_lut[r];
    p.g = c->gamma_lut[g];
    p.b = c->gamma_lut[b];
    return p;
}

static pixel yuv_pixel(int y, int u, int v) {
    pixel p;
    u -= 128;
    v -= 128;
    p.r = clamp8(y + 359 * v / 256);
    p.g = clamp8(y - (88 * u + 183 * v) / 256);
    p.b = clamp8(y + 454 * u / 256);
    return p;
}

static pixel filtered(const uint8_t *scratch, unsigned w, unsigned x, int enabled) {
    pixel p = {0, 0, 0}; int dx, dy;
    if (!enabled) {
        const uint8_t *v = scratch + ((size_t)w + x) * 3u;
        p.r = v[0]; p.g = v[1]; p.b = v[2]; return p;
    }
    for (dy = 0; dy < 3; ++dy) for (dx = -1; dx <= 1; ++dx) {
        unsigned sx = (unsigned)bound((int)x + dx, 0, (int)w - 1);
        const uint8_t *v = scratch + ((size_t)dy * w + sx) * 3u;
        p.r += v[0]; p.g += v[1]; p.b += v[2];
    }
    p.r /= 9; p.g /= 9; p.b /= 9; return p;
}

static void encode_pair(pixel a, pixel b, isp_yuv_order order, uint8_t *out) {
    int y0 = (77*a.r + 150*a.g + 29*a.b) / 256;
    int y1 = (77*b.r + 150*b.g + 29*b.b) / 256;
    int r = (a.r+b.r)/2, g = (a.g+b.g)/2, bl = (a.b+b.b)/2;
    int u = 128 + (-43*r - 85*g + 128*bl)/256;
    int v = 128 + (128*r - 107*g - 21*bl)/256;
    if (order == ISP_YUYV) { out[0]=clamp8(y0); out[1]=clamp8(u); out[2]=clamp8(y1); out[3]=clamp8(v); }
    else { out[0]=clamp8(u); out[1]=clamp8(y0); out[2]=clamp8(v); out[3]=clamp8(y1); }
}

int isp_render_yuv_line(const isp_yuv_frame *f, const isp_config *c,
                        unsigned out_y, uint8_t *out, size_t out_len,
                        uint8_t *scratch, size_t scratch_len) {
    unsigned crop_w, crop_h, sx0, sy0, sy, row, x;
    if (!valid_frame(f) || !c || !out || !scratch || out_y >= f->height ||
        c->zoom_q8 < 256 || c->zoom_q8 > 2048 ||
        out_len < (size_t)f->width * 2u || scratch_len < (size_t)f->width * 9u) return -1;
    crop_w = (unsigned)((uint64_t)f->width * 256u / c->zoom_q8);
    crop_h = (unsigned)((uint64_t)f->height * 256u / c->zoom_q8);
    if (!crop_w) crop_w = 1;
    if (!crop_h) crop_h = 1;
    sx0 = (f->width - crop_w) / 2u; sy0 = (f->height - crop_h) / 2u;
    sy = sy0 + (unsigned)((uint64_t)out_y * crop_h / f->height);
    if (!c->filter_enabled && c->zoom_q8 == 256 && matrix_is_identity(c)) {
        const uint8_t *src = f->data + (size_t)sy * f->stride;
        /* Fast path for the normal camera mode.  Chroma is read once for the
         * pair, and no scratch row is written or read back. */
        for (x = 0; x < f->width; x += 2) {
            const uint8_t *p = src + (size_t)x * 2u;
            int y0, y1, u, v;
            pixel a, b;
            if (f->order == ISP_YUYV) {
                y0 = p[0]; u = p[1]; y1 = p[2]; v = p[3];
            } else {
                u = p[0]; y0 = p[1]; v = p[2]; y1 = p[3];
            }
            a = correct_identity(yuv_pixel(y0, u, v), c);
            b = correct_identity(yuv_pixel(y1, u, v), c);
            encode_pair(a, b, f->order, out + (size_t)x * 2u);
        }
        return 0;
    }
    if (!c->filter_enabled) {
        for (x = 0; x < f->width; ++x) {
            pixel p = correct(read_pixel(f, x, sy), c);
            uint8_t *v = scratch + ((size_t)f->width + x) * 3u;
            v[0] = (uint8_t)p.r; v[1] = (uint8_t)p.g; v[2] = (uint8_t)p.b;
        }
        for (x = 0; x < f->width; x += 2) {
            unsigned ax = sx0 + (unsigned)((uint64_t)x * crop_w / f->width);
            unsigned bx = sx0 + (unsigned)((uint64_t)(x + 1u) * crop_w / f->width);
            pixel a = filtered(scratch, f->width, ax, 0);
            pixel b = filtered(scratch, f->width, bx, 0);
            encode_pair(a, b, f->order, out + (size_t)x * 2u);
        }
        return 0;
    }
    for (row = 0; row < 3; ++row) {
        unsigned yy = (unsigned)bound((int)sy + (int)row - 1, 0, (int)f->height - 1);
        for (x = 0; x < f->width; ++x) {
            pixel p = correct(read_pixel(f, x, yy), c);
            uint8_t *v = scratch + ((size_t)row * f->width + x) * 3u;
            v[0]=(uint8_t)p.r; v[1]=(uint8_t)p.g; v[2]=(uint8_t)p.b;
        }
    }
    for (x = 0; x < f->width; x += 2) {
        unsigned ax = sx0 + (unsigned)((uint64_t)x * crop_w / f->width);
        unsigned bx = sx0 + (unsigned)((uint64_t)(x + 1u) * crop_w / f->width);
        pixel a = filtered(scratch, f->width, ax, c->filter_enabled);
        pixel b = filtered(scratch, f->width, bx, c->filter_enabled);
        encode_pair(a, b, f->order, out + (size_t)x * 2u);
    }
    return 0;
}
