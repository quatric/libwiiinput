/* USB camera driver for libogc homebrew.
 *
 * Streams video from any USB Video Class (UVC 1.0, 1.1 or 1.5) webcam -- the
 * kind that needs no driver on a PC -- as MJPEG or uncompressed frames, over
 * isochronous or bulk endpoints.  CAM_Convert() turns every format into
 * pixels the Wii can show; its JPEG decoder is built in.
 *
 * Built only with HAVE_CAMERA (make WITH_CAMERA=1), and linked with
 * -Wl,--wrap=IOS_Open (see the README).
 */

#ifndef INPUT_CAMERA_H
#define INPUT_CAMERA_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Errors.  USB-level failures are returned as-is (always negative). */
#define CAM_OK       0
#define CAM_ENODEV   -1
#define CAM_EINVAL   -2
#define CAM_ESTATE   -3
#define CAM_ENOMODE  -4 /* the camera refused every mode that came close */
#define CAM_ENOMEM   -5
#define CAM_ETIMEOUT -6
#define CAM_EDATA    -7 /* a damaged frame */
#define CAM_ENOTSUP  -8

typedef enum {
    CAM_FMT_ANY,
    CAM_FMT_MJPEG,
    CAM_FMT_YUY2, /* the Wii's own framebuffer format */
    CAM_FMT_UYVY,
    CAM_FMT_NV12,
    CAM_FMT_I420,
    CAM_FMT_YV12,
    CAM_FMT_GREY,
} cam_format;

typedef struct {
    uint16_t vid, pid;
    char name[48];        /* product string, or "VID:PID" without one */
    uint16_t uvc_version; /* 0x0100, 0x0110, 0x0150 */
    bool bulk;            /* video comes over a bulk endpoint */
    int modes;            /* for CAM_ModeGet() */
} cam_info;

typedef struct {
    cam_format format;
    uint16_t width, height;
    uint16_t fps; /* CAM_ModeGet: the fastest offered */
} cam_mode;

/* Where the device scan and errors go, e.g. CAM_SetLog(printf). */
void CAM_SetLog(int (*print)(const char *fmt, ...));

/* Finds the first USB camera and reads its modes.  CAM_ENODEV when there is
 * none; call again to look for one plugged in later. */
int32_t CAM_Open(cam_info *info);
int32_t CAM_Close(void);
bool CAM_IsOpen(void);

int CAM_ModeCount(void);
bool CAM_ModeGet(int i, cam_mode *mode);

/* Starts streaming in the mode closest to `want`; zero fields and NULL mean no
 * preference (640x480 at 30).  The size counts most, then the frame rate; of
 * two equal modes the uncompressed one wins up to about 320x240 at 30 fps, and
 * MJPEG above that.  Ask for a format to get only that one.  What was agreed is
 * put in `got`, which may be NULL. */
int32_t CAM_Start(const cam_mode *want, cam_mode *got);
int32_t CAM_Stop(void);

/* False once the camera stops answering (unplugged): CAM_Close() it. */
bool CAM_Connected(void);

typedef struct {
    const uint8_t *data;
    uint32_t size;
    cam_format format;
    uint16_t width, height;
    uint32_t sequence; /* counts frames received, so gaps are frames skipped */
} cam_frame;

/* The newest frame, if one arrived since the last call.  Its data stays valid
 * until the next CAM_GetFrame() that returns true, or CAM_Stop().  An MJPEG
 * frame is a JPEG file as it is, except that many cameras leave out the
 * Huffman tables: CAM_SaveJPEG() puts them back. */
bool CAM_GetFrame(cam_frame *out);

/* ---- pixels -------------------------------------------------------------- */

typedef enum {
    CAM_OUT_YUYV,      /* 2 bytes a pixel, for the external framebuffer */
    CAM_OUT_RGB565,    /* u16 a pixel */
    CAM_OUT_RGB24,     /* r, g, b */
    CAM_OUT_GX_RGB565, /* 4x4 tiles for a GX_TF_RGB565 texture; flush it after */
} cam_out;

/* Converts a whole frame to `dst`, `stride` bytes from a row to the next (to
 * the next row of tiles for CAM_OUT_GX_RGB565); 0 means no padding.  Call it
 * from one thread at a time.  CAM_EDATA means the JPEG was damaged and `dst`
 * may be partly written. */
int32_t CAM_Convert(const cam_frame *frame, cam_out out, void *dst, uint32_t stride);

/* Copies an MJPEG frame to `dst` as a JPEG file any program reads, adding the
 * standard Huffman tables when they are missing.  Needs frame->size + 420
 * bytes; returns the file's size. */
int32_t CAM_SaveJPEG(const cam_frame *frame, void *dst, uint32_t capacity);

/* ---- camera controls ----------------------------------------------------- */

typedef enum {
    CAM_CTL_BRIGHTNESS,
    CAM_CTL_CONTRAST,
    CAM_CTL_HUE,
    CAM_CTL_SATURATION,
    CAM_CTL_SHARPNESS,
    CAM_CTL_GAMMA,
    CAM_CTL_WHITE_BALANCE, /* kelvin; turn CAM_CTL_WHITE_BALANCE_AUTO off first */
    CAM_CTL_BACKLIGHT,
    CAM_CTL_GAIN,
    CAM_CTL_POWER_LINE, /* flicker: 0 off, 1 50 Hz, 2 60 Hz */
    CAM_CTL_WHITE_BALANCE_AUTO,
    CAM_CTL_EXPOSURE_MODE, /* 1 manual, 2 auto, 4 shutter priority, 8 aperture priority */
    CAM_CTL_EXPOSURE,      /* 100 us units, in the manual modes */
    CAM_CTL_FOCUS,
    CAM_CTL_ZOOM,
    CAM_CTL_FOCUS_AUTO,
    CAM_CTL_COUNT
} cam_control;

typedef struct {
    int32_t min, max, step, def, cur;
} cam_range;

/* CAM_ENOTSUP when the camera does not have the control. */
int32_t CAM_ControlGet(cam_control ctl, cam_range *range);
int32_t CAM_ControlSet(cam_control ctl, int32_t value);

/* ---- large cameras on IOS58 ---------------------------------------------- */

/* IOS58 ignores a USB device whose configuration descriptor is over 2,048
 * bytes, which leaves out the Logitech C920 and others with many modes.  This
 * raises the limit to 4,096 in the running IOS58 (v6176 only, nothing else is
 * touched, and it is gone when IOS reloads).  It needs hardware access: the
 * Homebrew Channel gives it to apps whose meta.xml has <ahb_access/>.
 *
 * Call it first thing in main(), before anything uses USB: a camera IOS has
 * looked at already has to be plugged in again.  CAM_UnpatchIOS() MUST run
 * before the app exits, as IOS then reads into this app's memory. */
int32_t CAM_PatchIOS(void);
void CAM_UnpatchIOS(void);

/* ---- debugging ----------------------------------------------------------- */

typedef struct {
    uint32_t transfers, errors;
    int32_t last_error;
    uint32_t packets, failed_packets, bad_headers, error_bits;
    uint32_t frames, dropped;
    uint32_t bytes;
} cam_stats;

void CAM_GetStats(cam_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* INPUT_CAMERA_H */
