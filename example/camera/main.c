/* Shows what a USB camera sees, to check the driver on real hardware.
 *
 *   A            save a photo to sd:/camera
 *   left/right   the camera's other modes
 *   up/down      brightness
 *   1            details on/off
 *   HOME         quit
 *
 * A log is kept in sd:/camera/log.txt. */
#include <fat.h>
#include <gccore.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>

#include "input_camera.h"
#include "input_wii.h"

static FILE *logfile;
static GXRModeObj *video;
static u8 *xfb;

static int say(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (logfile) {
        va_start(ap, fmt);
        vfprintf(logfile, fmt, ap);
        va_end(ap);
        fflush(logfile);
    }
    return 0;
}

static void clear_screen(void)
{
    VIDEO_ClearFrameBuffer(video, xfb, COLOR_BLACK);
    printf("\x1b[2;0H");
}

/* Centres the picture in the framebuffer, leaving out what does not fit. */
static void show(const u8 *pixels, int w, int h)
{
    int cols = w < video->fbWidth ? w : video->fbWidth, rows = h < video->xfbHeight ? h : video->xfbHeight;
    const u8 *src = pixels + (((h - rows) / 2) * w + ((w - cols) / 2 & ~1)) * 2;
    u8 *dst = xfb + (((video->xfbHeight - rows) / 2) * video->fbWidth + ((video->fbWidth - cols) / 2 & ~1)) * 2;
    int y;

    for (y = 0; y < rows; y++, src += w * 2, dst += video->fbWidth * 2) {
        memcpy(dst, src, (size_t)cols * 2);
        DCStoreRangeNoSync(dst, (u32)cols * 2);
    }
}

static void save_photo(const cam_frame *frame)
{
    static int number;
    struct stat st;
    char path[48];
    FILE *f;

    do {
        snprintf(path, sizeof(path), "sd:/camera/photo%04d.%s", number++,
                 frame->format == CAM_FMT_MJPEG ? "jpg" : "ppm");
    } while (stat(path, &st) == 0);
    f = fopen(path, "wb");
    if (!f) {
        say("cannot write %s\n", path);
        return;
    }
    if (frame->format == CAM_FMT_MJPEG) {
        u32 room = frame->size + 420;
        u8 *jpeg = malloc(room);
        s32 size = jpeg ? CAM_SaveJPEG(frame, jpeg, room) : CAM_ENOMEM;

        if (size > 0) fwrite(jpeg, 1, (size_t)size, f);
        free(jpeg);
    } else {
        u32 size = (u32)frame->width * frame->height * 3;
        u8 *rgb = malloc(size);

        if (rgb && CAM_Convert(frame, CAM_OUT_RGB24, rgb, 0) == CAM_OK) {
            fprintf(f, "P6\n%u %u\n255\n", frame->width, frame->height);
            fwrite(rgb, 1, size, f);
        }
        free(rgb);
    }
    fclose(f);
    say("saved %s\n", path);
}

/* Streams one mode until a button asks for something else: the step to
 * another mode, or 0 to quit or look for the camera again. */
static int view(const cam_mode *want, bool *quit)
{
    cam_mode mode;
    cam_frame frame;
    u8 *pixels;
    u32 shown = 0, damaged = 0, decode_us = 0;
    u64 started;
    bool details = true;
    int step = 0;
    s32 ret = CAM_Start(want, &mode);

    clear_screen();
    if (ret != CAM_OK) {
        say("%ux%u format %u: cannot start (%d)\n", want->width, want->height, want->format, (int)ret);
        if (!CAM_Connected()) return 0;
        sleep(1);
        return 1;
    }
    pixels = memalign(32, (size_t)mode.width * mode.height * 2);
    started = gettime();

    while (pixels && CAM_Connected() && !step) {
        u32 down;

        INPUT_Update();
        down = INPUT_ButtonsDown();
        if (down & WPAD_BUTTON_HOME) {
            *quit = true;
            break;
        }
        if (down & WPAD_BUTTON_RIGHT) step = 1;
        if (down & WPAD_BUTTON_LEFT) step = -1;
        if (down & WPAD_BUTTON_1) {
            details = !details;
            clear_screen();
        }
        if (down & (WPAD_BUTTON_UP | WPAD_BUTTON_DOWN)) {
            cam_range r;

            if (CAM_ControlGet(CAM_CTL_BRIGHTNESS, &r) == CAM_OK) {
                s32 by = (r.max - r.min) / 16;

                if (by < r.step) by = r.step;
                r.cur += (down & WPAD_BUTTON_UP) ? by : -by;
                if (r.cur < r.min) r.cur = r.min;
                if (r.cur > r.max) r.cur = r.max;
                CAM_ControlSet(CAM_CTL_BRIGHTNESS, r.cur);
            }
        }

        if (CAM_GetFrame(&frame)) {
            u64 before = gettime();

            if (CAM_Convert(&frame, CAM_OUT_YUYV, pixels, 0) == CAM_OK) {
                decode_us = (u32)ticks_to_microsecs(gettime() - before);
                show(pixels, frame.width, frame.height);
                shown++;
            } else {
                damaged++;
            }
            if (down & WPAD_BUTTON_A) save_photo(&frame);
        }
        if (details) {
            u32 ms = (u32)ticks_to_millisecs(gettime() - started);
            cam_stats st;

            CAM_GetStats(&st);
            printf("\x1b[2;2H%ux%u %s %u fps, shown %u.%u fps, %u us each \n", mode.width, mode.height,
                   mode.format == CAM_FMT_MJPEG ? "MJPEG" : "raw", mode.fps, (unsigned)(shown * 1000 / (ms + 1)),
                   (unsigned)(shown * 10000 / (ms + 1) % 10), (unsigned)decode_us);
            printf("  frames %u dropped %u damaged %u, packets %u failed %u, errors %u (%d) \n", (unsigned)st.frames,
                   (unsigned)st.dropped, (unsigned)damaged, (unsigned)st.packets, (unsigned)st.failed_packets,
                   (unsigned)st.errors, (int)st.last_error);
        }
        VIDEO_WaitVSync();
    }
    CAM_Stop();
    {
        cam_stats st;

        CAM_GetStats(&st);
        say("%ux%u format %u: shown %u, frames %u dropped %u damaged %u, packets %u failed %u bad %u, errors %u (%d)\n",
            mode.width, mode.height, mode.format, (unsigned)shown, (unsigned)st.frames, (unsigned)st.dropped,
            (unsigned)damaged, (unsigned)st.packets, (unsigned)st.failed_packets, (unsigned)st.bad_headers,
            (unsigned)st.errors, (int)st.last_error);
    }
    free(pixels);
    return step;
}

int main(void)
{
    s32 patched = CAM_PatchIOS(); /* before anything starts USB */
    bool quit = false;

    VIDEO_Init();
    INPUT_Init();
    video = VIDEO_GetPreferredMode(NULL);
    xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(video));
    console_init(xfb, 20, 20, video->fbWidth - 20, video->xfbHeight - 20, video->fbWidth * VI_DISPLAY_PIX_SZ);
    VIDEO_Configure(video);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(false);
    VIDEO_Flush();
    VIDEO_WaitVSync();

    if (fatInitDefault()) {
        mkdir("sd:/camera", 0777);
        logfile = fopen("sd:/camera/log.txt", "a");
    }
    clear_screen();
    say("\nCamera test, IOS%d, large camera patch: %d\n", (int)IOS_GetVersion(), (int)patched);
    CAM_SetLog(say);

    while (!quit) {
        cam_info info;
        cam_mode want = {CAM_FMT_ANY, 640, 480, 30};
        int i, step, at = -1;

        INPUT_Update();
        if (INPUT_ButtonsDown() & WPAD_BUTTON_HOME) break;
        if (CAM_Open(&info) != CAM_OK) {
            CAM_SetLog(NULL); /* one failed scan in the log is enough */
            printf("\x1b[6;2HPlug in a USB camera.  HOME quits.");
            VIDEO_WaitVSync();
            continue;
        }
        CAM_SetLog(say);
        say("%s (%04x:%04x), UVC %x, %s\n", info.name, info.vid, info.pid, info.uvc_version,
            info.bulk ? "bulk" : "isochronous");
        for (i = 0; i < CAM_ModeCount(); i++) {
            cam_mode m;

            CAM_ModeGet(i, &m);
            say("  mode %d: format %u %ux%u %u fps\n", i, m.format, m.width, m.height, m.fps);
        }
        while (!quit && CAM_Connected()) {
            step = view(&want, &quit);
            if (!step) break;
            at = (at + step + CAM_ModeCount()) % CAM_ModeCount();
            if (at < 0) at = CAM_ModeCount() - 1;
            CAM_ModeGet(at, &want);
        }
        CAM_Close();
        clear_screen();
    }

    CAM_Close();
    INPUT_Shutdown();
    CAM_UnpatchIOS(); /* IOS must not keep using our memory */
    if (logfile) fclose(logfile);
    return 0;
}
