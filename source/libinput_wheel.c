/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Driver for the Logitech Speed Force Wireless wheel's USB receiver.  The bytes are in libinput_wheel_proto.c. */
#ifdef HAVE_WHEEL
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <string.h>
#include <unistd.h>

#include "libinput_internal.h"
#include "libinput_usblink.h"

#define OUTPUT_WAIT 1000 /* polls of 100us for the last commands at shutdown */

typedef enum { LINK_INIT, LINK_WAIT, LINK_ADDRESS, RUN } step_t;

static usblink usb;
static int (*log_print)(const char *fmt, ...);
#define LOG(...)                                                                                                       \
    do {                                                                                                               \
        if (log_print) log_print(__VA_ARGS__);                                                                         \
    } while (0)

static step_t step;
static bool enabled;
static u32 waited_at;

static wheel_report state;
static bool reporting;

/* What the app asked for, and what still has to be sent. */
static int force;
static bool force_dirty;
static u16 spring;
static u8 spring_cmd[2][WHEEL_OUTPUT_BYTES];
static int spring_count, spring_next;

static u32 now_ms(void)
{
    return ticks_to_millisecs(gettime());
}

/* The next force feedback report waiting, if any. */
static void send_forces(void)
{
    u8 report[WHEEL_OUTPUT_BYTES];

    if (force_dirty) {
        wheel_ff_constant(report, force);
        if (usblink_write(&usb, 2, report, sizeof(report))) force_dirty = false;
    } else if (spring_next < spring_count) {
        if (usblink_write(&usb, 2, spring_cmd[spring_next], WHEEL_OUTPUT_BYTES)) spring_next++;
    }
}

void inpw_wheel_init(bool on)
{
    enabled = on;
    if (on) usblink_init(&usb, WHEEL_VID, WHEEL_PID, "Wii wheel");
}

/* The receiver is linked to the wheel by two feature reports, then read. */
void inpw_wheel_update(void)
{
    u8 cmd[WHEEL_FEATURE_BYTES];

    if (!enabled) return;
    usb.log = log_print;
    if (!usblink_poll(&usb)) {
        reporting = false;
        return;
    }
    if (usb.fresh) {
        step = LINK_INIT;
        reporting = false;
    }
    switch (step) {
    case LINK_INIT:
        wheel_cmd_init(cmd);
        if (usblink_write(&usb, 3, cmd, sizeof(cmd))) {
            step = LINK_WAIT;
            waited_at = now_ms();
        }
        break;
    case LINK_WAIT: {
        if (!usblink_idle(&usb)) {
            waited_at = now_ms(); /* the wait starts when the first has gone */
            return;
        }
        if (now_ms() - waited_at < WHEEL_LINK_WAIT_MS) return;
        u64 t = gettime(); /* any address will do */
        wheel_cmd_address(cmd, (u8)t, (u8)(t >> 8));
        if (usblink_write(&usb, 3, cmd, sizeof(cmd))) step = LINK_ADDRESS;
        break;
    }
    case LINK_ADDRESS:
        if (!usblink_idle(&usb)) return;
        LOG("Wii wheel: set up\n");
        step = RUN;
        /* what was asked for before it was there */
        force_dirty = force != 0;
        spring_next = 0;
        break;
    case RUN: {
        int got = usblink_read(&usb);
        if (got && wheel_decode(usb.in_buf, (size_t)got, &state)) reporting = true;
        if (usblink_idle(&usb)) send_forces();
        break;
    }
    }
}

/* A wheel left pushing would go on after the app is gone: stop it first. */
void inpw_wheel_shutdown(void)
{
    if (enabled && step == RUN && (force || spring)) {
        force = 0;
        force_dirty = true;
        spring = 0;
        spring_count = wheel_ff_autocenter(spring_cmd, 0);
        spring_next = 0;
        for (int i = 0; i < OUTPUT_WAIT; i++) {
            if (usblink_idle(&usb)) {
                if (!force_dirty && spring_next >= spring_count) break;
                send_forces();
            }
            usleep(100);
        }
    }
    if (enabled) usblink_close(&usb);
    force = 0;
    force_dirty = false;
    spring = 0;
    spring_count = spring_next = 0;
    step = LINK_INIT;
    enabled = reporting = false;
}

bool INPUT_WheelConnected(void)
{
    return reporting;
}

bool INPUT_WheelState(input_wheel *w)
{
    if (!reporting) return false;
    if (w) {
        w->steering = (s16)(state.position - 512);
        w->accelerator = state.accelerator;
        w->brake = state.brake;
        w->buttons = state.buttons;
        w->flags = state.flags;
    }
    return true;
}

void INPUT_WheelForce(int strength)
{
    if (strength > 127) strength = 127;
    if (strength < -127) strength = -127;
    if (strength == force) return;
    force = strength;
    force_dirty = true;
}

void INPUT_WheelAutocenter(u16 strength)
{
    spring = strength;
    spring_count = wheel_ff_autocenter(spring_cmd, strength);
    spring_next = 0;
}

void INPUT_WheelSetLog(int (*print)(const char *fmt, ...))
{
    log_print = print;
}
#endif
