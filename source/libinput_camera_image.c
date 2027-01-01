/* Camera frames to pixels: a baseline JPEG decoder and the YUV conversions.
 * No libogc, so `make test` covers it.
 *
 * Everything becomes rows of YUYV first, which is what the Wii's framebuffer
 * holds, and a row writer turns those into the output asked for. */

#ifdef HAVE_CAMERA

#include <stdlib.h>
#include <string.h>

#include "input_camera.h"
#include "libinput_camera_uvc.h"

/* ---- writing rows -------------------------------------------------------- */

typedef struct {
    cam_out out;
    uint8_t *dst;
    uint32_t stride;
    int width;
    bool full; /* JPEG's 0..255 luma, not video's 16..235 */
} row_sink;

/* Conversion tables for the range in `table_range`; 6 fraction bits. */
static int table_range = -1;
static int16_t tab_y[256], tab_rv[256], tab_gu[256], tab_gv[256], tab_bu[256];
static uint8_t tab_luma[256], tab_chroma[256]; /* full range to video range */
static uint8_t tab_clamp[1024];                /* -384 .. 639 */

static void make_tables(bool full)
{
    int i;

    if (table_range == (int)full) return;
    for (i = 0; i < 256; i++) {
        int c = i - 128;

        if (full) {
            tab_y[i] = (int16_t)(i * 64);
            tab_rv[i] = (int16_t)(c * 1402 * 64 / 1000);
            tab_gu[i] = (int16_t)(-c * 344 * 64 / 1000);
            tab_gv[i] = (int16_t)(-c * 714 * 64 / 1000);
            tab_bu[i] = (int16_t)(c * 1772 * 64 / 1000);
        } else {
            tab_y[i] = (int16_t)((i - 16) * 1164 * 64 / 1000);
            tab_rv[i] = (int16_t)(c * 1596 * 64 / 1000);
            tab_gu[i] = (int16_t)(-c * 392 * 64 / 1000);
            tab_gv[i] = (int16_t)(-c * 813 * 64 / 1000);
            tab_bu[i] = (int16_t)(c * 2017 * 64 / 1000);
        }
        tab_luma[i] = (uint8_t)(16 + (i * 219 + 127) / 255);
        tab_chroma[i] = (uint8_t)((i * 224 + 128 * 31 + 127) / 255);
    }
    for (i = 0; i < 1024; i++)
        tab_clamp[i] = (uint8_t)(i < 384 ? 0 : i > 384 + 255 ? 255 : i - 384);
    table_range = full;
}

static inline uint8_t clamp6(int v)
{
    return tab_clamp[((v + 32) >> 6) + 384];
}

static inline uint16_t pack565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void put_row(const row_sink *s, int y, const uint8_t *src)
{
    uint8_t *dst;
    int x;

    if (s->out == CAM_OUT_YUYV) {
        dst = s->dst + (uint32_t)y * s->stride;
        if (!s->full) {
            memcpy(dst, src, (size_t)s->width * 2);
            return;
        }
        for (x = 0; x < s->width; x += 2, src += 4, dst += 4) {
            dst[0] = tab_luma[src[0]];
            dst[1] = tab_chroma[src[1]];
            dst[2] = tab_luma[src[2]];
            dst[3] = tab_chroma[src[3]];
        }
        return;
    }

    if (s->out == CAM_OUT_GX_RGB565)
        dst = s->dst + (uint32_t)(y >> 2) * s->stride + (y & 3) * 8;
    else
        dst = s->dst + (uint32_t)y * s->stride;

    for (x = 0; x < s->width; x += 2, src += 4) {
        int y0 = tab_y[src[0]], y1 = tab_y[src[2]];
        int r = tab_rv[src[3]], g = tab_gu[src[1]] + tab_gv[src[3]], b = tab_bu[src[1]];
        uint8_t r0 = clamp6(y0 + r), g0 = clamp6(y0 + g), b0 = clamp6(y0 + b);
        uint8_t r1 = clamp6(y1 + r), g1 = clamp6(y1 + g), b1 = clamp6(y1 + b);

        if (s->out == CAM_OUT_RGB24) {
            dst[0] = r0;
            dst[1] = g0;
            dst[2] = b0;
            dst[3] = r1;
            dst[4] = g1;
            dst[5] = b1;
            dst += 6;
        } else {
            ((uint16_t *)(void *)dst)[0] = pack565(r0, g0, b0);
            ((uint16_t *)(void *)dst)[1] = pack565(r1, g1, b1);
            dst += 4;
            /* past the second pair of a tile, on to the next tile */
            if (s->out == CAM_OUT_GX_RGB565 && (x & 2)) dst += 24;
        }
    }
}

/* ---- JPEG ---------------------------------------------------------------- */

#define HUFF_FAST 9

typedef struct {
    uint16_t fast[1 << HUFF_FAST]; /* length << 8 | symbol, 0 when longer */
    int32_t maxcode[18];           /* left-aligned to 16 bits, exclusive */
    int32_t delta[17];
    uint8_t symbols[256];
    bool set;
} huff_table;

typedef struct {
    uint8_t id, h, v, tq, td, ta;
    int pred;
    int stride, rows; /* of the plane holding one row of MCUs */
    uint8_t *plane;
} jpeg_comp;

typedef struct {
    const uint8_t *p, *end;
    uint32_t bits;
    int nbits;
    bool marker; /* ran into one: zeros from here on */
    int starved; /* zero bytes made up */
    uint16_t quant[4][64];
    uint8_t quant_set;
    huff_table dc[4], ac[4];
    jpeg_comp comp[3];
    int ncomp, width, height, hmax, vmax, restart;
} jpeg;

static const uint8_t zigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* The standard's own Huffman tables (T.81 Annex K) as a DHT segment.  Most
 * webcams use them without sending them. */
static const uint8_t standard_dht[420] = {
    0xFF, 0xC4, 0x01, 0xA2,
    /* luma DC */
    0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
    /* luma AC */
    0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7D, 0x01, 0x02,
    0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
    0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16,
    0x17, 0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44,
    0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67,
    0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A,
    0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2,
    0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3,
    0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2,
    0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA,
    /* chroma DC */
    0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
    /* chroma AC */
    0x11, 0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00, 0x01,
    0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
    0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34,
    0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43,
    0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66,
    0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9,
    0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA,
    0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2,
    0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA};

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static bool build_huff(huff_table *t, const uint8_t *counts, const uint8_t *symbols, int total)
{
    int len, i, k = 0;
    int32_t code = 0;

    memset(t, 0, sizeof(*t));
    memcpy(t->symbols, symbols, (size_t)total);
    for (len = 1; len <= 16; len++) {
        t->delta[len] = k - code;
        for (i = 0; i < counts[len - 1]; i++, k++, code++) {
            if (code >= (1 << len)) return false;
            if (len <= HUFF_FAST) {
                int first = code << (HUFF_FAST - len), n = 1 << (HUFF_FAST - len), j;

                for (j = 0; j < n; j++)
                    t->fast[first + j] = (uint16_t)((len << 8) | symbols[k]);
            }
        }
        t->maxcode[len] = code << (16 - len);
        code <<= 1;
    }
    t->maxcode[17] = INT32_MAX;
    t->set = true;
    return true;
}

static bool read_dht(jpeg *j, const uint8_t *p, int len)
{
    while (len >= 17) {
        int total = 0, i;
        huff_table *t;

        for (i = 1; i <= 16; i++)
            total += p[i];
        if (total > 256 || 17 + total > len || (p[0] >> 4) > 1 || (p[0] & 15) > 3) return false;
        t = (p[0] >> 4) ? &j->ac[p[0] & 15] : &j->dc[p[0] & 15];
        if (!build_huff(t, p + 1, p + 17, total)) return false;
        p += 17 + total;
        len -= 17 + total;
    }
    return true;
}

static bool read_dqt(jpeg *j, const uint8_t *p, int len)
{
    while (len >= 65) {
        int wide = p[0] >> 4, id = p[0] & 15, i;

        if (wide > 1 || id > 3 || len < 1 + 64 * (wide + 1)) return false;
        for (i = 0; i < 64; i++)
            j->quant[id][i] = wide ? be16(p + 1 + 2 * i) : p[1 + i];
        j->quant_set |= (uint8_t)(1 << id);
        p += 1 + 64 * (wide + 1);
        len -= 1 + 64 * (wide + 1);
    }
    return true;
}

static int read_sof(jpeg *j, const uint8_t *p, int len)
{
    int i;

    if (len < 6 || j->ncomp) return CAM_EDATA;
    if (p[0] != 8) return CAM_ENOTSUP;
    j->height = be16(p + 1);
    j->width = be16(p + 3);
    j->ncomp = p[5];
    if (j->ncomp != 1 && j->ncomp != 3) return CAM_ENOTSUP;
    if (!j->width || !j->height || len < 6 + 3 * j->ncomp) return CAM_EDATA;
    for (i = 0; i < j->ncomp; i++) {
        jpeg_comp *c = &j->comp[i];

        c->id = p[6 + 3 * i];
        c->h = p[7 + 3 * i] >> 4;
        c->v = p[7 + 3 * i] & 15;
        c->tq = p[8 + 3 * i];
        if (!c->h || c->h > 4 || !c->v || c->v > 4 || c->tq > 3) return CAM_EDATA;
        if (j->ncomp == 1) c->h = c->v = 1; /* the factors mean nothing then */
        if (c->h > j->hmax) j->hmax = c->h;
        if (c->v > j->vmax) j->vmax = c->v;
    }
    return CAM_OK;
}

static void fill_bits(jpeg *j)
{
    while (j->nbits <= 24) {
        uint32_t b = 0;

        if (!j->marker && j->p < j->end) {
            b = *j->p;
            if (b == 0xFF) {
                uint8_t next = j->p + 1 < j->end ? j->p[1] : 0xD9;

                if (next == 0) {
                    j->p += 2;
                } else if (next == 0xFF) {
                    j->p++; /* fill byte */
                    continue;
                } else {
                    j->marker = true;
                    b = 0;
                    j->starved++;
                }
            } else {
                j->p++;
            }
        } else {
            j->starved++;
        }
        j->bits |= b << (24 - j->nbits);
        j->nbits += 8;
    }
}

static inline int get_symbol(jpeg *j, const huff_table *t)
{
    uint32_t f;
    int32_t code;
    int len;

    if (j->nbits < 16) fill_bits(j);
    f = t->fast[j->bits >> (32 - HUFF_FAST)];
    if (f) {
        len = (int)(f >> 8);
        j->bits <<= len;
        j->nbits -= len;
        return (int)(f & 255);
    }
    code = (int32_t)(j->bits >> 16);
    for (len = HUFF_FAST + 1; code >= t->maxcode[len]; len++)
        ;
    if (len > 16) return -1;
    code = (code >> (16 - len)) + t->delta[len];
    j->bits <<= len;
    j->nbits -= len;
    return t->symbols[code & 255];
}

/* `n` more bits as a JPEG signed value; n is 1..15. */
static inline int get_value(jpeg *j, int n)
{
    int v;

    if (j->nbits < n) fill_bits(j);
    v = (int)(j->bits >> (32 - n));
    j->bits <<= n;
    j->nbits -= n;
    return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v;
}

/* The Chen-Wang integer IDCT.  Unsigned, so that damaged data wraps around
 * instead of overflowing. */
#define W1          2841u
#define W2          2676u
#define W3          2408u
#define W5          1609u
#define W6          1108u
#define W7          565u
#define SAR(x, n)   ((uint32_t)((int32_t)(x) >> (n)))
#define CLAMP255(x) ((uint8_t)((x) < 0 ? 0 : (x) > 255 ? 255 : (x)))

static void idct_row(int32_t *b)
{
    uint32_t x0, x1 = (uint32_t)b[4] << 11, x2 = (uint32_t)b[6], x3 = (uint32_t)b[2], x4 = (uint32_t)b[1];
    uint32_t x5 = (uint32_t)b[7], x6 = (uint32_t)b[5], x7 = (uint32_t)b[3], x8;

    if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
        b[0] = b[1] = b[2] = b[3] = b[4] = b[5] = b[6] = b[7] = b[0] * 8;
        return;
    }
    x0 = ((uint32_t)b[0] << 11) + 128;
    x8 = W7 * (x4 + x5);
    x4 = x8 + (W1 - W7) * x4;
    x5 = x8 - (W1 + W7) * x5;
    x8 = W3 * (x6 + x7);
    x6 = x8 - (W3 - W5) * x6;
    x7 = x8 - (W3 + W5) * x7;
    x8 = x0 + x1;
    x0 -= x1;
    x1 = W6 * (x3 + x2);
    x2 = x1 - (W2 + W6) * x2;
    x3 = x1 + (W2 - W6) * x3;
    x1 = x4 + x6;
    x4 -= x6;
    x6 = x5 + x7;
    x5 -= x7;
    x7 = x8 + x3;
    x8 -= x3;
    x3 = x0 + x2;
    x0 -= x2;
    x2 = SAR(181u * (x4 + x5) + 128, 8);
    x4 = SAR(181u * (x4 - x5) + 128, 8);
    b[0] = (int32_t)SAR(x7 + x1, 8);
    b[1] = (int32_t)SAR(x3 + x2, 8);
    b[2] = (int32_t)SAR(x0 + x4, 8);
    b[3] = (int32_t)SAR(x8 + x6, 8);
    b[4] = (int32_t)SAR(x8 - x6, 8);
    b[5] = (int32_t)SAR(x0 - x4, 8);
    b[6] = (int32_t)SAR(x3 - x2, 8);
    b[7] = (int32_t)SAR(x7 - x1, 8);
}

static inline uint8_t pixel(uint32_t x)
{
    int v = ((int32_t)x >> 14) + 128;

    return CLAMP255(v);
}

static void idct_col(const int32_t *b, uint8_t *out, int stride)
{
    uint32_t x0, x1 = (uint32_t)b[8 * 4] << 8, x2 = (uint32_t)b[8 * 6], x3 = (uint32_t)b[8 * 2];
    uint32_t x4 = (uint32_t)b[8 * 1], x5 = (uint32_t)b[8 * 7], x6 = (uint32_t)b[8 * 5], x7 = (uint32_t)b[8 * 3], x8;
    int i;

    if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
        int v = ((b[0] + 32) >> 6) + 128;
        uint8_t c = CLAMP255(v);

        for (i = 0; i < 8; i++, out += stride)
            *out = c;
        return;
    }
    x0 = ((uint32_t)b[0] << 8) + 8192;
    x8 = W7 * (x4 + x5) + 4;
    x4 = SAR(x8 + (W1 - W7) * x4, 3);
    x5 = SAR(x8 - (W1 + W7) * x5, 3);
    x8 = W3 * (x6 + x7) + 4;
    x6 = SAR(x8 - (W3 - W5) * x6, 3);
    x7 = SAR(x8 - (W3 + W5) * x7, 3);
    x8 = x0 + x1;
    x0 -= x1;
    x1 = W6 * (x3 + x2) + 4;
    x2 = SAR(x1 - (W2 + W6) * x2, 3);
    x3 = SAR(x1 + (W2 - W6) * x3, 3);
    x1 = x4 + x6;
    x4 -= x6;
    x6 = x5 + x7;
    x5 -= x7;
    x7 = x8 + x3;
    x8 -= x3;
    x3 = x0 + x2;
    x0 -= x2;
    x2 = SAR(181u * (x4 + x5) + 128, 8);
    x4 = SAR(181u * (x4 - x5) + 128, 8);
    out[0] = pixel(x7 + x1);
    out[stride] = pixel(x3 + x2);
    out[stride * 2] = pixel(x0 + x4);
    out[stride * 3] = pixel(x8 + x6);
    out[stride * 4] = pixel(x8 - x6);
    out[stride * 5] = pixel(x0 - x4);
    out[stride * 6] = pixel(x3 - x2);
    out[stride * 7] = pixel(x7 - x1);
}

static bool decode_block(jpeg *j, jpeg_comp *c, uint8_t *out)
{
    const uint16_t *q = j->quant[c->tq];
    int32_t b[64];
    int s, k, i, last = 0;

    s = get_symbol(j, &j->dc[c->td]);
    if (s < 0 || s > 11) return false;
    if (s) c->pred += get_value(j, s);
    if (c->pred < -32768 || c->pred > 32767) return false;

    memset(b, 0, sizeof(b));
    b[0] = c->pred * q[0];
    for (k = 1; k < 64; k++) {
        s = get_symbol(j, &j->ac[c->ta]);
        if (s < 0) return false;
        if (!(s & 15)) {
            if (s != 0xF0) break;
            k += 15;
            continue;
        }
        k += s >> 4;
        if (k > 63) return false;
        i = zigzag[k];
        b[i] = get_value(j, s & 15) * q[k];
        if (i > last) last = i;
    }

    if (!last) {
        int v = ((b[0] + 4) >> 3) + 128;
        uint8_t px = CLAMP255(v);

        for (i = 0; i < 8; i++, out += c->stride)
            memset(out, px, 8);
        return true;
    }
    for (i = 0; i < 64; i += 8)
        if (i <= last) idct_row(b + i);
    for (i = 0; i < 8; i++)
        idct_col(b + i, out + i, c->stride);
    return true;
}

static bool next_restart(jpeg *j)
{
    int i;

    j->bits = 0;
    j->nbits = 0;
    j->marker = false;
    j->starved = 0;
    for (i = 0; i < j->ncomp; i++)
        j->comp[i].pred = 0;
    while (j->p + 1 < j->end) {
        if (j->p[0] == 0xFF && j->p[1] >= 0xD0 && j->p[1] <= 0xD7) {
            j->p += 2;
            return true;
        }
        if (j->p[0] == 0xFF && j->p[1] == 0xD9) return false;
        j->p++;
    }
    return false;
}

/* Rows `first`.. of the picture, out of the planes for one row of MCUs. */
static void emit_rows(const jpeg *j, const row_sink *sink, int first, uint8_t *line)
{
    const jpeg_comp *cy = &j->comp[0], *cb = &j->comp[1], *cr = &j->comp[2];
    int rows = 8 * j->vmax, y, x;

    for (y = 0; y < rows && first + y < j->height; y++) {
        const uint8_t *py = cy->plane + y * cy->v / j->vmax * cy->stride;
        uint8_t *o = line;

        if (j->ncomp == 1) {
            for (x = 0; x < j->width; x++) {
                *o++ = py[x];
                *o++ = 128;
            }
        } else {
            const uint8_t *pb = cb->plane + y * cb->v / j->vmax * cb->stride;
            const uint8_t *pr = cr->plane + y * cr->v / j->vmax * cr->stride;

            if (cy->h == j->hmax && j->hmax == 2 && cb->h == 1 && cr->h == 1) {
                for (x = 0; x < j->width; x += 2) { /* 4:2:2 and 4:2:0 */
                    *o++ = *py++;
                    *o++ = *pb++;
                    *o++ = *py++;
                    *o++ = *pr++;
                }
            } else {
                for (x = 0; x < j->width; x += 2) {
                    *o++ = py[x * cy->h / j->hmax];
                    *o++ = pb[x * cb->h / j->hmax];
                    *o++ = py[(x + 1) * cy->h / j->hmax];
                    *o++ = pr[x * cr->h / j->hmax];
                }
            }
        }
        put_row(sink, first + y, line);
    }
}

static int decode_scan(jpeg *j, const row_sink *sink)
{
    int mcu_w = 8 * j->hmax, mcu_h = 8 * j->vmax;
    int across = (j->width + mcu_w - 1) / mcu_w, down = (j->height + mcu_h - 1) / mcu_h;
    int mx, my, i, bx, by, left = j->restart;
    uint32_t need = (uint32_t)(across * mcu_w + 2) * 2, at = 0;
    uint8_t *mem, *line;
    int ret = CAM_OK;

    for (i = 0; i < j->ncomp; i++)
        need += (uint32_t)(across * 8 * j->comp[i].h) * (uint32_t)(8 * j->comp[i].v);
    mem = malloc(need);
    if (!mem) return CAM_ENOMEM;
    memset(mem, 128, need);
    for (i = 0; i < j->ncomp; i++) {
        jpeg_comp *c = &j->comp[i];

        c->stride = across * 8 * c->h;
        c->plane = mem + at;
        at += (uint32_t)c->stride * (uint32_t)(8 * c->v);
    }
    line = mem + at;

    for (my = 0; my < down && ret == CAM_OK; my++) {
        for (mx = 0; mx < across; mx++) {
            if (j->restart && left-- == 0) {
                if (!next_restart(j)) {
                    ret = CAM_EDATA;
                    break;
                }
                left = j->restart - 1;
            }
            for (i = 0; i < j->ncomp; i++) {
                jpeg_comp *c = &j->comp[i];

                for (by = 0; by < c->v; by++)
                    for (bx = 0; bx < c->h; bx++)
                        if (ret == CAM_OK && !decode_block(j, c, c->plane + (mx * c->h + bx) * 8 + by * 8 * c->stride))
                            ret = CAM_EDATA;
            }
            /* more made-up data than a lookahead explains: it was cut short */
            if (j->starved > 8) ret = CAM_EDATA;
            if (ret != CAM_OK) break;
        }
        emit_rows(j, sink, my * mcu_h, line);
    }
    free(mem);
    return ret;
}

static int read_sos(jpeg *j, const uint8_t *p, int len)
{
    int i, k;

    if (!j->ncomp || len < 1 || p[0] != j->ncomp) return j->ncomp && len ? CAM_ENOTSUP : CAM_EDATA;
    if (len < 4 + 2 * j->ncomp) return CAM_EDATA;
    for (i = 0; i < j->ncomp; i++) {
        jpeg_comp *c = NULL;

        for (k = 0; k < j->ncomp; k++)
            if (j->comp[k].id == p[1 + 2 * i]) c = &j->comp[k];
        if (!c) return CAM_EDATA;
        c->td = p[2 + 2 * i] >> 4;
        c->ta = p[2 + 2 * i] & 15;
        if (c->td > 3 || c->ta > 3) return CAM_EDATA;
    }
    for (i = 0; i < j->ncomp; i++) {
        const jpeg_comp *c = &j->comp[i];

        if (!j->dc[c->td].set || !j->ac[c->ta].set || !(j->quant_set & (1 << c->tq))) return CAM_EDATA;
    }
    return CAM_OK;
}

static int decode_jpeg(const cam_frame *f, const row_sink *sink)
{
    static jpeg state; /* too big for a thread's stack */
    jpeg *j = &state;
    const uint8_t *p = f->data, *end = f->data + f->size;
    int ret;

    memset(j, 0, sizeof(*j));
    if (f->size < 4 || p[0] != 0xFF || p[1] != 0xD8) return CAM_EDATA;
    if (!read_dht(j, standard_dht + 4, sizeof(standard_dht) - 4)) return CAM_EDATA;
    p += 2;

    while (end - p >= 4) {
        uint8_t m;
        int len;

        if (p[0] != 0xFF) return CAM_EDATA;
        m = p[1];
        if (m == 0xFF) {
            p++;
            continue;
        }
        len = be16(p + 2);
        if (len < 2 || len > end - p - 2) return CAM_EDATA;
        p += 4;
        len -= 2;
        ret = CAM_OK;
        if (m == 0xC4) {
            if (!read_dht(j, p, len)) ret = CAM_EDATA;
        } else if (m == 0xDB) {
            if (!read_dqt(j, p, len)) ret = CAM_EDATA;
        } else if (m == 0xDD) {
            if (len >= 2) j->restart = be16(p);
        } else if (m == 0xC0 || m == 0xC1) {
            ret = read_sof(j, p, len);
            /* `dst` was sized for the frame the camera promised */
            if (ret == CAM_OK && (j->width != f->width || j->height != f->height)) ret = CAM_EDATA;
        } else if (m >= 0xC2 && m <= 0xCF && m != 0xC8 && m != 0xCC) {
            ret = CAM_ENOTSUP; /* progressive, lossless, arithmetic */
        } else if (m == 0xDA) {
            ret = read_sos(j, p, len);
            if (ret != CAM_OK) return ret;
            j->p = p + len;
            j->end = end;
            return decode_scan(j, sink);
        }
        if (ret != CAM_OK) return ret;
        p += len;
    }
    return CAM_EDATA;
}

int32_t CAM_SaveJPEG(const cam_frame *frame, void *dst, uint32_t capacity)
{
    const uint8_t *p, *end;
    uint8_t *out = dst;
    uint32_t extra = sizeof(standard_dht);

    if (!frame || !frame->data || !dst || frame->format != CAM_FMT_MJPEG) return CAM_EINVAL;
    p = frame->data;
    end = p + frame->size;
    if (frame->size < 4 || p[0] != 0xFF || p[1] != 0xD8) return CAM_EDATA;

    /* find the scan, noting whether a table came before it */
    for (p += 2; end - p >= 4 && p[1] != 0xDA; p += 2 + be16(p + 2)) {
        if (p[0] != 0xFF || be16(p + 2) < 2 || be16(p + 2) > end - p - 2) return CAM_EDATA;
        if (p[1] == 0xC4) extra = 0;
    }
    if (end - p < 4 || p[0] != 0xFF) return CAM_EDATA;
    if (frame->size > capacity || extra > capacity - frame->size) return CAM_ENOMEM;

    memcpy(out, frame->data, (size_t)(p - frame->data));
    out += p - frame->data;
    memcpy(out, standard_dht, extra);
    memcpy(out + extra, p, (size_t)(end - p));
    return (int32_t)(frame->size + extra);
}

/* ---- uncompressed frames ------------------------------------------------- */

static int convert_raw(const cam_frame *f, const row_sink *sink)
{
    int w = f->width, h = f->height, x, y;
    const uint8_t *luma = f->data, *chroma = f->data + (uint32_t)w * (uint32_t)h;
    uint8_t *line = malloc((size_t)w * 2);

    if (!line) return CAM_ENOMEM;
    for (y = 0; y < h; y++) {
        const uint8_t *src = line;
        uint8_t *o = line;

        switch (f->format) {
        case CAM_FMT_YUY2:
            src = f->data + (uint32_t)y * (uint32_t)w * 2;
            break;
        case CAM_FMT_UYVY: {
            const uint8_t *s = f->data + (uint32_t)y * (uint32_t)w * 2;

            for (x = 0; x < w; x++, s += 2) {
                *o++ = s[1];
                *o++ = s[0];
            }
            break;
        }
        case CAM_FMT_NV12: {
            const uint8_t *l = luma + y * w, *c = chroma + y / 2 * w;

            for (x = 0; x < w; x++) {
                *o++ = l[x];
                *o++ = c[x];
            }
            break;
        }
        case CAM_FMT_I420:
        case CAM_FMT_YV12: {
            const uint8_t *l = luma + y * w, *a = chroma + y / 2 * (w / 2), *b = a + (h / 2) * (w / 2);
            const uint8_t *u = f->format == CAM_FMT_I420 ? a : b, *v = f->format == CAM_FMT_I420 ? b : a;

            for (x = 0; x < w; x += 2) {
                *o++ = l[x];
                *o++ = *u++;
                *o++ = l[x + 1];
                *o++ = *v++;
            }
            break;
        }
        default: /* grey */
            for (x = 0; x < w; x++) {
                *o++ = luma[y * w + x];
                *o++ = 128;
            }
        }
        put_row(sink, y, src);
    }
    free(line);
    return CAM_OK;
}

int32_t CAM_Convert(const cam_frame *frame, cam_out out, void *dst, uint32_t stride)
{
    row_sink sink;
    uint32_t row;

    if (!frame || !frame->data || !dst || !frame->width || !frame->height) return CAM_EINVAL;
    if ((frame->width | frame->height) & 1) return CAM_EINVAL;
    switch (out) {
    case CAM_OUT_YUYV:
    case CAM_OUT_RGB565:
        row = frame->width * 2u;
        break;
    case CAM_OUT_RGB24:
        row = frame->width * 3u;
        break;
    case CAM_OUT_GX_RGB565:
        row = (frame->width + 3u) / 4 * 32;
        break;
    default:
        return CAM_EINVAL;
    }
    if (!stride) stride = row;
    if (stride < row) return CAM_EINVAL;

    sink.out = out;
    sink.dst = dst;
    sink.stride = stride;
    sink.width = frame->width;
    /* grey cameras use the whole range too */
    sink.full = frame->format == CAM_FMT_MJPEG || frame->format == CAM_FMT_GREY;
    make_tables(sink.full);

    if (frame->format == CAM_FMT_MJPEG) return decode_jpeg(frame, &sink);
    row = cam_raw_size(frame->format, frame->width, frame->height);
    if (!row || frame->size < row) return CAM_EINVAL;
    return convert_raw(frame, &sink);
}

#endif /* HAVE_CAMERA */
