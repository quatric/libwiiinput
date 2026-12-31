/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Wii Remote accessories beyond libogc's (input_ext.h).  The reports are
 * caught by libinput_wiiuse_wrap.c; the decoding is in libinput_ext_proto.c. */
#ifdef HAVE_EXTENSIONS
#include <string.h>

#define WIIUSE_INTERNAL_H_INCLUDED
#include <gccore.h>
#include <ogc/machine/processor.h>
#include <wiiuse/wpad.h>

#include "libinput_ext_proto.h"
#include "libinput_internal.h"
#include "libinput_wiiuse_wrap.h"

/* Not one of wiiuse's EXP_* values (0x40 is the uDraw's). */
#define EXP_OTHER 0x41
#define CHANNELS  4
#define BYTES     8

/* Written in interrupt context, read with interrupts off. */
static struct {
    volatile input_ext_type type;
    u8 exp_type; /* what wiiuse's exp.type stays while it is there */
    u8 data[BYTES];
    u8 length;
} ext[CHANNELS];

static bool long_reports[CHANNELS]; /* set for a Shinkansen controller */
static bool pointer;

bool inpw_ext_handshake(struct wiimote_t *wm, const ubyte *data, uword len)
{
    int chan = wm->unid;
    input_ext_type type;

    if (chan < 0 || chan >= CHANNELS || !data || len < 224) return false;
    /* the identifier is the last six of the 224 bytes */
    type = ext_identify(data + 218);
    ext[chan].type = type;
    ext[chan].length = 0;
    if (type == INPUT_EXT_NONE) return false;
    /* wiiuse reads a guitar itself: only its bytes are taken as well */
    ext[chan].exp_type = type == INPUT_EXT_GUITAR ? EXP_GUITAR_HERO_3 : EXP_OTHER;
    if (type == INPUT_EXT_GUITAR) return false;
    wm->exp.type = EXP_OTHER;
    return true;
}

void inpw_ext_report(struct wiimote_t *wm)
{
    int chan = wm->unid, count, off;

    if (chan < 0 || chan >= CHANNELS || ext[chan].type == INPUT_EXT_NONE) return;
    if (wm->exp.type != ext[chan].exp_type) { /* unplugged, or still in its handshake */
        ext[chan].length = 0;
        return;
    }
    /* Without the pointer the remote reports only on a change, so the last
     * report stands until another one or the unplugging. */
    off = inpw_ext_offset(wm->event_buf[0], &count);
    if (off < 0) return;
    if (count > BYTES) count = BYTES;
    memcpy(ext[chan].data, wm->event_buf + off, (size_t)count);
    ext[chan].length = (u8)count;
}

void inpw_ext_init(bool with_pointer)
{
    pointer = with_pointer;
    memset(long_reports, 0, sizeof(long_reports)); /* the format was just set afresh */
    inpw_wiiuse_wrap_link();
}

/* A Shinkansen controller's buttons are past the six bytes of the report
 * that carries the pointer. */
void inpw_ext_update(void)
{
    for (int chan = 0; chan < CHANNELS; chan++) {
        bool want = ext[chan].type == INPUT_EXT_SHINKANSEN && ext[chan].length;

        if (!pointer || want == long_reports[chan]) continue;
        WPAD_SetDataFormat(chan, want ? WPAD_FMT_BTNS_ACC : WPAD_FMT_BTNS_ACC_IR);
        long_reports[chan] = want;
    }
}

bool INPUT_ExtensionState(int chan, input_extension *out)
{
    u8 data[BYTES], length;
    input_ext_type type;
    u32 level;

    if (chan < 0 || chan >= CHANNELS) return false;
    _CPU_ISR_Disable(level);
    type = ext[chan].type;
    length = ext[chan].length;
    memcpy(data, ext[chan].data, BYTES);
    _CPU_ISR_Restore(level);
    if (type == INPUT_EXT_NONE || !length) return false;
    /* a Wii Remote that has gone sends nothing more to say so */
    if (WPAD_Probe(chan, NULL) != WPAD_ERR_NONE) return false;
    if (out) ext_decode(type, data, length, out);
    return true;
}
#endif
