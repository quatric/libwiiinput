/* SPDX-License-Identifier: GPL-3.0-or-later */
#if defined(HAVE_WHEEL) || defined(HAVE_TOYS)
#include <ogc/lwp_watchdog.h>
#include <ogc/usb.h>
#include <string.h>

#include "libinput_usblink.h"

#define LOOK_MS     1000 /* a missing device is looked for this often */
#define TIMEOUT_MS  1000 /* for the descriptors */
#define MAX_DEVICES 32
#define MAX_LINKS   4
#define FAILS_MAX   100

enum { CLOSED, DESCRIPTORS, READY };

#define LOG(l, ...)                                                                                                    \
    do {                                                                                                               \
        if ((l)->log) (l)->log(__VA_ARGS__);                                                                           \
    } while (0)

static usblink *links[MAX_LINKS];
static u32 next_id;
static bool oh0, oh0_known;

static u32 now_ms(void)
{
    return ticks_to_millisecs(gettime());
}

/* A transfer's tag: a sequence number, the link's place, and the direction. */
static s32 xfer_cb(s32 result, void *arg)
{
    u32 id = (u32)arg;
    usblink *l = links[(id >> 1) & 3];
    usblink_xfer *x = l ? ((id & 1) ? &l->out : &l->in) : NULL;

    if (x && x->id == id) {
        x->res = result;
        x->done = true;
    }
    return 0;
}

static s32 removed_cb(s32 result, void *arg)
{
    (void)result;
    ((usblink *)arg)->removed = true;
    return 0;
}

/* A removal notice is not proof: libogc's USBV5 close calls every removal
 * hook on a device, and the keyboard driver opens and closes every HID device
 * it rescans.  A device still listed was not unplugged.  (oh0's notices are
 * real.) */
static bool still_listed(const usblink *l)
{
    static usb_device_entry list[MAX_DEVICES] ATTRIBUTE_ALIGN(32);
    u8 count = 0;

    if (oh0) return false;
    memset(list, 0, sizeof(list));
    if (USB_GetDeviceList(list, MAX_DEVICES, USB_CLASS_HID, &count) < 0) return false;
    for (int i = 0; i < count && i < MAX_DEVICES; i++)
        if (list[i].device_id == l->dev_id) return true;
    return false;
}

static void *begin(usblink *l, usblink_xfer *x)
{
    int slot = 0;

    while (slot < MAX_LINKS - 1 && links[slot] != l)
        slot++;
    next_id += 8;
    x->id = next_id | (u32)slot << 1 | (x == &l->out);
    x->done = false;
    x->pending = true;
    return (void *)x->id;
}

void usblink_init(usblink *l, u16 vid, u16 pid, const char *name)
{
    for (int i = 0; i < MAX_LINKS; i++)
        if (!links[i] || links[i] == l) {
            links[i] = l;
            break;
        }
    l->vid = vid;
    l->pid = pid;
    l->name = name;
    l->step = CLOSED;
    l->looked_at = now_ms() - LOOK_MS;
}

void usblink_close(usblink *l)
{
    if (l->step == CLOSED) return;
    /* Under oh0 closing is a real IOS_Close, which waits for a transfer
     * still outstanding: the handle is left to the IOS reload instead. */
    if (!(oh0 && (l->in.pending || l->out.pending))) USB_CloseDevice(&l->fd);
    l->fd = -1;
    l->in.id = l->out.id = 0;
    l->in.pending = l->out.pending = false;
    l->step = CLOSED;
    LOG(l, "%s: closed\n", l->name);
}

static void open_link(usblink *l)
{
    static usb_device_entry list[MAX_DEVICES] ATTRIBUTE_ALIGN(32);
    u8 count = 0;
    int i;

    memset(list, 0, sizeof(list));
    if (USB_GetDeviceList(list, MAX_DEVICES, USB_CLASS_HID, &count) < 0) return;
    for (i = 0; i < count && i < MAX_DEVICES; i++)
        if (list[i].vid == l->vid && list[i].pid == l->pid) break;
    if (i >= count || i >= MAX_DEVICES) return;

    /* libogc's v5 lists carry a device id; its oh0 lists do not. */
    if (!oh0_known) {
        oh0 = list[i].device_id == 0;
        oh0_known = true;
    }
    l->dev_id = list[i].device_id;
    l->fd = -1;
    if (USB_OpenDevice(oh0 ? USB_OH0_DEVICE_ID : list[i].device_id, l->vid, l->pid, &l->fd) < 0) return;
    LOG(l, "%s: opened\n", l->name);
    l->removed = false;
    l->fails = 0;
    USB_DeviceRemovalNotifyAsync(l->fd, removed_cb, l);

    l->step = DESCRIPTORS;
    l->started_at = now_ms();
    memset(l->cfg, 0, sizeof(l->cfg));
    DCFlushRange(l->cfg, sizeof(l->cfg));
    void *tag = begin(l, &l->out);
    if (USB_ReadCtrlMsgAsync(l->fd, USB_CTRLTYPE_DIR_DEVICE2HOST, USB_REQ_GETDESCRIPTOR, USB_DT_CONFIG << 8, 0,
                             sizeof(l->cfg), l->cfg, xfer_cb, tag) < 0) {
        l->out.pending = false;
        usblink_close(l);
    }
}

bool usblink_poll(usblink *l)
{
    l->fresh = false;
    if (l->step != CLOSED && l->removed && still_listed(l)) {
        l->removed = false;
        USB_DeviceRemovalNotifyAsync(l->fd, removed_cb, l);
    }
    if (l->step != CLOSED && (l->removed || l->fails >= FAILS_MAX)) usblink_close(l);
    switch (l->step) {
    case CLOSED:
        if (now_ms() - l->looked_at >= LOOK_MS) {
            l->looked_at = now_ms();
            open_link(l);
        }
        return false;
    case DESCRIPTORS:
        if (!l->out.done) {
            if (now_ms() - l->started_at > TIMEOUT_MS) usblink_close(l);
            return false;
        }
        l->out.pending = false;
        DCInvalidateRange(l->cfg, sizeof(l->cfg));
        if (l->out.res < 0 || !wheel_find_endpoints(l->cfg, sizeof(l->cfg), &l->ep)) {
            LOG(l, "%s: no input endpoint\n", l->name);
            usblink_close(l);
            return false;
        }
        l->step = READY;
        l->fresh = true;
        return true;
    default:
        return true;
    }
}

int usblink_read(usblink *l)
{
    if (l->step != READY) return 0;
    if (l->in.pending) {
        if (!l->in.done) return 0;
        l->in.pending = false;
        if (l->in.res < 0) {
            l->fails++;
        } else {
            DCInvalidateRange(l->in_buf, sizeof(l->in_buf));
            /* A zero length is a full report on some IOSes. */
            int got = l->in.res ? (int)l->in.res : (int)l->ep.in_packet;
            l->fails = 0;
            /* read again next call: the caller has the buffer */
            return got > USBLINK_BYTES ? USBLINK_BYTES : got;
        }
    }
    u16 bytes = l->ep.in_packet > USBLINK_BYTES ? USBLINK_BYTES : l->ep.in_packet;
    memset(l->in_buf, 0, sizeof(l->in_buf));
    DCFlushRange(l->in_buf, sizeof(l->in_buf));
    void *tag = begin(l, &l->in);
    if (USB_ReadIntrMsgAsync(l->fd, l->ep.ep_in, bytes, l->in_buf, xfer_cb, tag) < 0) {
        l->in.pending = false;
        l->fails++;
    }
    return 0;
}

bool usblink_idle(usblink *l)
{
    if (l->out.pending && l->out.done) l->out.pending = false;
    return l->step == READY && !l->out.pending;
}

bool usblink_write(usblink *l, u8 type, const u8 *data, u16 bytes)
{
    void *tag;
    s32 ret;

    if (!usblink_idle(l) || bytes > USBLINK_BYTES) return false;
    memset(l->out_buf, 0, sizeof(l->out_buf));
    memcpy(l->out_buf, data, bytes);
    DCFlushRange(l->out_buf, sizeof(l->out_buf));
    tag = begin(l, &l->out);
    if (type == 2 && l->ep.ep_out)
        ret = USB_WriteIntrMsgAsync(l->fd, l->ep.ep_out, bytes, l->out_buf, xfer_cb, tag);
    else
        ret = USB_WriteCtrlMsgAsync(l->fd,
                                    USB_CTRLTYPE_DIR_HOST2DEVICE | USB_CTRLTYPE_TYPE_CLASS | USB_CTRLTYPE_REC_INTERFACE,
                                    0x09, (u16)(type << 8), l->ep.iface, bytes, l->out_buf, xfer_cb, tag);
    if (ret < 0) l->out.pending = false;
    return ret >= 0;
}
#endif
