/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of the camera driver's descriptors, negotiation, frames and
 * pixels: `make test`.  fixtures/wc04-configuration.bin is the configuration
 * descriptor of a Hercules WC04, from cmyksoda's WiiCam. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libinput_camera_uvc.h"

static int failures;

#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            printf("camera_test.c:%d: %s\n", __LINE__, #x);                                                            \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

/* 32x16, left half red, right half blue, 4:2:2, without Huffman tables */
static const uint8_t tiny_jpeg[] = {
    0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x03, 0x02, 0x02, 0x03, 0x02, 0x02, 0x03, 0x03, 0x03, 0x03, 0x04, 0x03,
    0x03, 0x04, 0x05, 0x08, 0x05, 0x05, 0x04, 0x04, 0x05, 0x0A, 0x07, 0x07, 0x06, 0x08, 0x0C, 0x0A, 0x0C, 0x0C, 0x0B,
    0x0A, 0x0B, 0x0B, 0x0D, 0x0E, 0x12, 0x10, 0x0D, 0x0E, 0x11, 0x0E, 0x0B, 0x0B, 0x10, 0x16, 0x10, 0x11, 0x13, 0x14,
    0x15, 0x15, 0x15, 0x0C, 0x0F, 0x17, 0x18, 0x16, 0x14, 0x18, 0x12, 0x14, 0x15, 0x14, 0xFF, 0xDB, 0x00, 0x43, 0x01,
    0x03, 0x04, 0x04, 0x05, 0x04, 0x05, 0x09, 0x05, 0x05, 0x09, 0x14, 0x0D, 0x0B, 0x0D, 0x14, 0x14, 0x14, 0x14, 0x14,
    0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14,
    0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14,
    0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x10, 0x00, 0x20, 0x03, 0x01, 0x21,
    0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00,
    0x3F, 0x00, 0xF1, 0x4A, 0x2B, 0xF3, 0x73, 0xFB, 0x54, 0xE3, 0x68, 0xAF, 0xF4, 0xAC, 0xFF, 0x00, 0x37, 0xCE, 0xCA,
    0x8A, 0xFF, 0x00, 0x35, 0x0F, 0xF4, 0x80, 0xE3, 0x68, 0xAF, 0xF4, 0xAC, 0xFF, 0x00, 0x37, 0xCF, 0xFF, 0xD9};

/* ---- a made-up camera ---------------------------------------------------- */

static uint8_t cfg[1024];
static size_t cfg_len;

static void add(const uint8_t *d, size_t n)
{
    memcpy(cfg + cfg_len, d, n);
    cfg_len += n;
}
#define ADD(...)                                                                                                       \
    do {                                                                                                               \
        const uint8_t d_[] = {__VA_ARGS__};                                                                            \
        add(d_, sizeof(d_));                                                                                           \
    } while (0)
#define LE16(v)          (uint8_t)(v), (uint8_t)((v) >> 8)
#define LE32(v)          (uint8_t)(v), (uint8_t)((v) >> 8), (uint8_t)((v) >> 16), (uint8_t)((uint32_t)(v) >> 24)
#define GUID(a, b, c, d) (a), (b), (c), (d), 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71

/* UVC 1.5 over bulk: NV12, H.264 (not usable) and MJPEG with a range of rates. */
static void make_bulk_camera(void)
{
    cfg_len = 0;
    ADD(9, 2, 0, 0, 2, 1, 0, 0x80, 250);
    ADD(9, 4, 0, 0, 0, 0x0E, 1, 1, 0);
    ADD(13, 0x24, 1, LE16(0x0150), LE16(13 + 18 + 13), LE32(48000000), 1, 1);
    ADD(18, 0x24, 2, 1, LE16(0x0201), 0, 0, 0, 0, 0, 0, 0, 0, 3, 0x0A, 0x00, 0x02); /* exposure, focus auto */
    ADD(13, 0x24, 5, 2, 1, 0, 0, 3, 0x01, 0x04, 0x00, 0, 0);                        /* brightness, power line */
    ADD(9, 4, 1, 0, 1, 0x0E, 2, 1, 0);
    ADD(14, 0x24, 1, 1, LE16(0), 0x81, 0, 3, 0, 0, 0, 1, 0);
    ADD(27, 0x24, 4, 1, 1, GUID('N', 'V', '1', '2'), 12, 1, 0, 0, 0, 0);
    ADD(30, 0x24, 5, 1, 0, LE16(640), LE16(480), LE32(0), LE32(0), LE32(460800), LE32(333333), 1, LE32(333333));
    ADD(28, 0x24, 0x10, 2, 1, GUID('H', '2', '6', '4'), 16, 1, 0, 0, 0, 0, 1);
    ADD(30, 0x24, 0x11, 1, 0, LE16(1920), LE16(1080), LE32(0), LE32(0), LE32(333333), 1, LE32(0), LE32(333333));
    ADD(11, 0x24, 6, 3, 1, 1, 1, 0, 0, 0, 0);
    ADD(38, 0x24, 7, 1, 0, LE16(1280), LE16(720), LE32(0), LE32(0), LE32(1843200), LE32(333333), 0, LE32(333333),
        LE32(2000000), LE32(1000));
    ADD(7, 5, 0x81, 2, LE16(512), 0);
    cfg[2] = (uint8_t)cfg_len;
    cfg[3] = (uint8_t)(cfg_len >> 8);
}

typedef struct {
    const cam_uvc *cam;
    uint8_t probe[48];
    uint32_t payload;
    int len; /* of the last SET_CUR */
    int commits, longest;
} fake_camera;

static int fake_ctrl(void *ctx, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, void *data, uint16_t len)
{
    fake_camera *f = ctx;

    CHECK(idx == f->cam->stream_if);
    CHECK(type == (req & 0x80 ? 0xA1 : 0x21));
    if (len > f->longest) return -4;
    if (req == 0x83) return -4; /* GET_MAX stalls on some */
    if (req & 0x80) {
        f->probe[22] = (uint8_t)f->payload;
        f->probe[23] = (uint8_t)(f->payload >> 8);
        f->probe[24] = (uint8_t)(f->payload >> 16);
        f->probe[25] = (uint8_t)(f->payload >> 24);
        memcpy(data, f->probe, len);
        return len;
    }
    f->len = len;
    memcpy(f->probe, data, len);
    if (val == 0x0200) f->commits++;
    return len;
}

/* ---- descriptors and modes ------------------------------------------------ */

static void test_real_camera(const char *path)
{
    static cam_uvc cam;
    uint8_t data[2048];
    cam_choice c[8];
    cam_agreed agreed;
    cam_mode want = {CAM_FMT_ANY, 320, 240, 30};
    fake_camera f = {.cam = &cam, .payload = 0xFFFF0C00u, .longest = 48};
    size_t n, i;
    FILE *file = fopen(path, "rb");

    CHECK(file != NULL);
    if (!file) return;
    n = fread(data, 1, sizeof(data), file);
    fclose(file);
    CHECK(n == 777);

    CHECK(cam_uvc_parse(data, n, CAM_ANY_INTERFACE, &cam));
    CHECK(cam.version == 0x0100 && !cam.bulk && cam.nframes > 0 && cam.nalts > 0);
    CHECK(cam.endpoint & 0x80);
    CHECK(!cam_uvc_parse(data, n, 99, &cam));
    CHECK(cam_uvc_parse(data, n, 1, &cam));

    CHECK(cam_uvc_rank(&cam, &want, true, c, 8) > 0);
    CHECK(cam.frames[c[0].frame].width == 320 && cam.frames[c[0].frame].height == 240);
    CHECK(cam.frames[c[0].frame].format == CAM_FMT_YUY2);
    want.width = 640;
    want.height = 480;
    CHECK(cam_uvc_rank(&cam, &want, true, c, 8) > 0);
    CHECK(cam.frames[c[0].frame].width == 640 && cam.frames[c[0].frame].format == CAM_FMT_MJPEG);
    want.format = CAM_FMT_NV12;
    CHECK(cam_uvc_rank(&cam, &want, true, c, 8) == 0);
    want.format = CAM_FMT_MJPEG;
    CHECK(cam_uvc_rank(&cam, &want, true, c, 1) == 1);

    CHECK(cam_uvc_negotiate(&cam, &c[0], fake_ctrl, &f, &agreed));
    CHECK(agreed.payload == 0x0C00 && agreed.alt >= 0 && f.commits == 1 && f.len == 26);

    /* cut short or damaged anywhere, it may be refused but must not crash */
    for (i = 0; i < n; i++) {
        uint8_t *copy = malloc(i ? i : 1), keep = data[i];

        memcpy(copy, data, i);
        cam_uvc_parse(copy, i, CAM_ANY_INTERFACE, &cam);
        free(copy);
        data[i] = (uint8_t)(keep ^ 0xFF);
        cam_uvc_parse(data, n, CAM_ANY_INTERFACE, &cam);
        data[i] = keep;
    }
}

static void test_bulk_camera(void)
{
    static cam_uvc cam;
    cam_choice c[8];
    cam_agreed agreed;
    cam_mode want = {CAM_FMT_ANY, 0, 0, 0};
    fake_camera f = {.cam = &cam, .payload = 16384, .longest = 48};
    int n;

    make_bulk_camera();
    CHECK(cam_uvc_parse(cfg, cfg_len, CAM_ANY_INTERFACE, &cam));
    CHECK(cam.bulk && cam.version == 0x0150 && cam.nframes == 2 && cam.endpoint == 0x81);
    CHECK(cam.camera_id == 1 && cam.camera_controls == 0x02000A);
    CHECK(cam.processing_id == 2 && cam.processing_controls == 0x000401);

    n = cam_uvc_rank(&cam, &want, true, c, 8);
    CHECK(n == 2 && cam.frames[c[0].frame].format == CAM_FMT_NV12);
    /* 640x480 NV12 does not fit through full speed at the one rate offered */
    n = cam_uvc_rank(&cam, &want, false, c, 8);
    CHECK(n == 1 && cam.frames[c[0].frame].format == CAM_FMT_MJPEG);
    want.width = 1280;
    want.height = 720;
    want.fps = 15;
    cam_uvc_rank(&cam, &want, true, c, 8);
    CHECK(cam.frames[c[0].frame].width == 1280 && cam_fps(c[0].interval) == 15);

    CHECK(cam_uvc_negotiate(&cam, &c[0], fake_ctrl, &f, &agreed));
    CHECK(agreed.payload == 16384 && f.len == 48 && f.probe[2] == 3 && f.probe[3] == 1);
    f.longest = 26; /* says 1.5, speaks 1.0 */
    CHECK(cam_uvc_negotiate(&cam, &c[0], fake_ctrl, &f, &agreed));
    CHECK(f.len == 26);
}

/* ---- frames --------------------------------------------------------------- */

static uint8_t last[4096];
static uint32_t last_size;
static int done_count;

static void on_done(cam_asm *a, uint32_t size)
{
    memcpy(last, a->data, size);
    last_size = size;
    done_count++;
}

static void packet(cam_asm *a, uint8_t flags, const uint8_t *data, uint32_t n)
{
    uint8_t p[1024] = {2, (uint8_t)(0x80 | flags)};

    if (n) memcpy(p + 2, data, n);
    cam_asm_packet(a, p, n + 2);
}

static void test_frames(void)
{
    static uint8_t buffer[4096];
    uint8_t raw[600], padded[sizeof(tiny_jpeg) + 40] = {0}, bulk[600];
    const uint32_t half = sizeof(tiny_jpeg) / 2, rest = sizeof(tiny_jpeg) - half;
    cam_asm a;
    unsigned i;

    for (i = 0; i < sizeof(raw); i++)
        raw[i] = (uint8_t)(i * 7);
    memcpy(padded, tiny_jpeg, sizeof(tiny_jpeg));

    cam_asm_init(&a, buffer, sizeof(buffer), 0);
    a.done = on_done;
    packet(&a, 0, tiny_jpeg, half);
    cam_asm_packet(&a, NULL, 0);
    packet(&a, 2, padded + half, sizeof(padded) - half); /* zeros after the end */
    CHECK(done_count == 1 && last_size == sizeof(tiny_jpeg) && !memcmp(last, tiny_jpeg, last_size));

    packet(&a, 1, tiny_jpeg, sizeof(tiny_jpeg)); /* no end bit: the next id ends it */
    CHECK(done_count == 1);
    packet(&a, 0, tiny_jpeg, half);
    CHECK(done_count == 2 && last_size == sizeof(tiny_jpeg));
    cam_asm_lost(&a);
    packet(&a, 2, tiny_jpeg + half, rest);
    CHECK(done_count == 2 && a.dropped == 1);
    packet(&a, 1 | 0x40, tiny_jpeg, sizeof(tiny_jpeg)); /* the error bit */
    packet(&a, 3, NULL, 0);
    CHECK(done_count == 2 && a.dropped == 2 && a.error_bits == 1);
    packet(&a, 2, tiny_jpeg, sizeof(tiny_jpeg)); /* fine again */
    CHECK(done_count == 3);
    raw[0] = 200; /* a header longer than its packet */
    cam_asm_packet(&a, raw, 100);
    CHECK(a.bad_headers == 1);
    raw[0] = 0;

    /* a camera that never flips the frame id */
    cam_asm_init(&a, buffer, sizeof(buffer), 0);
    a.done = on_done;
    done_count = 0;
    for (i = 0; i < 3; i++) {
        packet(&a, 0, tiny_jpeg, half);
        packet(&a, 2, tiny_jpeg + half, rest);
    }
    CHECK(done_count == 3);

    /* raw frames: whole ones only, and no more than the buffer holds */
    cam_asm_init(&a, buffer, sizeof(raw), sizeof(raw));
    a.done = on_done;
    done_count = 0;
    packet(&a, 0, raw, 600);
    packet(&a, 2, NULL, 0);
    packet(&a, 1, raw, 599);
    packet(&a, 3, NULL, 0);
    packet(&a, 0, raw, 600);
    packet(&a, 2, raw, 8);
    CHECK(done_count == 1 && a.dropped == 2 && !memcmp(last, raw, 600));

    /* bulk: payloads of 300 bytes, arriving in transfers that ignore them */
    cam_asm_init(&a, buffer, sizeof(buffer), 560);
    a.done = on_done;
    a.payload_max = 300;
    done_count = 0;
    memset(bulk, 0, sizeof(bulk));
    {
        uint32_t at = 0, frame, n, from;

        for (frame = 0; frame < 2; frame++) {
            for (from = 0; from < 560; from += n) {
                n = 560 - from < 288 ? 560 - from : 288;
                bulk[at] = 12;
                bulk[at + 1] = (uint8_t)(0x80 | frame | (from + n == 560 ? 2 : 0));
                memcpy(bulk + at + 12, raw + from, n);
                at += 12 + n;
            }
            /* a short payload ends its transfer */
            cam_asm_bulk(&a, bulk, 128, false);
            cam_asm_bulk(&a, bulk + 128, 256, false);
            cam_asm_bulk(&a, bulk + 384, at - 384, true);
            at = 0;
        }
    }
    CHECK(done_count == 2 && last_size == 560 && !memcmp(last, raw, 560));
}

/* ---- pixels --------------------------------------------------------------- */

static bool near(int a, int b)
{
    return abs(a - b) <= 4;
}

static void test_pixels(void)
{
    static uint8_t rgb[32 * 16 * 3], yuyv[32 * 16 * 2], saved[sizeof(tiny_jpeg) + 420];
    static uint16_t linear[32 * 16], tiled[32 * 16];
    cam_frame f = {tiny_jpeg, sizeof(tiny_jpeg), CAM_FMT_MJPEG, 32, 16, 0};
    uint8_t planar[16 * 8 * 3 / 2];
    const uint8_t *left = rgb + 3 * (5 * 32 + 3), *right = rgb + 3 * (12 * 32 + 28);
    int x, y, n;
    bool same = true;

    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_OK);
    CHECK(near(left[0], 200) && near(left[1], 40) && near(left[2], 40));
    CHECK(near(right[0], 30) && near(right[1], 60) && near(right[2], 220));

    CHECK(CAM_Convert(&f, CAM_OUT_RGB565, linear, 0) == CAM_OK);
    CHECK(CAM_Convert(&f, CAM_OUT_GX_RGB565, tiled, 0) == CAM_OK);
    for (y = 0; y < 16; y++)
        for (x = 0; x < 32; x++)
            if (linear[y * 32 + x] != tiled[(y / 4 * 8 + x / 4) * 16 + (y & 3) * 4 + (x & 3)]) same = false;
    CHECK(same);

    /* through the framebuffer's format and back */
    CHECK(CAM_Convert(&f, CAM_OUT_YUYV, yuyv, 0) == CAM_OK);
    f = (cam_frame){yuyv, sizeof(yuyv), CAM_FMT_YUY2, 32, 16, 0};
    memset(rgb, 0, sizeof(rgb));
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_OK);
    CHECK(near(left[0], 200) && near(left[1], 40) && near(left[2], 40));
    CHECK(near(right[0], 30) && near(right[1], 60) && near(right[2], 220));

    f = (cam_frame){tiny_jpeg, sizeof(tiny_jpeg), CAM_FMT_MJPEG, 32, 16, 0};
    n = CAM_SaveJPEG(&f, saved, sizeof(saved));
    CHECK(n == (int)sizeof(saved));
    CHECK(CAM_SaveJPEG(&f, saved, sizeof(saved) - 1) == CAM_ENOMEM);
    f.data = saved;
    f.size = (uint32_t)n;
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_OK);
    f.width = 64; /* not the size that was agreed */
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_EDATA);
    f.width = 32;
    f.size = 300;
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_EDATA);

    /* the planar formats differ only in where U and V are */
    memset(planar, 81, 128);
    memset(planar + 128, 90, 32);
    memset(planar + 160, 240, 32);
    f = (cam_frame){planar, sizeof(planar), CAM_FMT_I420, 16, 8, 0};
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_OK);
    CHECK(near(rgb[0], 255) && near(rgb[1], 0) && near(rgb[2], 0));
    f.format = CAM_FMT_YV12;
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_OK);
    CHECK(rgb[2] > 200 && rgb[0] < 60);
    for (x = 0; x < 64; x++)
        planar[128 + x] = x & 1 ? 240 : 90;
    f.format = CAM_FMT_NV12;
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_OK);
    CHECK(near(rgb[0], 255) && near(rgb[1], 0) && near(rgb[2], 0));
    f.size--;
    CHECK(CAM_Convert(&f, CAM_OUT_RGB24, rgb, 0) == CAM_EINVAL);
}

int main(int argc, char **argv)
{
    test_real_camera(argc > 1 ? argv[1] : "tests/fixtures/wc04-configuration.bin");
    test_bulk_camera();
    test_frames();
    test_pixels();
    if (!failures) printf("camera_test: ok\n");
    return failures != 0;
}
