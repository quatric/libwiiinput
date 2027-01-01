/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB Video Class camera driver for libogc homebrew.  See input_camera.h.
 *
 * What IOS58 wants of a camera (the host side of an alternate setting, device
 * parameters before use, cancelling an endpoint, failed packets in the size
 * table) was worked out by cmyksoda's WiiCam; the older /dev/usb/oh0 route is
 * the one wii-camera used. */

#ifdef HAVE_CAMERA

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gccore.h>
#include <ogc/cache.h>
#include <ogc/ipc.h>
#include <ogc/lwp.h>
#include <ogc/machine/processor.h>
#include <ogc/mutex.h>
#include <ogc/usb.h>

#include "input_camera.h"
#include "libinput_camera_uvc.h"

#define MAX_DEVICES  32
#define STACKSIZE    16384
#define PRIORITY     80

/* ---- transfers ------------------------------------------------------------
 *
 * 16 isochronous packets are 2 ms at high speed and 16 ms at full speed; four
 * such transfers in flight ride out a busy main loop.  libogc adds the packet
 * sizes up in 16 bits, so a transfer stays under 64 KB.
 */
#define SLOTS        4
#define ISO_PACKETS  16
#define MAX_CAPACITY 3072
#define SLOT_BYTES   (ISO_PACKETS * MAX_CAPACITY)
#define CTL_BYTES    4096
#define PARAM_BYTES  192
#define POISON       0xEE
#define GIVE_UP      200 /* failed transfers in a row */

/* IOS's USB drivers only work on buffers in MEM2 (see libinput_wiispeak.c).
 * This one is taken once and kept: a transfer that never completes may still
 * land in it. */
typedef struct {
    u8 data[SLOTS][SLOT_BYTES];
    u16 sizes[SLOTS][ISO_PACKETS];
    u8 ctl[CTL_BYTES];
    u8 params[PARAM_BYTES];
    u32 input[8];
} dma_bank;

_Static_assert(sizeof(((dma_bank *)0)->sizes[0]) % 32 == 0, "size tables share a cache line");

static dma_bank *cam_dma;

typedef struct {
    volatile bool done;
    volatile bool pending; /* submitted and not yet collected */
    volatile s32 res;
} cam_xfer;

static cam_xfer cam_x[SLOTS];
static cam_xfer cam_ctl_x;

static s32 cam_fd = -1;
static bool cam_opened;
static bool cam_v5; /* through /dev/usb/ven, not /dev/usb/oh0 */
static bool cam_high_speed;
static bool cam_alt_set;
static cam_uvc cam_dev;
static cam_info cam_id;

static volatile bool cam_running, cam_lost;
static lwp_t cam_thread = LWP_THREAD_NULL;
static u8 cam_stack[STACKSIZE] ATTRIBUTE_ALIGN(32);

static u32 cam_capacity;       /* bytes per packet */
static u32 cam_transfer_bytes; /* bytes per transfer */
static cam_mode cam_running_mode;
static cam_asm cam_frames;

/* One buffer being filled, one complete, one with the app. */
static u8 *cam_buf[3];
static int cam_write, cam_ready, cam_read;
static u32 cam_ready_size, cam_ready_seq, cam_seq;
static bool cam_fresh;
static mutex_t cam_lock = LWP_MUTEX_NULL;

static cam_stats cam_st;

static int (*cam_logger)(const char *fmt, ...);
#define cam_log(...) (cam_logger ? (void)cam_logger(__VA_ARGS__) : (void)0)

void CAM_SetLog(int (*print)(const char *fmt, ...))
{
    cam_logger = print;
}

/* ---- /dev/usb/ven ---------------------------------------------------------
 *
 * libogc has no call for a few of its requests and keeps its handle to
 * itself, so the link wrap notes the handle as libogc opens it.  IOS gives
 * the interface to one opener only.
 */
#define VEN_GETDEVPARAMS   3
#define VEN_SETALTERNATE   7
#define VEN_CANCELENDPOINT 17

s32 __real_IOS_Open(const char *path, u32 mode);
s32 __wrap_IOS_Open(const char *path, u32 mode);

static s32 ven_fd = -1;

s32 __wrap_IOS_Open(const char *path, u32 mode)
{
    s32 fd = __real_IOS_Open(path, mode);

    if (fd >= 0 && path && strcmp(path, "/dev/usb/ven") == 0) ven_fd = fd;
    return fd;
}

static s32 ven_request(s32 request, s32 device_id, u8 arg, void *out, u32 out_len)
{
    u32 *in = cam_dma->input;

    if (ven_fd < 0) return IPC_ENOENT;
    memset(in, 0, 32);
    in[0] = (u32)device_id;
    ((u8 *)in)[8] = arg;
    return IOS_Ioctl(ven_fd, request, in, 32, out, out_len);
}

/* ---- memory -------------------------------------------------------------- */

static bool alloc_dma(void)
{
    u32 level, lo, hi, base;

    if (cam_dma) return true;

    _CPU_ISR_Disable(level);
    lo = (u32)SYS_GetArena2Lo();
    hi = (u32)SYS_GetArena2Hi();
    base = (hi - sizeof(dma_bank)) & ~31u;
    if (hi > sizeof(dma_bank) && base >= lo) {
        SYS_SetArena2Hi((void *)base);
        cam_dma = (dma_bank *)base;
    }
    _CPU_ISR_Restore(level);

    if (!cam_dma) {
        /* the app's heap has all of MEM2: then it can give us some */
        dma_bank *p = memalign(32, (sizeof(dma_bank) + 31) & ~31u);

        if ((u32)p < 0x90000000) {
            free(p);
            return false;
        }
        cam_dma = p;
    }
    memset(cam_dma, 0, sizeof(*cam_dma));
    DCFlushRange(cam_dma, sizeof(*cam_dma));
    return true;
}

/* ---- control transfers ---------------------------------------------------- */

static s32 xfer_cb(s32 result, void *arg)
{
    cam_xfer *x = arg;

    x->res = result;
    x->done = true;
    return 0;
}

static bool wait_done(const cam_xfer *x, int ms)
{
    for (; !x->done && ms > 0; ms--)
        usleep(1000);
    return x->done;
}

/* With a deadline, which libogc's own synchronous calls do not have.  Returns
 * the bytes moved. */
static int cam_ctrl(void *ctx, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, void *data, uint16_t len)
{
    u8 *buf = cam_dma->ctl;
    s32 ret;

    (void)ctx;
    if (len > CTL_BYTES) return CAM_EINVAL;
    if (cam_ctl_x.pending && !wait_done(&cam_ctl_x, 500)) return CAM_ETIMEOUT;

    memset(buf, 0, (len + 31) & ~31);
    if (!(type & 0x80) && len) memcpy(buf, data, len);
    DCFlushRange(buf, CTL_BYTES);

    cam_ctl_x.done = false;
    cam_ctl_x.pending = true;
    if (type & 0x80)
        ret = USB_ReadCtrlMsgAsync(cam_fd, type, req, val, idx, len, buf, xfer_cb, &cam_ctl_x);
    else
        ret = USB_WriteCtrlMsgAsync(cam_fd, type, req, val, idx, len, len ? buf : NULL, xfer_cb, &cam_ctl_x);
    if (ret < 0) {
        cam_ctl_x.pending = false;
        return ret;
    }
    if (!wait_done(&cam_ctl_x, 1000)) return CAM_ETIMEOUT; /* stays pending */
    cam_ctl_x.pending = false;

    ret = cam_ctl_x.res;
    if (ret < 0) return ret;
    /* IOS58 counts the eight bytes of the setup packet too */
    if (ret > len) ret = ret - 8 > len ? len : ret - 8;
    if (ret < 0) ret = 0;
    if ((type & 0x80) && len) {
        DCInvalidateRange(buf, CTL_BYTES);
        memcpy(data, buf, len);
    }
    return ret;
}

/* ---- finding a camera ----------------------------------------------------- */

static void read_name(u8 index)
{
    u8 buf[64];
    int ret, i, n = 0;

    snprintf(cam_id.name, sizeof(cam_id.name), "%04x:%04x", cam_id.vid, cam_id.pid);
    if (!index) return;

    memset(buf, 0, sizeof(buf));
    ret = cam_ctrl(NULL, 0x80, USB_REQ_GETDESCRIPTOR, (USB_DT_STRING << 8) | index, 0x0409, buf, sizeof(buf));
    if (ret < 4 || buf[1] != USB_DT_STRING) return;
    if (buf[0] < ret) ret = buf[0];
    for (i = 2; i + 1 < ret && n + 1 < (int)sizeof(cam_id.name); i += 2) {
        u16 c = cam_le16(buf + i);

        if (!c) break;
        cam_id.name[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    while (n > 0 && cam_id.name[n - 1] == ' ')
        n--;
    if (n > 0) cam_id.name[n] = '\0';
}

/* With cam_fd open, reads the descriptors and decides whether it is a camera
 * we can use.  `stream_if` is the interface a /dev/usb/ven entry stands for. */
static bool probe_camera(u16 vid, u16 pid, int stream_if)
{
    static u8 cfg[CTL_BYTES];
    u8 dev[18];
    int ret, i;
    u16 total;

    memset(dev, 0, sizeof(dev));
    ret = cam_ctrl(NULL, 0x80, USB_REQ_GETDESCRIPTOR, USB_DT_DEVICE << 8, 0, dev, sizeof(dev));
    if (ret < 0 || dev[1] != USB_DT_DEVICE) {
        cam_log("  %04x:%04x: no device descriptor (%d)\n", vid, pid, ret);
        return false;
    }
    memset(cfg, 0, 9);
    ret = cam_ctrl(NULL, 0x80, USB_REQ_GETDESCRIPTOR, USB_DT_CONFIG << 8, 0, cfg, 9);
    if (ret < 0 || cfg[1] != USB_DT_CONFIG) {
        cam_log("  %04x:%04x: no config descriptor (%d)\n", vid, pid, ret);
        return false;
    }
    total = cam_le16(cfg + 2);
    if (total > CTL_BYTES) total = CTL_BYTES;
    ret = cam_ctrl(NULL, 0x80, USB_REQ_GETDESCRIPTOR, USB_DT_CONFIG << 8, 0, cfg, total);
    if (ret < 0) {
        cam_log("  %04x:%04x: config read failed (%d)\n", vid, pid, ret);
        return false;
    }
    if (!cam_uvc_parse(cfg, total, stream_if, &cam_dev)) {
        cam_log("  %04x:%04x: no video we can use\n", vid, pid);
        return false;
    }

    memset(&cam_id, 0, sizeof(cam_id));
    cam_id.vid = vid;
    cam_id.pid = pid;
    cam_id.uvc_version = cam_dev.version;
    cam_id.bulk = cam_dev.bulk;
    cam_id.modes = cam_dev.nframes;
    read_name(dev[15]);

    /* /dev/usb/oh0 is the full-speed controller. */
    cam_high_speed = cam_v5 && dev[3] >= 2;
    for (i = 0; cam_v5 && i < cam_dev.nalts; i++)
        if (cam_dev.bulk && cam_dev.alts[i].capacity < 512) cam_high_speed = false;

    cam_log("  %s (%04x:%04x): UVC %x.%02x, if %u ep %02x %s, %d modes\n", cam_id.name, vid, pid, cam_dev.version >> 8,
            cam_dev.version & 0xFF, cam_dev.stream_if, cam_dev.endpoint, cam_dev.bulk ? "bulk" : "iso",
            cam_dev.nframes);
    return true;
}

/* An IOS58 list entry is one interface of a device.  IOS has to be asked for
 * its parameters before it will use it; they include the interface's class,
 * in the processor's byte order. */
static bool try_ven(const usb_device_entry *e)
{
    const u8 *interface = cam_dma->params + 52;
    s32 ret;

    /* Never closed again when it is not ours: libogc would tell the driver
     * that does use it that it was unplugged. */
    if (USB_OpenDevice(e->device_id, e->vid, e->pid, &cam_fd) < 0) return false;
    memset(cam_dma->params, 0, PARAM_BYTES);
    DCFlushRange(cam_dma->params, PARAM_BYTES);
    ret = ven_request(VEN_GETDEVPARAMS, e->device_id, 0, cam_dma->params, PARAM_BYTES);
    if (ret < 0) {
        cam_log("  %04x:%04x: no parameters (%d)\n", e->vid, e->pid, (int)ret);
        return false;
    }
    DCInvalidateRange(cam_dma->params, PARAM_BYTES);
    if (interface[1] != USB_DT_INTERFACE || interface[5] != 0x0E || interface[6] != 0x02) return false;
    cam_v5 = true;
    return probe_camera(e->vid, e->pid, interface[2]);
}

static bool try_oh0(u16 vid, u16 pid)
{
    u8 cfg = 0;

    if (USB_OpenDevice(USB_OH0_DEVICE_ID, vid, pid, &cam_fd) < 0) return false;
    cam_v5 = false;
    if (probe_camera(vid, pid, CAM_ANY_INTERFACE)) {
        if (USB_GetConfiguration(cam_fd, &cfg) < 0 || cfg == 0)
            cam_log("  set config: %d\n", (int)USB_SetConfiguration(cam_fd, cam_dev.configuration));
        return true;
    }
    USB_CloseDevice(&cam_fd);
    return false;
}

static bool find_camera(void)
{
    static usb_device_entry list[MAX_DEVICES] ATTRIBUTE_ALIGN(32);
    int pass, i, k;

    /* Video class first; then everything, since some IOSes only match the
     * class of a device's first interface. */
    for (pass = 0; pass < 2; pass++) {
        u8 count = 0;

        memset(list, 0, sizeof(list));
        if (USB_GetDeviceList(list, MAX_DEVICES, pass ? 0 : 0x0E, &count) < 0) continue;
        if (count > MAX_DEVICES) count = MAX_DEVICES;
        for (i = 0; i < count; i++) {
            const usb_device_entry *e = &list[i];

            if (!e->vid && !e->pid) continue;
            if (e->device_id < 0) { /* /dev/usb/ven's; /dev/usb/hid's are positive */
                if (pass == 0 && try_ven(e)) return true;
            } else if (e->device_id == 0) {
                if (e->vid == 0x057E && e->pid == 0x0308) continue; /* the Wii Speak */
                for (k = 0; k < i; k++)
                    if (list[k].vid == e->vid && list[k].pid == e->pid) break;
                if (k == i && try_oh0(e->vid, e->pid)) return true;
            }
        }
    }
    return false;
}

int32_t CAM_Open(cam_info *info)
{
    static bool settled;
    int tries;

    if (cam_opened) return CAM_ESTATE;
    if (!alloc_dma()) return CAM_ENOMEM;
    if (cam_lock == LWP_MUTEX_NULL) LWP_MutexInit(&cam_lock, false);
    if (USB_Initialize() < 0) return CAM_ENOMEM;

    /* IOS58 fills its list in the background after USB starts. */
    for (tries = settled || ven_fd < 0 ? 1 : 10; !find_camera(); usleep(100 * 1000)) {
        cam_fd = -1;
        if (--tries == 0) {
            settled = true;
            return CAM_ENODEV;
        }
    }
    settled = true;

    memset(&cam_st, 0, sizeof(cam_st));
    cam_lost = false;
    cam_alt_set = false;
    cam_opened = true;
    if (info) *info = cam_id;
    return CAM_OK;
}

bool CAM_IsOpen(void)
{
    return cam_opened;
}

bool CAM_Connected(void)
{
    return cam_opened && !cam_lost;
}

int CAM_ModeCount(void)
{
    return cam_opened ? cam_dev.nframes : 0;
}

bool CAM_ModeGet(int i, cam_mode *mode)
{
    const cam_uvc_frame *f;
    u32 fastest;
    int k;

    if (!mode || i < 0 || i >= CAM_ModeCount()) return false;
    f = &cam_dev.frames[i];
    fastest = f->count ? f->intervals[0] : f->min;
    for (k = 1; k < f->count; k++)
        if (f->intervals[k] < fastest) fastest = f->intervals[k];
    mode->format = f->format;
    mode->width = f->width;
    mode->height = f->height;
    mode->fps = cam_fps(fastest);
    return true;
}

/* ---- streaming ------------------------------------------------------------ */

static s32 select_alt(u8 alt)
{
    /* IOS58 has to set its own side of the endpoint up as well. */
    if (cam_v5) return ven_request(VEN_SETALTERNATE, cam_fd, alt, NULL, 0);
    return USB_SetAlternativeInterface(cam_fd, cam_dev.stream_if, alt);
}

static void frame_done(cam_asm *a, uint32_t size)
{
    int t;

    LWP_MutexLock(cam_lock);
    t = cam_ready;
    cam_ready = cam_write;
    cam_write = t;
    cam_ready_size = size;
    cam_ready_seq = ++cam_seq;
    cam_fresh = true;
    LWP_MutexUnlock(cam_lock);
    a->data = cam_buf[cam_write];
}

bool CAM_GetFrame(cam_frame *out)
{
    bool got = false;
    int t;

    if (!out || !cam_running) return false;
    LWP_MutexLock(cam_lock);
    if (cam_fresh) {
        t = cam_read;
        cam_read = cam_ready;
        cam_ready = t;
        cam_fresh = false;
        out->data = cam_buf[cam_read];
        out->size = cam_ready_size;
        out->sequence = cam_ready_seq;
        out->format = cam_running_mode.format;
        out->width = cam_running_mode.width;
        out->height = cam_running_mode.height;
        got = true;
    }
    LWP_MutexUnlock(cam_lock);
    return got;
}

static s32 submit(int slot)
{
    cam_xfer *x = &cam_x[slot];
    u16 *sizes = cam_dma->sizes[slot];
    u8 *data = cam_dma->data[slot];
    s32 ret;
    int i;

    if (!cam_v5) memset(data, POISON, cam_transfer_bytes);
    DCFlushRange(data, cam_transfer_bytes);

    x->done = false;
    x->pending = true;
    if (cam_dev.bulk) {
        ret = USB_ReadBlkMsgAsync(cam_fd, cam_dev.endpoint, (u16)cam_transfer_bytes, data, xfer_cb, x);
    } else {
        for (i = 0; i < ISO_PACKETS; i++)
            sizes[i] = (u16)cam_capacity;
        DCFlushRange(sizes, sizeof(cam_dma->sizes[slot]));
        ret = USB_ReadIsoMsgAsync(cam_fd, cam_dev.endpoint, ISO_PACKETS, sizes, data, xfer_cb, x);
    }
    if (ret < 0) {
        x->pending = false;
        cam_st.errors++;
        cam_st.last_error = ret;
    }
    return ret;
}

/* IOS keeps the packets at the spacing asked for and writes their real
 * lengths into the size table.  A length over the size asked for holds the
 * controller's status in its top four bits: under IOS58 that is a failed
 * packet, while /dev/usb/oh0 hands out the controller's words as they are,
 * where status 9 is an ordinary short packet.  If oh0 left the table alone,
 * the poison the buffer was filled with tells where the data stops. */
static void consume_iso(int slot)
{
    const u16 *sizes = cam_dma->sizes[slot];
    bool untouched = !cam_v5;
    int i;

    for (i = 0; i < ISO_PACKETS; i++)
        if (sizes[i] != cam_capacity) untouched = false;

    for (i = 0; i < ISO_PACKETS; i++) {
        const u8 *p = cam_dma->data[slot] + (u32)i * cam_capacity;
        u32 len = sizes[i];

        if (len > cam_capacity) {
            if (!cam_v5 && (len >> 12) == 9 && (len & 0x7FF) <= cam_capacity) {
                len &= 0x7FF;
            } else {
                cam_st.failed_packets++;
                cam_asm_lost(&cam_frames);
                continue;
            }
        } else if (untouched) {
            while (len && p[len - 1] == POISON)
                len--;
        }
        cam_asm_packet(&cam_frames, p, len);
    }
}

/* Keeps every slot queued and collects them in submission order. */
static void *cam_worker(void *arg)
{
    int slot, failures = 0;

    (void)arg;
    for (slot = 0; slot < SLOTS; slot++)
        submit(slot);

    for (slot = 0; cam_running && !cam_lost; slot = (slot + 1) % SLOTS) {
        cam_xfer *x = &cam_x[slot];
        s32 ret;

        if (!x->pending && submit(slot) < 0) {
            if (++failures >= GIVE_UP) cam_lost = true;
            usleep(1000);
            continue;
        }
        while (!x->done && cam_running)
            usleep(250);
        if (!x->done) break;
        x->pending = false;

        ret = x->res;
        cam_st.transfers++;
        if (ret < 0) {
            /* Back off: failures can come back instantly, and this thread
             * outranks the main loop. */
            cam_st.errors++;
            cam_st.last_error = ret;
            cam_asm_lost(&cam_frames);
            if (++failures >= GIVE_UP) cam_lost = true;
            usleep(1000);
        } else {
            failures = 0;
            DCInvalidateRange(cam_dma->data[slot], cam_transfer_bytes);
            if (cam_dev.bulk) {
                u32 len = (u32)ret < cam_transfer_bytes ? (u32)ret : cam_transfer_bytes;

                cam_asm_bulk(&cam_frames, cam_dma->data[slot], len, len < cam_transfer_bytes);
            } else {
                DCInvalidateRange(cam_dma->sizes[slot], sizeof(cam_dma->sizes[slot]));
                consume_iso(slot);
            }
        }
        if (cam_running && !cam_lost) submit(slot);
    }
    return NULL;
}

static void free_frames(void)
{
    int i;

    for (i = 0; i < 3; i++) {
        free(cam_buf[i]);
        cam_buf[i] = NULL;
    }
}

static bool transfers_done(int ms)
{
    int i;

    for (i = 0; i < SLOTS; i++) {
        if (!cam_x[i].pending) continue;
        if (!wait_done(&cam_x[i], ms)) return false;
        cam_x[i].pending = false;
    }
    return true;
}

static s32 start_mode(const cam_choice *choice)
{
    const cam_uvc_frame *f = &cam_dev.frames[choice->frame];
    cam_agreed agreed;
    u32 raw = cam_raw_size(f->format, f->width, f->height), capacity;
    u8 alt;
    s32 ret;
    int i;

    if (!cam_uvc_negotiate(&cam_dev, choice, cam_ctrl, NULL, &agreed)) {
        cam_log("  %ux%u format %u: refused\n", f->width, f->height, f->format);
        return CAM_ENOMODE;
    }

    /* A camera's word for the size of a JPEG is often wild either way. */
    capacity = raw;
    if (!raw) {
        u32 most = (u32)f->width * f->height * 2;

        capacity = agreed.max_size > most ? most : agreed.max_size;
        if (capacity < 65536) capacity = 65536;
    }
    for (i = 0; i < 3; i++) {
        cam_buf[i] = memalign(32, (capacity + 31) & ~31u);
        if (!cam_buf[i]) return CAM_ENOMEM;
    }

    alt = cam_dev.alts[agreed.alt].number;
    if (cam_dev.bulk) {
        /* one payload a transfer where it fits, in whole packets */
        u32 packet = cam_dev.alts[agreed.alt].capacity;

        cam_transfer_bytes = agreed.payload < SLOT_BYTES ? agreed.payload : SLOT_BYTES;
        cam_transfer_bytes = (cam_transfer_bytes + packet - 1) / packet * packet;
        if (cam_transfer_bytes > SLOT_BYTES) cam_transfer_bytes = SLOT_BYTES / packet * packet;
    } else {
        cam_capacity = cam_dev.alts[agreed.alt].capacity;
        cam_transfer_bytes = cam_capacity * ISO_PACKETS;
    }
    if (alt) {
        ret = select_alt(alt);
        cam_log("  alt %u (%u bytes): %d\n", alt, cam_dev.alts[agreed.alt].capacity, (int)ret);
        if (ret < 0) return ret;
        cam_alt_set = true;
    }

    cam_running_mode.format = f->format;
    cam_running_mode.width = f->width;
    cam_running_mode.height = f->height;
    cam_running_mode.fps = cam_fps(agreed.interval);

    cam_write = 0;
    cam_ready = 1;
    cam_read = 2;
    cam_fresh = false;
    cam_asm_init(&cam_frames, cam_buf[cam_write], capacity, raw);
    cam_frames.payload_max = agreed.payload;
    cam_frames.done = frame_done;

    cam_running = true;
    if (LWP_CreateThread(&cam_thread, cam_worker, NULL, cam_stack, STACKSIZE, PRIORITY) < 0) {
        cam_running = false;
        cam_thread = LWP_THREAD_NULL;
        return CAM_ENOMEM;
    }
    return CAM_OK;
}

int32_t CAM_Start(const cam_mode *want, cam_mode *got)
{
    static const cam_mode any;
    cam_choice choices[8];
    int n, i;
    s32 ret = CAM_ENOMODE;

    if (!cam_opened || cam_running) return CAM_ESTATE;
    if (cam_lost) return CAM_ENODEV;
    if (!transfers_done(500)) return CAM_ETIMEOUT;

    n = cam_uvc_rank(&cam_dev, want ? want : &any, cam_high_speed, choices, 8);
    for (i = 0; i < n; i++) {
        ret = start_mode(&choices[i]);
        if (ret == CAM_OK) break;
        free_frames();
        if (cam_alt_set) {
            select_alt(0);
            cam_alt_set = false;
        }
        if (ret == CAM_ENOMEM) break;
    }
    if (ret != CAM_OK) return ret;
    cam_log("  streaming %ux%u format %u at %u fps\n", cam_running_mode.width, cam_running_mode.height,
            cam_running_mode.format, cam_running_mode.fps);
    if (got) *got = cam_running_mode;
    return CAM_OK;
}

int32_t CAM_Stop(void)
{
    bool drained;

    if (!cam_running) return CAM_OK;
    cam_running = false;
    LWP_JoinThread(cam_thread, NULL);
    cam_thread = LWP_THREAD_NULL;

    /* IOS still owns what is queued until each transfer comes back. */
    if (cam_v5) ven_request(VEN_CANCELENDPOINT, cam_fd, cam_dev.endpoint, NULL, 0);
    drained = transfers_done(500);
    if (cam_alt_set) {
        /* to the setting that uses no bandwidth */
        select_alt(0);
        cam_alt_set = false;
    } else if (cam_dev.bulk && !cam_v5) {
        /* how a bulk camera is told to stop */
        USB_ClearHalt(cam_fd, cam_dev.endpoint);
    }
    if (!drained) drained = transfers_done(500);
    cam_log("  stopped%s: %u frames, %u dropped\n", drained ? "" : " (transfers left)", (unsigned)cam_frames.frames,
            (unsigned)cam_frames.dropped);
    free_frames();
    return drained ? CAM_OK : CAM_ETIMEOUT;
}

int32_t CAM_Close(void)
{
    if (!cam_opened) return CAM_ESTATE;
    CAM_Stop();
    USB_CloseDevice(&cam_fd);
    cam_fd = -1;
    cam_opened = false;
    return CAM_OK;
}

void CAM_GetStats(cam_stats *out)
{
    if (!out) return;
    *out = cam_st;
    out->packets = cam_frames.packets;
    out->bad_headers = cam_frames.bad_headers;
    out->error_bits = cam_frames.error_bits;
    out->frames = cam_frames.frames;
    out->dropped = cam_frames.dropped;
    out->bytes = cam_frames.bytes;
}

/* ---- camera controls ------------------------------------------------------ */

#define GET_CUR 0x81
#define GET_MIN 0x82
#define GET_MAX 0x83
#define GET_RES 0x84
#define GET_DEF 0x87
#define SET_CUR 0x01

static const struct {
    bool camera; /* the camera terminal's, not the processing unit's */
    u8 bit, selector, size;
    bool is_signed, ranged;
} controls[CAM_CTL_COUNT] = {
    [CAM_CTL_BRIGHTNESS] = {false, 0, 0x02, 2, true, true},
    [CAM_CTL_CONTRAST] = {false, 1, 0x03, 2, false, true},
    [CAM_CTL_HUE] = {false, 2, 0x06, 2, true, true},
    [CAM_CTL_SATURATION] = {false, 3, 0x07, 2, false, true},
    [CAM_CTL_SHARPNESS] = {false, 4, 0x08, 2, false, true},
    [CAM_CTL_GAMMA] = {false, 5, 0x09, 2, false, true},
    [CAM_CTL_WHITE_BALANCE] = {false, 6, 0x0A, 2, false, true},
    [CAM_CTL_BACKLIGHT] = {false, 8, 0x01, 2, false, true},
    [CAM_CTL_GAIN] = {false, 9, 0x04, 2, false, true},
    [CAM_CTL_POWER_LINE] = {false, 10, 0x05, 1, false, false},
    [CAM_CTL_WHITE_BALANCE_AUTO] = {false, 12, 0x0B, 1, false, false},
    [CAM_CTL_EXPOSURE_MODE] = {true, 1, 0x02, 1, false, false},
    [CAM_CTL_EXPOSURE] = {true, 3, 0x04, 4, false, true},
    [CAM_CTL_FOCUS] = {true, 5, 0x06, 2, false, true},
    [CAM_CTL_ZOOM] = {true, 9, 0x0B, 2, false, true},
    [CAM_CTL_FOCUS_AUTO] = {true, 17, 0x08, 1, false, false},
};

static u8 control_unit(cam_control ctl)
{
    u32 has;

    if ((unsigned)ctl >= CAM_CTL_COUNT) return 0;
    has = controls[ctl].camera ? cam_dev.camera_controls : cam_dev.processing_controls;
    if (!(has & (1u << controls[ctl].bit))) return 0;
    return controls[ctl].camera ? cam_dev.camera_id : cam_dev.processing_id;
}

static int control_read(cam_control ctl, u8 req, s32 *out)
{
    u8 v[4] = {0, 0, 0, 0};
    int ret = cam_ctrl(NULL, 0xA1, req, (u16)(controls[ctl].selector << 8),
                       (u16)((control_unit(ctl) << 8) | cam_dev.control_if), v, controls[ctl].size);

    if (ret < 0) return ret;
    if (controls[ctl].size == 4)
        *out = (s32)cam_le32(v);
    else if (controls[ctl].size == 1)
        *out = v[0];
    else
        *out = controls[ctl].is_signed ? (s16)cam_le16(v) : cam_le16(v);
    return CAM_OK;
}

int32_t CAM_ControlGet(cam_control ctl, cam_range *range)
{
    int ret;

    if (!range) return CAM_EINVAL;
    if (!cam_opened) return CAM_ESTATE;
    if (!control_unit(ctl)) return CAM_ENOTSUP;

    memset(range, 0, sizeof(*range));
    ret = control_read(ctl, GET_CUR, &range->cur);
    if (ret < 0) return ret;
    if (control_read(ctl, GET_DEF, &range->def) < 0) range->def = range->cur;
    range->step = 1;
    if (!controls[ctl].ranged) {
        range->max = ctl == CAM_CTL_POWER_LINE ? 2 : ctl == CAM_CTL_EXPOSURE_MODE ? 8 : 1;
        return CAM_OK;
    }
    ret = control_read(ctl, GET_MIN, &range->min);
    if (ret >= 0) ret = control_read(ctl, GET_MAX, &range->max);
    if (ret < 0) return ret;
    if (control_read(ctl, GET_RES, &range->step) < 0 || range->step < 1) range->step = 1;
    return CAM_OK;
}

int32_t CAM_ControlSet(cam_control ctl, int32_t value)
{
    u8 v[4] = {(u8)value, (u8)(value >> 8), (u8)(value >> 16), (u8)(value >> 24)};
    int ret;

    if (!cam_opened) return CAM_ESTATE;
    if (!control_unit(ctl)) return CAM_ENOTSUP;
    ret = cam_ctrl(NULL, 0x21, SET_CUR, (u16)(controls[ctl].selector << 8),
                   (u16)((control_unit(ctl) << 8) | cam_dev.control_if), v, controls[ctl].size);
    return ret < 0 ? ret : CAM_OK;
}

#endif /* HAVE_CAMERA */
