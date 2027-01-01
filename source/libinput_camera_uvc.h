/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB Video Class without the USB: descriptors, mode choice, negotiation and
 * putting frames together.  No libogc, so `make test` covers it.
 * Parts Copyright (c) 2026 cmyksoda, from WiiCam. */
#ifndef LIBINPUT_CAMERA_UVC_H
#define LIBINPUT_CAMERA_UVC_H

#include <stddef.h>

#include "input_camera.h"

#define CAM_MAX_FRAMES    80
#define CAM_MAX_INTERVALS 12
#define CAM_MAX_ALTS      24
#define CAM_PROBE_MAX     48
#define CAM_ANY_INTERFACE -1

typedef struct {
    uint8_t format_index, frame_index;
    uint8_t format; /* cam_format */
    uint16_t width, height;
    uint32_t max_size;
    uint8_t count; /* discrete intervals, or 0 for min..max by step */
    uint32_t intervals[CAM_MAX_INTERVALS];
    uint32_t min, max, step;
} cam_uvc_frame;

typedef struct {
    uint8_t number;
    uint16_t capacity; /* bytes per (micro)frame, or the bulk packet size */
} cam_uvc_alt;

typedef struct {
    uint8_t configuration;
    uint8_t control_if, stream_if, endpoint;
    bool bulk;
    uint16_t version;
    int nframes, nalts;
    cam_uvc_frame frames[CAM_MAX_FRAMES];
    cam_uvc_alt alts[CAM_MAX_ALTS];
    uint8_t camera_id, processing_id; /* 0 when absent */
    uint32_t camera_controls, processing_controls;
} cam_uvc;

uint16_t cam_le16(const uint8_t *p);
uint32_t cam_le32(const uint8_t *p);

/* Reads the configuration descriptor for streaming interface `stream_if`, or
 * the first usable one.  False when there is nothing to stream. */
bool cam_uvc_parse(const uint8_t *cfg, size_t len, int stream_if, cam_uvc *cam);

/* Bytes of an uncompressed frame; 0 for MJPEG. */
uint32_t cam_raw_size(int format, int width, int height);

/* Frames a second, rounded, from an interval in 100 ns units. */
uint16_t cam_fps(uint32_t interval);

typedef struct {
    int frame; /* index into cam->frames */
    uint32_t interval;
} cam_choice;

/* The modes worth trying for `want`, best first. */
int cam_uvc_rank(const cam_uvc *cam, const cam_mode *want, bool high_speed, cam_choice *out, int max);

/* A control transfer; returns the bytes moved, or a negative error. */
typedef int (*cam_ctrl_fn)(void *ctx, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, void *data, uint16_t len);

typedef struct {
    uint32_t interval, max_size, payload;
    int alt; /* index into cam->alts, -1 for bulk without alternates */
} cam_agreed;

/* PROBE and COMMIT.  False when the camera will not run this mode. */
bool cam_uvc_negotiate(const cam_uvc *cam, const cam_choice *choice, cam_ctrl_fn ctrl, void *ctx, cam_agreed *out);

/* ---- frames -------------------------------------------------------------- */

typedef struct cam_asm {
    uint8_t *data; /* `done` may point this at another buffer of `capacity` */
    uint32_t capacity, size;
    uint32_t raw_size; /* 0 for MJPEG */
    void (*done)(struct cam_asm *a, uint32_t size);
    void *ctx;

    int fid;
    bool toggles; /* this camera does flip the frame id */
    bool bad, ended;
    uint8_t flags;

    uint32_t payload_max, payload_left; /* bulk only */
    bool in_payload;

    uint32_t packets, bad_headers, error_bits, frames, dropped, bytes;
} cam_asm;

void cam_asm_init(cam_asm *a, uint8_t *data, uint32_t capacity, uint32_t raw_size);
/* One isochronous packet. */
void cam_asm_packet(cam_asm *a, const uint8_t *p, uint32_t len);
/* One bulk transfer; `last` when it was shorter than what was asked for. */
void cam_asm_bulk(cam_asm *a, const uint8_t *p, uint32_t len, bool last);
/* Something was lost: the current frame is not to be used. */
void cam_asm_lost(cam_asm *a);

#endif
