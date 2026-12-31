/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wiiuse knows nothing of these accessories.  Apps link with
 * -Wl,--wrap=classic_ctrl_handshake,--wrap=parse_event and, with
 * HAVE_EXTENSIONS, --wrap=guitar_hero_3_handshake. */
#if defined(HAVE_TABLET) || defined(HAVE_EXTENSIONS)

#define WIIUSE_INTERNAL_H_INCLUDED /* wiimote_t's fields writable */
#include <gccore.h>
#include <ogc/libversion.h>
#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>

#include "libinput_wiiuse_wrap.h"

#if _V_MAJOR_ != 3 || _V_MINOR_ != 1
#warning "the wiiuse wrappers were written against libogc 3.1; check them against this version"
#endif

/* Not weak: a weak reference does not pull wiiuse's io.o and events.o out
 * of the archive.  Without the wrappers the link fails on these names. */
int __real_classic_ctrl_handshake(struct wiimote_t *wm, struct classic_ctrl_t *cc, ubyte *data, uword len);
void __real_parse_event(struct wiimote_t *wm);
void wiiuse_send_next_command(struct wiimote_t *wm); /* wiiuse's, not in its public header */

void inpw_wiiuse_wrap_link(void) {}

static u32 now_ms(void)
{
    return (u32)ticks_to_millisecs(gettime());
}

static bool ours(struct wiimote_t *wm, const ubyte *data, uword len)
{
#ifdef HAVE_TABLET
    if (inpw_udraw_handshake(wm, data, len)) return true;
#endif
#ifdef HAVE_EXTENSIONS
    if (inpw_ext_handshake(wm, data, len)) return true;
#endif
    return false;
}

int __wrap_classic_ctrl_handshake(struct wiimote_t *wm, struct classic_ctrl_t *cc, ubyte *data, uword len)
{
    if (ours(wm, data, len)) return 1;
    return __real_classic_ctrl_handshake(wm, cc, data, len);
}

#ifdef HAVE_EXTENSIONS
/* Drums and turntables end in a guitar's identifier, and wiiuse would read
 * them as one. */
int __real_guitar_hero_3_handshake(struct wiimote_t *wm, struct guitar_hero_3_t *gh3, ubyte *data, uword len);

int __wrap_guitar_hero_3_handshake(struct wiimote_t *wm, struct guitar_hero_3_t *gh3, ubyte *data, uword len)
{
    if (ours(wm, data, len)) return 1;
    return __real_guitar_hero_3_handshake(wm, gh3, data, len);
}
#endif

/* libogc's Bluetooth stack drops an output report, while saying it went,
 * when the controller has no buffer free and one report is already waiting
 * (lp_acl_write).  wiiuse sends one command at a time and waits for its
 * answer with no timeout, so a dropped one stops every command after it:
 * an extension's handshake then never ends, and a uDraw (or a Nunchuk) is
 * never seen.  A command that has had no answer for this long goes again. */
#define RESEND_MS 300
#define WIIMOTES  6

static struct {
    const struct cmd_blk_t *cmd;
    u32 since;
} sent[WIIMOTES];

static void resend_stalled(struct wiimote_t *wm)
{
    struct cmd_blk_t *cmd = wm->cmd_head;
    int i = wm->unid;

    if (i < 0 || i >= WIIMOTES) return;
    if (!cmd || cmd->state != CMD_SENT) {
        sent[i].cmd = NULL;
        return;
    }
    if (cmd != sent[i].cmd) {
        sent[i].cmd = cmd;
        sent[i].since = now_ms();
    } else if (now_ms() - sent[i].since > RESEND_MS) {
        cmd->state = CMD_READY;
        sent[i].since = now_ms();
        wiiuse_send_next_command(wm);
    }
}

int inpw_ext_offset(u8 report, int *len)
{
    switch (report) {
    case 0x32: /* buttons, extension */
        *len = 8;
        return 3;
    case 0x34:
        *len = 19;
        return 3;
    case 0x35: /* buttons, accelerometer, extension */
        *len = 16;
        return 6;
    case 0x36: /* buttons, IR, extension */
        *len = 9;
        return 13;
    case 0x37: /* buttons, accelerometer, IR, extension */
        *len = 6;
        return 16;
    }
    *len = 0;
    return -1;
}

void __wrap_parse_event(struct wiimote_t *wm)
{
    __real_parse_event(wm);
#ifdef HAVE_TABLET
    inpw_udraw_report(wm);
#endif
#ifdef HAVE_EXTENSIONS
    inpw_ext_report(wm);
#endif
    resend_stalled(wm);
}
#endif
