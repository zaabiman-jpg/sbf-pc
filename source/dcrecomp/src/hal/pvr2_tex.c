/**
 * PowerVR2 texture decoding.
 *
 * A polygon's TCW (texture control word) says where the texture is, what
 * pixel format it uses and how it is laid out; its TSP word says how big it
 * is. This turns that into plain RGBA8 rows for OpenGL.
 *
 * Layouts handled: twiddled (the PVR's Morton order), VQ-compressed,
 * non-twiddled (scan order, optionally with the TEXT_CONTROL stride) and
 * mipmapped (only the largest level is decoded). Pixel formats: ARGB1555,
 * RGB565, ARGB4444, YUV422, and 4/8-bit palettised through the palette RAM
 * at 0x005F9000.
 *
 * VRAM is kept linearly in the 64-bit area's order, which is the order the
 * texture addresses in TCW use, so a texture address indexes it directly.
 */

#include "hal/pvr2.h"
#include "recompiler/sh4_cpu.h"
#include <string.h>
#include <stdint.h>

#define PAL_RAM_CTRL   0x005F8108
#define PAL_RAM_BASE   0x005F9000
#define TEXT_CONTROL   0x005F80E4

/* Interleave the bits of x: abc -> 0a0b0c. */
static uint32_t spread(uint32_t x) {
    x &= 0x3FF;
    x = (x | (x << 8)) & 0x00FF00FF;
    x = (x | (x << 4)) & 0x0F0F0F0F;
    x = (x | (x << 2)) & 0x33333333;
    x = (x | (x << 1)) & 0x55555555;
    return x;
}

/* Index of texel (x, y) in a twiddled w*h texture. The square of the smaller
 * side is twiddled (y in the low bit), and rectangles are a row or column of
 * such squares one after another. */
static uint32_t twiddle(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t m = w < h ? w : h;
    uint32_t mask = m - 1;
    uint32_t in = (spread(x & mask) << 1) | spread(y & mask);
    uint32_t block = (w > h) ? (x / m) : (y / m);
    return in + block * m * m;
}

static inline void put(uint8_t *p, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    p[0] = (uint8_t)r; p[1] = (uint8_t)g; p[2] = (uint8_t)b; p[3] = (uint8_t)a;
}

/* One 16-bit texel in format fmt (0 1555, 1 565, 2 4444). */
static void texel16(uint16_t c, int fmt, uint8_t *o) {
    switch (fmt) {
    case 0: {
        uint32_t r = (c >> 10) & 31, g = (c >> 5) & 31, b = c & 31;
        put(o, (r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2),
            (c & 0x8000) ? 255 : 0);
        break;
    }
    case 1: {
        uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
        put(o, (r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2), 255);
        break;
    }
    default: {
        uint32_t a = (c >> 12) & 15, r = (c >> 8) & 15, g = (c >> 4) & 15, b = c & 15;
        put(o, r * 17, g * 17, b * 17, a * 17);
        break;
    }
    }
}

static void palette_entry(uint32_t idx, uint8_t *o) {
    uint32_t v = dc_hw_peek_reg(PAL_RAM_BASE + (idx & 1023) * 4);
    switch (dc_hw_peek_reg(PAL_RAM_CTRL) & 3) {
    case 0: texel16((uint16_t)v, 0, o); break;
    case 1: texel16((uint16_t)v, 1, o); break;
    case 2: texel16((uint16_t)v, 2, o); break;
    default: put(o, (v >> 16) & 255, (v >> 8) & 255, v & 255, (v >> 24) & 255); break;
    }
}

static int clampi(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

static void yuv(int y, int u, int v, uint8_t *o) {
    int r = y + (int)(1.375f * (v - 128));
    int g = y - (int)(0.34375f * (u - 128)) - (int)(0.6875f * (v - 128));
    int b = y + (int)(1.71875f * (u - 128));
    put(o, clampi(r), clampi(g), clampi(b), 255);
}

/* Where the largest mip level starts, in texels before it (16bpp, 8bpp and
 * 4bpp share the texel count; the smallest level sits after three texels of
 * padding). For VQ the count is of index bytes. Size is 1 << n. */
static uint32_t mip_skip_texels(int n) {
    uint32_t t = 3;
    for (int k = 0; k < n; k++) t += 1u << (2 * k);
    return t;
}
static uint32_t mip_skip_vq(int n) {
    if (n == 0) return 0;
    uint32_t t = 1;
    for (int k = 1; k < n; k++) t += 1u << (2 * (k - 1));
    return t;
}

static int log2i(uint32_t v) { int n = 0; while ((1u << n) < v) n++; return n; }

static void tex_geometry(uint32_t tsp, uint32_t tcw, int *w, int *h,
                         uint32_t *addr, int *fmt, int *vq, int *twid, int *mip) {
    *w = 8 << ((tsp >> 3) & 7);
    *h = 8 << (tsp & 7);
    *addr = (tcw & 0x1FFFFF) << 3;
    *fmt = (tcw >> 27) & 7;
    *vq = (tcw >> 30) & 1;
    *mip = (tcw >> 31) & 1;
    /* Palettised textures are always twiddled; bit 26 is part of their
     * palette selector instead. */
    *twid = (*fmt == 5 || *fmt == 6) ? 1 : !((tcw >> 26) & 1);
    if (*mip) *h = *w;               /* mipmaps are square */
}

uint64_t pvr2_tex_hash(uint32_t tsp, uint32_t tcw) {
    int w, h, fmt, vq, twid, mip;
    uint32_t addr;
    tex_geometry(tsp, tcw, &w, &h, &addr, &fmt, &vq, &twid, &mip);
    uint32_t bytes;
    if (vq) bytes = 2048 + (uint32_t)(w * h) / 4 + 2048;
    else if (fmt == 5) bytes = (uint32_t)(w * h) / 2;
    else if (fmt == 6) bytes = (uint32_t)(w * h);
    else bytes = (uint32_t)(w * h) * 2;
    if (mip) bytes = bytes * 4 / 3 + 16;
    const uint8_t *vram = sh4_get_vram_ptr();
    if (!vram || addr >= DC_VRAM_SIZE) return 0;
    if (addr + bytes > DC_VRAM_SIZE) bytes = DC_VRAM_SIZE - addr;
    uint64_t hsh = 0xcbf29ce484222325ull ^ tcw ^ ((uint64_t)tsp << 32);
    const uint8_t *p = vram + addr;
    uint32_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t v; memcpy(&v, p + i, 8);
        hsh = (hsh ^ v) * 0x100000001b3ull;
        hsh ^= hsh >> 29;
    }
    for (; i < bytes; i++) hsh = (hsh ^ p[i]) * 0x100000001b3ull;
    /* Palettised textures also change when the palette does. */
    if (fmt == 5 || fmt == 6) {
        uint32_t sel = (tcw >> 21) & 63;
        uint32_t base = (fmt == 5) ? sel << 4 : (sel >> 4) << 8;
        uint32_t n = (fmt == 5) ? 16 : 256;
        for (uint32_t k = 0; k < n; k++)
            hsh = (hsh ^ dc_hw_peek_reg(PAL_RAM_BASE + ((base + k) & 1023) * 4)) * 0x100000001b3ull;
        hsh ^= dc_hw_peek_reg(PAL_RAM_CTRL);
    }
    return hsh;
}

int pvr2_tex_decode(uint32_t tsp, uint32_t tcw, uint8_t *out, int *pw, int *ph) {
    int w, h, fmt, vq, twid, mip;
    uint32_t addr;
    tex_geometry(tsp, tcw, &w, &h, &addr, &fmt, &vq, &twid, &mip);
    *pw = w; *ph = h;
    const uint8_t *vram = sh4_get_vram_ptr();
    if (!vram || addr >= DC_VRAM_SIZE) return 0;
    const uint32_t vmask = DC_VRAM_SIZE - 1;
    #define VB(o) (vram[(o) & vmask])
    #define VH(o) ((uint16_t)(VB(o) | (VB((o) + 1) << 8)))

    int n = log2i((uint32_t)w);
    uint32_t pal_sel = (tcw >> 21) & 63;

    if (vq) {
        /* 256-entry codebook of 2x2 blocks, then one index byte per block. */
        uint32_t book = addr;
        uint32_t idx = addr + 2048 + (mip ? mip_skip_vq(n) : 0);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                uint32_t bi = twid ? twiddle((uint32_t)x >> 1, (uint32_t)y >> 1, (uint32_t)w >> 1, (uint32_t)h >> 1)
                                   : (uint32_t)((y >> 1) * (w >> 1) + (x >> 1));
                uint32_t code = VB(idx + bi);
                uint32_t sub = ((x & 1) << 1) | (y & 1);
                uint8_t *o = out + ((size_t)y * w + x) * 4;
                if (fmt == 5 || fmt == 6) {
                    /* VQ over palette indices is rare; treat as 8-bit. */
                    palette_entry(VB(book + code * 8 + sub), o);
                } else {
                    uint16_t c = VH(book + code * 8 + sub * 2);
                    if (fmt <= 2) texel16(c, fmt, o);
                    else put(o, c >> 8, c >> 8, c >> 8, 255);
                }
            }
        }
        return 1;
    }

    uint32_t base = addr;
    if (mip) {
        uint32_t skip = mip_skip_texels(n);
        if (fmt == 5) base += skip / 2;
        else if (fmt == 6) base += skip;
        else base += skip * 2;
    }

    /* Non-twiddled textures may be laid out wider than they are drawn. */
    int stride = w;
    if (!twid && ((tcw >> 25) & 1))
        stride = (int)(dc_hw_peek_reg(TEXT_CONTROL) & 31) * 32;
    if (stride <= 0) stride = w;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t t = twid ? twiddle((uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h)
                              : (uint32_t)(y * stride + x);
            uint8_t *o = out + ((size_t)y * w + x) * 4;
            switch (fmt) {
            case 0: case 1: case 2: case 7:
                texel16(VH(base + t * 2), fmt == 7 ? 0 : fmt, o);
                break;
            case 3: {
                /* YUV422: U Y0 V Y1 per pair of texels (scan order). */
                uint32_t pair = twid ? t & ~1u : (uint32_t)(y * stride + (x & ~1));
                uint16_t w0 = VH(base + pair * 2), w1 = VH(base + pair * 2 + 2);
                int u = w0 & 255, y0 = w0 >> 8, v = w1 & 255, y1 = w1 >> 8;
                yuv((x & 1) ? y1 : y0, u, v, o);
                break;
            }
            case 4:   /* bump map: show it as grey */
                put(o, VB(base + t * 2 + 1), VB(base + t * 2 + 1), VB(base + t * 2 + 1), 255);
                break;
            case 5: {
                uint8_t b = VB(base + t / 2);
                uint32_t i = (t & 1) ? (b >> 4) : (b & 15);
                palette_entry((pal_sel << 4) | i, o);
                break;
            }
            case 6:
                palette_entry(((pal_sel >> 4) << 8) | VB(base + t), o);
                break;
            }
        }
    }
    #undef VB
    #undef VH
    return 1;
}
