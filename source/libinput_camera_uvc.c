/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB Video Class without the USB.  See libinput_camera_uvc.h.
 * Parts Copyright (c) 2026 cmyksoda, from WiiCam. */

#ifdef HAVE_CAMERA

#include <stdlib.h>
#include <string.h>

#include "libinput_camera_uvc.h"

#define DT_INTERFACE           0x04
#define DT_ENDPOINT            0x05
#define DT_CS_INTERFACE        0x24

#define CLASS_VIDEO            0x0E
#define SUBCLASS_CONTROL       0x01
#define SUBCLASS_STREAM        0x02

#define VC_HEADER              0x01
#define VC_INPUT_TERMINAL      0x02
#define VC_PROCESSING_UNIT     0x05
#define TERMINAL_CAMERA        0x0201

#define VS_INPUT_HEADER        0x01
#define VS_FORMAT_UNCOMPRESSED 0x04
#define VS_FRAME_UNCOMPRESSED  0x05
#define VS_FORMAT_MJPEG        0x06
#define VS_FRAME_MJPEG         0x07

#define SET_CUR                0x01
#define GET_CUR                0x81
#define GET_MAX                0x83
#define GET_DEF                0x87

#define VS_PROBE               0x0100
#define VS_COMMIT              0x0200

#define HEADER_FID             0x01
#define HEADER_EOF             0x02
#define HEADER_ERROR           0x40

#define UNITS_PER_SECOND       10000000u /* intervals count 100 ns */

/* Above this many bytes a second MJPEG is preferred to raw video: 320x240 at
 * 30 fits.  More may work, but only MJPEG is known to on a real IOS58. */
#define RAW_COMFORT            6000000u

uint16_t cam_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

uint32_t cam_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* ---- descriptors --------------------------------------------------------- */

/* A format GUID is a fourcc followed by these twelve bytes. */
static const uint8_t guid_tail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

static int format_from_guid(const uint8_t *guid)
{
    static const struct {
        char code[5];
        uint8_t format;
    } known[] = {
        {"YUY2", CAM_FMT_YUY2}, {"YUYV", CAM_FMT_YUY2}, {"UYVY", CAM_FMT_UYVY}, {"NV12", CAM_FMT_NV12},
        {"I420", CAM_FMT_I420}, {"IYUV", CAM_FMT_I420}, {"YV12", CAM_FMT_YV12}, {"Y800", CAM_FMT_GREY},
        {"Y8  ", CAM_FMT_GREY}, {"GREY", CAM_FMT_GREY},
    };
    unsigned i;

    if (memcmp(guid + 4, guid_tail, sizeof(guid_tail)) != 0) return CAM_FMT_ANY;
    for (i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (memcmp(guid, known[i].code, 4) == 0) return known[i].format;
    return CAM_FMT_ANY;
}

uint32_t cam_raw_size(int format, int width, int height)
{
    uint32_t pixels = (uint32_t)width * (uint32_t)height;

    switch (format) {
    case CAM_FMT_YUY2:
    case CAM_FMT_UYVY:
        return pixels * 2;
    case CAM_FMT_NV12:
    case CAM_FMT_I420:
    case CAM_FMT_YV12:
        return pixels + pixels / 2;
    case CAM_FMT_GREY:
        return pixels;
    }
    return 0;
}

static void parse_frame(cam_uvc *cam, const uint8_t *d, int format, uint8_t format_index)
{
    cam_uvc_frame *f = &cam->frames[cam->nframes];
    unsigned count, i;

    if (cam->nframes == CAM_MAX_FRAMES || d[0] < 26) return;

    memset(f, 0, sizeof(*f));
    f->format = (uint8_t)format;
    f->format_index = format_index;
    f->frame_index = d[3];
    f->width = cam_le16(d + 5);
    f->height = cam_le16(d + 7);
    f->max_size = cam_le32(d + 17);
    if (f->width < 16 || f->height < 16 || f->width > 4096 || f->height > 4096) return;
    /* the converters work on pairs of pixels and, for 4:2:0, of rows */
    if ((f->width & 1) || (f->height & 1)) return;

    count = d[25];
    if (count == 0) {
        if (d[0] < 38) return;
        f->min = cam_le32(d + 26);
        f->max = cam_le32(d + 30);
        f->step = cam_le32(d + 34);
        if (f->min == 0 || f->max < f->min) return;
    } else {
        for (i = 0; i < count && 26 + 4 * i + 4 <= d[0]; i++) {
            uint32_t v = cam_le32(d + 26 + 4 * i);

            if (v == 0 || f->count == CAM_MAX_INTERVALS) continue;
            f->intervals[f->count++] = v;
        }
        if (f->count == 0) return;
    }
    cam->nframes++;
}

static uint32_t control_bits(const uint8_t *d, unsigned at)
{
    uint32_t bits = 0;
    unsigned i;

    if (d[0] <= at) return 0;
    for (i = 0; i < d[at] && i < 4 && at + 1 + i < d[0]; i++)
        bits |= (uint32_t)d[at + 1 + i] << (8 * i);
    return bits;
}

/* The control interface, its version and its units. */
static void parse_control(const uint8_t *cfg, size_t len, cam_uvc *cam)
{
    bool in = false, ours = false, found = false;
    uint8_t number = 0;
    size_t off;

    for (off = cfg[0]; off + 2 <= len; off += cfg[off]) {
        const uint8_t *d = cfg + off;

        if (d[0] < 2 || off + d[0] > len) break;
        if (d[1] == DT_INTERFACE && d[0] >= 9) {
            in = d[5] == CLASS_VIDEO && d[6] == SUBCLASS_CONTROL;
            number = d[2];
            ours = false;
        } else if (in && d[1] == DT_CS_INTERFACE && d[0] >= 4) {
            if (d[2] == VC_HEADER && d[0] >= 12) {
                unsigned i;

                /* the one that lists our streaming interface, else the first */
                ours = !found;
                for (i = 0; i < d[11] && 12 + i < d[0]; i++)
                    if (d[12 + i] == cam->stream_if) ours = true;
                if (!ours) continue;
                found = true;
                cam->control_if = number;
                cam->version = cam_le16(d + 3);
                cam->camera_id = cam->processing_id = 0;
            } else if (ours && d[2] == VC_INPUT_TERMINAL && d[0] >= 15 && cam_le16(d + 4) == TERMINAL_CAMERA) {
                cam->camera_id = d[3];
                cam->camera_controls = control_bits(d, 14);
            } else if (ours && d[2] == VC_PROCESSING_UNIT && d[0] >= 8 && !cam->processing_id) {
                cam->processing_id = d[3];
                cam->processing_controls = control_bits(d, 7);
            }
        }
    }
    if (!cam->version) cam->version = 0x0100;
}

static bool parse_stream(const uint8_t *cfg, size_t len, cam_uvc *cam)
{
    bool in = false;
    int format = CAM_FMT_ANY;
    uint8_t format_index = 0, alt = 0, endpoint = 0;
    size_t off;

    for (off = cfg[0]; off + 2 <= len; off += cfg[off]) {
        const uint8_t *d = cfg + off;

        if (d[0] < 2 || off + d[0] > len) break;
        if (d[1] == DT_INTERFACE && d[0] >= 9) {
            in = d[2] == cam->stream_if && d[5] == CLASS_VIDEO && d[6] == SUBCLASS_STREAM;
            alt = d[3];
            format = CAM_FMT_ANY;
        } else if (in && d[1] == DT_CS_INTERFACE && d[0] >= 4) {
            switch (d[2]) {
            case VS_INPUT_HEADER:
                if (d[0] >= 7) endpoint = d[6];
                break;
            case VS_FORMAT_MJPEG:
                format = CAM_FMT_MJPEG;
                format_index = d[3];
                break;
            case VS_FORMAT_UNCOMPRESSED:
                format = d[0] >= 21 ? format_from_guid(d + 5) : CAM_FMT_ANY;
                format_index = d[3];
                break;
            case VS_FRAME_MJPEG:
                if (format == CAM_FMT_MJPEG) parse_frame(cam, d, format, format_index);
                break;
            case VS_FRAME_UNCOMPRESSED:
                if (format != CAM_FMT_ANY && format != CAM_FMT_MJPEG) parse_frame(cam, d, format, format_index);
                break;
            case 0x03: /* still image frame and colour matching */
            case 0x0D:
                break;
            default: /* H.264 and the like: its frames are not for us */
                format = CAM_FMT_ANY;
            }
        } else if (in && d[1] == DT_ENDPOINT && d[0] >= 7 && (d[2] & 0x80)) {
            unsigned type = d[3] & 3, raw = cam_le16(d + 4), size = raw & 0x7FF;

            if (endpoint && d[2] != endpoint) continue; /* the still image pipe */
            if (type == 1 && alt != 0) {
                if (((raw >> 11) & 3) == 3 || size == 0) continue;
                size *= ((raw >> 11) & 3) + 1;
            } else if (type != 2 || size == 0) {
                continue;
            }
            if (cam->nalts == CAM_MAX_ALTS) continue;
            cam->bulk = type == 2;
            cam->endpoint = d[2];
            cam->alts[cam->nalts].number = alt;
            cam->alts[cam->nalts].capacity = (uint16_t)size;
            cam->nalts++;
        }
    }
    return cam->nframes > 0 && cam->nalts > 0;
}

bool cam_uvc_parse(const uint8_t *cfg, size_t len, int stream_if, cam_uvc *cam)
{
    size_t off;

    if (len < 9 || cfg[0] < 9 || cfg[1] != 0x02) return false;
    if (cam_le16(cfg + 2) < len) len = cam_le16(cfg + 2);

    for (off = cfg[0]; off + 2 <= len; off += cfg[off]) {
        const uint8_t *d = cfg + off;

        if (d[0] < 2 || off + d[0] > len) break;
        if (d[1] != DT_INTERFACE || d[0] < 9 || d[3] != 0) continue;
        if (d[5] != CLASS_VIDEO || d[6] != SUBCLASS_STREAM) continue;
        if (stream_if != CAM_ANY_INTERFACE && d[2] != stream_if) continue;

        memset(cam, 0, sizeof(*cam));
        cam->configuration = cfg[5];
        cam->stream_if = d[2];
        if (!parse_stream(cfg, len, cam)) continue;
        parse_control(cfg, len, cam);
        return true;
    }
    return false;
}

/* ---- choosing a mode ----------------------------------------------------- */

static uint32_t distance(uint32_t a, uint32_t b)
{
    return a > b ? a - b : b - a;
}

uint16_t cam_fps(uint32_t interval)
{
    return interval ? (uint16_t)((UNITS_PER_SECOND + interval / 2) / interval) : 0;
}

/* The offered interval nearest to `want` that is not under `least`, or 0. */
static uint32_t pick_interval(const cam_uvc_frame *f, uint32_t want, uint32_t least)
{
    uint32_t best = 0;
    int i;

    if (f->count == 0) {
        best = want > least ? want : least;
        if (best < f->min) best = f->min;
        if (f->step) {
            best = f->min + (best - f->min + f->step - 1) / f->step * f->step;
            if (best > f->max && f->max >= least) best = f->max;
        }
        if (best > f->max) best = f->max;
        return best >= least ? best : 0;
    }
    for (i = 0; i < f->count; i++) {
        uint32_t v = f->intervals[i];

        if (v >= least && (best == 0 || distance(v, want) < distance(best, want))) best = v;
    }
    return best;
}

int cam_uvc_rank(const cam_uvc *cam, const cam_mode *want, bool high_speed, cam_choice *out, int max)
{
    uint32_t cost[CAM_MAX_FRAMES];
    uint32_t width = want->width ? want->width : 640, height = want->height ? want->height : 480;
    uint32_t fps = want->fps ? want->fps : 30;
    uint32_t goal;
    uint32_t room = 0; /* payload bytes a second */
    int i, j, n = 0;

    if (width > 4096) width = 4096;
    if (height > 4096) height = 4096;
    if (fps > 90) fps = 90;
    goal = UNITS_PER_SECOND / fps;

    for (i = 0; i < cam->nalts; i++)
        if (cam->alts[i].capacity > room) room = cam->alts[i].capacity;
    if (cam->bulk)
        room = high_speed ? 25000000 : 1000000;
    else
        room = (room > 12 ? room - 12 : 1) * (high_speed ? 8000 : 1000);

    for (i = 0; i < cam->nframes; i++) {
        const cam_uvc_frame *f = &cam->frames[i];
        uint32_t size = cam_raw_size(f->format, f->width, f->height), least = 0, interval, c, have, asked;

        if (want->format != CAM_FMT_ANY && f->format != want->format) continue;
        if (size) least = (uint32_t)((uint64_t)size * UNITS_PER_SECOND / room);
        interval = pick_interval(f, goal, least);
        if (!interval) continue;

        /* Size first, rather a bit too large than too small; then speed. */
        have = (uint32_t)f->width * f->height / 64;
        asked = width * height / 64;
        c = have >= asked ? have - asked : 2 * (asked - have);
        if (f->width != width || f->height != height) c++;
        c *= 1000;
        if (interval > goal) c += 10 * distance(fps, cam_fps(interval));
        if (f->format == CAM_FMT_MJPEG)
            c += 25; /* two frames a second more are not worth decoding for */
        else if ((uint64_t)size * UNITS_PER_SECOND / interval > RAW_COMFORT)
            c += 50;
        if (size && f->format != CAM_FMT_YUY2) c += 1;

        for (j = n < max ? n : max; j > 0 && cost[j - 1] > c; j--) {
            if (j < max) {
                cost[j] = cost[j - 1];
                out[j] = out[j - 1];
            }
        }
        if (j < max) {
            cost[j] = c;
            out[j].frame = i;
            out[j].interval = interval;
            if (n < max) n++;
        }
    }
    return n;
}

/* ---- negotiation --------------------------------------------------------- */

bool cam_uvc_negotiate(const cam_uvc *cam, const cam_choice *choice, cam_ctrl_fn ctrl, void *ctx, cam_agreed *out)
{
    static const uint8_t seeds[] = {GET_MAX, GET_DEF, GET_CUR};
    const cam_uvc_frame *f = &cam->frames[choice->frame];
    uint8_t set[CAM_PROBE_MAX], got[CAM_PROBE_MAX];
    uint16_t len = cam->version >= 0x0150 ? 48 : cam->version >= 0x0110 ? 34 : 26;
    uint32_t raw = cam_raw_size(f->format, f->width, f->height);
    unsigned i;
    int ret;

    /* Start from the camera's own values, for the compression fields. */
    for (i = 0; i < sizeof(seeds); i++) {
        memset(set, 0, sizeof(set));
        if (ctrl(ctx, 0xA1, seeds[i], VS_PROBE, cam->stream_if, set, len) >= 26) break;
    }
    if (i == sizeof(seeds)) memset(set, 0, sizeof(set));

    set[0] = 1; /* keep the interval */
    set[1] = 0;
    set[2] = f->format_index;
    set[3] = f->frame_index;
    put32(set + 4, choice->interval);
    if (ctrl(ctx, 0x21, SET_CUR, VS_PROBE, cam->stream_if, set, len) < 0) {
        /* a camera that claims a newer version than it speaks */
        if (len == 26) return false;
        len = 26;
        if (ctrl(ctx, 0x21, SET_CUR, VS_PROBE, cam->stream_if, set, len) < 0) return false;
    }

    memset(got, 0, sizeof(got));
    ret = ctrl(ctx, 0xA1, GET_CUR, VS_PROBE, cam->stream_if, got, len);
    if (ret < 26 || got[2] != f->format_index || got[3] != f->frame_index) return false;

    out->interval = cam_le32(got + 4);
    if (!out->interval) out->interval = choice->interval;
    out->max_size = cam_le32(got + 18);
    out->payload = cam_le32(got + 22);
    /* some cameras sign-extend a 16-bit value */
    if ((out->payload & 0xFFFF0000u) == 0xFFFF0000u) out->payload &= 0xFFFF;

    if (raw)
        out->max_size = raw;
    else if (!out->max_size)
        out->max_size = f->max_size;

    out->alt = -1;
    if (cam->bulk) {
        out->alt = 0;
        if (!out->payload) out->payload = out->max_size + 12;
    } else {
        int largest = 0, a;

        for (a = 0; a < cam->nalts; a++) {
            if (cam->alts[a].capacity > cam->alts[largest].capacity) largest = a;
            if (cam->alts[a].capacity < out->payload) continue;
            if (out->alt < 0 || cam->alts[a].capacity < cam->alts[out->alt].capacity) out->alt = a;
        }
        if (out->alt < 0 || !out->payload) {
            /* MJPEG rarely needs what it asks for; raw video always does. */
            if (raw && out->payload) return false;
            out->alt = largest;
        }
    }

    return ctrl(ctx, 0x21, SET_CUR, VS_COMMIT, cam->stream_if, got, len) >= 0;
}

/* ---- frames -------------------------------------------------------------- */

void cam_asm_init(cam_asm *a, uint8_t *data, uint32_t capacity, uint32_t raw_size)
{
    memset(a, 0, sizeof(*a));
    a->data = data;
    a->capacity = capacity;
    a->raw_size = raw_size;
    a->fid = -1;
}

/* FF D9 cannot occur inside JPEG data, so the last one ends the picture,
 * whatever padding the camera adds after it. */
#define TAIL_SEARCH 4096u

static uint32_t jpeg_length(const uint8_t *p, uint32_t size)
{
    uint32_t end, stop;

    if (size < 4 || p[0] != 0xFF || p[1] != 0xD8) return 0;
    stop = size > TAIL_SEARCH + 4 ? size - TAIL_SEARCH : 4;
    for (end = size; end >= stop; end--)
        if (p[end - 2] == 0xFF && p[end - 1] == 0xD9) return end;
    return 0;
}

static void finish(cam_asm *a)
{
    uint32_t size = 0;

    if (!a->bad) size = a->raw_size ? (a->size >= a->raw_size ? a->raw_size : 0) : jpeg_length(a->data, a->size);
    if (size) {
        a->frames++;
        if (a->done) a->done(a, size);
    } else if (a->size || a->bad) {
        a->dropped++;
    }
    a->size = 0;
    a->bad = false;
    a->ended = true;
}

static void begin_frame(cam_asm *a)
{
    a->size = 0;
    a->bad = false;
    a->ended = false;
}

void cam_asm_lost(cam_asm *a)
{
    a->bad = true;
}

/* Takes the payload header; returns its length, or 0 for a broken one. */
static uint32_t payload_begin(cam_asm *a, const uint8_t *p, uint32_t len)
{
    int fid;

    a->packets++;
    a->flags = 0;
    if (len < 2 || p[0] < 2 || p[0] > len) {
        a->bad_headers++;
        a->bad = true;
        return 0;
    }
    a->flags = p[1];
    fid = p[1] & HEADER_FID;
    if (fid != a->fid) {
        if (a->fid != -1) {
            /* not every camera sets the end-of-frame bit */
            a->toggles = true;
            if (!a->ended && a->size) finish(a);
        }
        /* with no first frame id, this one may have begun before us */
        a->fid = fid;
        begin_frame(a);
    }
    if (p[1] & HEADER_ERROR) {
        a->error_bits++;
        a->bad = true;
    }
    return p[0];
}

static void payload_body(cam_asm *a, const uint8_t *p, uint32_t len)
{
    if (!len) return;
    if (a->ended) {
        /* Leftovers, unless this camera never flips the frame id. */
        if (a->toggles || (!a->raw_size && (len < 2 || p[0] != 0xFF || p[1] != 0xD8))) return;
        begin_frame(a);
    }
    a->bytes += len;
    if (len > a->capacity - a->size) a->bad = true;
    if (a->bad) return;
    memcpy(a->data + a->size, p, len);
    a->size += len;
}

static void payload_end(cam_asm *a)
{
    if ((a->flags & HEADER_EOF) && !a->ended) finish(a);
}

void cam_asm_packet(cam_asm *a, const uint8_t *p, uint32_t len)
{
    uint32_t header;

    if (!len) return;
    header = payload_begin(a, p, len);
    if (!header) return;
    payload_body(a, p + header, len - header);
    payload_end(a);
}

void cam_asm_bulk(cam_asm *a, const uint8_t *p, uint32_t len, bool last)
{
    while (len) {
        uint32_t n;

        if (!a->in_payload) {
            n = payload_begin(a, p, len);
            if (!n) return; /* out of step: wait for the next transfer */
            a->in_payload = true;
            a->payload_left = a->payload_max > n ? a->payload_max - n : 0;
        } else {
            n = len < a->payload_left ? len : a->payload_left;
            payload_body(a, p, n);
            a->payload_left -= n;
        }
        p += n;
        len -= n;
        if (!a->payload_left) {
            payload_end(a);
            a->in_payload = false;
        }
    }
    if (last && a->in_payload) {
        payload_end(a);
        a->in_payload = false;
    }
}

#endif /* HAVE_CAMERA */
