/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Skylanders portal and the Disney Infinity base (input_toys.h). */
#ifdef HAVE_TOYS
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <string.h>

#include "libinput_internal.h"
#include "libinput_toys_proto.h"
#include "libinput_usblink.h"

#define BASE_ASK_MS 500

static int (*log_print)(const char *fmt, ...);
static usblink portal, base;
static bool enabled;

static struct {
    int setup; /* 0 reset, 1 switch on, 2 running */
    bool reporting, color_dirty, want_block, have_block;
    u16 slots;
    u8 color[3], ask[2], data[16];
    int slot, block;
} p;

static struct {
    bool active, reporting, ask_now;
    u8 sequence, asked;
    u32 asked_at;
    int count;
    input_base_figure figures[INPUT_BASE_FIGURES];
    u8 color[3][3];
    bool color_dirty[3];
} b;

static u32 now_ms(void)
{
    return ticks_to_millisecs(gettime());
}

static bool portal_send(char letter, const u8 *args, size_t count)
{
    u8 out[TOY_PACKET];

    portal_command(out, letter, args, count);
    /* the portal takes its commands as SET_REPORT */
    portal.ep.ep_out = 0;
    return usblink_write(&portal, 2, out, sizeof(out));
}

static void portal_update(void)
{
    static const u8 on = 1;

    if (!usblink_poll(&portal)) {
        p.reporting = false;
        return;
    }
    if (portal.fresh) {
        p.setup = 0;
        p.slots = 0;
    }
    int got = usblink_read(&portal);
    if (got) {
        if (portal_status(portal.in_buf, (size_t)got, &p.slots)) p.reporting = true;
        if (portal_block(portal.in_buf, (size_t)got, &p.slot, &p.block, p.data)) p.have_block = true;
    }
    if (!usblink_idle(&portal)) return;
    if (p.setup == 0) {
        if (portal_send('R', NULL, 0)) p.setup = 1;
    } else if (p.setup == 1) {
        if (portal_send('A', &on, 1)) p.setup = 2;
    } else if (p.color_dirty) {
        if (portal_send('C', p.color, 3)) p.color_dirty = false;
    } else if (p.want_block) {
        if (portal_send('Q', p.ask, 2)) p.want_block = false;
    }
}

static bool base_send(u8 command, const u8 *data, size_t count)
{
    u8 out[TOY_PACKET];

    base_command(out, command, b.sequence, data, count);
    if (!usblink_write(&base, 2, out, sizeof(out))) return false;
    b.sequence++;
    return true;
}

static void base_update(void)
{
    /* The base answers nothing until it has been sent this text.  Dolphin's
     * base ignores it, so this is the one part not taken from there. */
    static const u8 hello[] = "(c) Disney 2013";

    if (!usblink_poll(&base)) {
        b.reporting = false;
        return;
    }
    if (base.fresh) {
        b.active = false;
        b.count = 0;
        b.sequence = 0;
    }
    int got = usblink_read(&base);
    if (got) {
        input_base_figure figures[INPUT_BASE_FIGURES];
        int n = base_figures(base.in_buf, (size_t)got, b.asked, figures);
        if (n >= 0) {
            memcpy(b.figures, figures, sizeof(figures));
            b.count = n;
            b.reporting = true;
        }
        if (base_changed(base.in_buf, (size_t)got)) b.ask_now = true;
    }
    if (!usblink_idle(&base)) return;
    if (!b.active) {
        if (base_send(0x80, hello, sizeof(hello) - 1)) {
            b.active = true;
            b.ask_now = true;
        }
        return;
    }
    for (int i = 0; i < 3; i++)
        if (b.color_dirty[i]) {
            u8 data[4] = {(u8)(i + 1), b.color[i][0], b.color[i][1], b.color[i][2]};
            if (base_send(0x90, data, sizeof(data))) b.color_dirty[i] = false;
            return;
        }
    if (b.ask_now || now_ms() - b.asked_at >= BASE_ASK_MS) {
        u8 sequence = b.sequence;
        if (base_send(0xA1, NULL, 0)) {
            b.asked = sequence;
            b.asked_at = now_ms();
            b.ask_now = false;
        }
    }
}

void inpw_toys_init(bool on)
{
    enabled = on;
    memset(&p, 0, sizeof(p));
    memset(&b, 0, sizeof(b));
    if (!on) return;
    usblink_init(&portal, 0x1430, 0x0150, "Skylanders portal");
    usblink_init(&base, 0x0E6F, 0x0129, "Infinity base");
}

void inpw_toys_update(void)
{
    if (!enabled) return;
    portal.log = base.log = log_print;
    portal_update();
    base_update();
}

void inpw_toys_shutdown(void)
{
    if (!enabled) return;
    usblink_close(&portal);
    usblink_close(&base);
    enabled = p.reporting = b.reporting = false;
}

bool INPUT_PortalConnected(void)
{
    return p.reporting;
}

uint16_t INPUT_PortalFigures(void)
{
    return p.reporting ? p.slots : 0;
}

void INPUT_PortalColor(uint8_t r, uint8_t g, uint8_t blue)
{
    p.color[0] = r;
    p.color[1] = g;
    p.color[2] = blue;
    p.color_dirty = true;
}

bool INPUT_PortalReadBlock(int slot, int block)
{
    if (!p.reporting || p.want_block || slot < 0 || slot > 15 || block < 0 || block > 63) return false;
    p.ask[0] = (u8)(0x10 | slot);
    p.ask[1] = (u8)block;
    p.want_block = true;
    return true;
}

bool INPUT_PortalBlock(int *slot, int *block, uint8_t data[16])
{
    if (!p.have_block) return false;
    p.have_block = false;
    if (slot) *slot = p.slot;
    if (block) *block = p.block;
    if (data) memcpy(data, p.data, 16);
    return true;
}

bool INPUT_BaseConnected(void)
{
    return b.reporting;
}

int INPUT_BaseFigures(input_base_figure *out, int max)
{
    if (!b.reporting) return 0;
    for (int i = 0; out && i < b.count && i < max; i++)
        out[i] = b.figures[i];
    return b.count;
}

void INPUT_BaseColor(int position, uint8_t r, uint8_t g, uint8_t blue)
{
    if (position < 1 || position > 3) return;
    b.color[position - 1][0] = r;
    b.color[position - 1][1] = g;
    b.color[position - 1][2] = blue;
    b.color_dirty[position - 1] = true;
}

void INPUT_ToysSetLog(int (*print)(const char *fmt, ...))
{
    log_print = print;
}
#endif
