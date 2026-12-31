/* SPDX-License-Identifier: GPL-3.0-or-later */
/* One USB HID device, found by its ids and driven from INPUT_Update() with no
 * thread: an interrupt read is kept going and one write goes out at a time. */
#ifndef LIBINPUT_USBLINK_H
#define LIBINPUT_USBLINK_H

#include <gccore.h>
#include <stdbool.h>

#include "libinput_wheel_proto.h"

#define USBLINK_BYTES 64

typedef struct {
    volatile bool done;
    volatile s32 res;
    bool pending;
    u32 id; /* a late reply to an abandoned transfer is ignored */
} usblink_xfer;

typedef struct {
    u16 vid, pid;
    const char *name;
    int (*log)(const char *fmt, ...);

    int step, fails;
    s32 fd, dev_id;
    u32 looked_at, started_at;
    bool fresh; /* true for the one poll in which it became ready */
    volatile bool removed;
    wheel_endpoints ep;
    usblink_xfer in, out;
    u8 cfg[128] ATTRIBUTE_ALIGN(32);
    u8 in_buf[USBLINK_BYTES] ATTRIBUTE_ALIGN(32);
    u8 out_buf[USBLINK_BYTES] ATTRIBUTE_ALIGN(32);
} usblink;

/* `l` must be static: a transfer may land in it after the device is gone. */
void usblink_init(usblink *l, u16 vid, u16 pid, const char *name);
/* Looks for the device, opens it and follows it being unplugged.  True while
 * it is ready to use. */
bool usblink_poll(usblink *l);
/* The length of the report that has arrived, at `l->in_buf` until the next
 * call, or 0.  Keeps the read going. */
int usblink_read(usblink *l);
/* True when a write can be started. */
bool usblink_idle(usblink *l);
/* A HID report without an id: type 2 output (interrupt OUT where there is
 * one, or SET_REPORT), 3 feature. */
bool usblink_write(usblink *l, u8 type, const u8 *data, u16 bytes);
void usblink_close(usblink *l);

#endif
