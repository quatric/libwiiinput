/* Shows what the Logitech Speed Force Wireless wheel sends, to check the
 * driver on real hardware.  A/B on a Wii Remote push the wheel one way or the
 * other, 1 switches the centring spring, HOME quits.  A log is kept in
 * sd:/wheeltest.txt. */
#include <fat.h>
#include <gccore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include <wiiuse/wpad.h>

#include "input_wii.h"

static FILE *logfile;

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
    }
    return 0;
}

int main(void)
{
    VIDEO_Init();
    GXRModeObj *mode = VIDEO_GetPreferredMode(NULL);
    void *fb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));
    console_init(fb, 20, 20, mode->fbWidth, mode->xfbHeight, mode->fbWidth * VI_DISPLAY_PIX_SZ);
    VIDEO_Configure(mode);
    VIDEO_SetNextFramebuffer(fb);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();

    if (fatInitDefault()) logfile = fopen("sd:/wheeltest.txt", "w");
    printf("\x1b[2;0H");
    INPUT_WheelSetLog(say);
    if (INPUT_Init() < 0) say("INPUT_Init failed\n");
    say("Plug in the wheel's receiver and switch the wheel on. HOME quits.\n");

    input_wheel last = {0};
    u16 spring = 0;
    while (SYS_MainLoop()) {
        INPUT_Update();
        u32 down = WPAD_ButtonsDown(0), held = WPAD_ButtonsHeld(0);
        if (down & WPAD_BUTTON_HOME) break;
        INPUT_WheelForce(held & WPAD_BUTTON_A ? 64 : held & WPAD_BUTTON_B ? -64 : 0);
        if (down & WPAD_BUTTON_A) say("force +64\n");
        if (down & WPAD_BUTTON_B) say("force -64\n");
        if (down & WPAD_BUTTON_1) {
            spring = spring ? 0 : 0x8000;
            INPUT_WheelAutocenter(spring);
            say("spring %s\n", spring ? "on" : "off");
        }

        input_wheel w;
        if (INPUT_WheelState(&w)) {
            printf("\rsteering %4d  accel %3u  brake %3u  buttons %03x  flags %x ", w.steering, w.accelerator, w.brake,
                   w.buttons, w.flags);
            /* the log gets a line per button change */
            if (w.buttons != last.buttons || w.flags != last.flags) {
                if (logfile)
                    fprintf(logfile, "buttons %03x flags %x steering %d accel %u brake %u\n", w.buttons, w.flags,
                            w.steering, w.accelerator, w.brake);
                last = w;
            }
        }
        VIDEO_WaitVSync();
    }

    INPUT_Shutdown();
    if (logfile) fclose(logfile);
    return 0;
}
