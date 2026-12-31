/* Shows what the other Wii Remote accessories send, to check the drivers on
 * real hardware.  HOME on a Wii Remote quits.  A line per change goes to
 * sd:/accessories.txt. */
#include <fat.h>
#include <gccore.h>
#include <stdio.h>
#include <string.h>

#include <wiiuse/wpad.h>

#include "input_wii.h"

static const char *names[] = {"none", "Drawsome", "guitar", "drums", "turntable", "Taiko drum", "Shinkansen"};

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

    FILE *log = fatInitDefault() ? fopen("sd:/accessories.txt", "w") : NULL;
    if (INPUT_Init() < 0) printf("INPUT_Init failed\n");

    input_extension last[4];
    memset(last, 0, sizeof(last));
    while (SYS_MainLoop()) {
        INPUT_Update();
        if (WPAD_ButtonsDown(0) & WPAD_BUTTON_HOME) break;
        printf("\x1b[2;0HPlug an accessory into a Wii Remote. HOME quits.\n\n");
        for (int chan = 0; chan < 4; chan++) {
            input_extension e;
            memset(&e, 0, sizeof(e));
            INPUT_ExtensionState(chan, &e);
            char line[200];
            snprintf(line, sizeof(line),
                     "%d %s btn %03x stick %d,%d pen %u,%u %u %d wh %u bar %u hit %03x %u tbl %d,%d fade %u dial %u "
                     "train %02x,%02x",
                     chan + 1, names[e.type], e.buttons, e.stick_x, e.stick_y, e.pen_x, e.pen_y, e.pressure, e.pen_down,
                     e.whammy, e.touch_bar, e.hit_pad, e.hit_velocity, e.left_table, e.right_table, e.crossfade,
                     e.effect_dial, e.brake, e.power);
            printf("%-78s\n\n", line);
            if (log && memcmp(&e, &last[chan], sizeof(e))) {
                fprintf(log, "%s\n", line);
                last[chan] = e;
            }
        }
        VIDEO_WaitVSync();
    }

    INPUT_Shutdown();
    if (log) fclose(log);
    return 0;
}
