/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The linker wrappers into wiiuse shared by the uDraw and the other
 * accessories (libinput_wiiuse_wrap.c). */
#ifndef LIBINPUT_WIIUSE_WRAP_H
#define LIBINPUT_WIIUSE_WRAP_H

#include <gccore.h>
#include <stdbool.h>

struct wiimote_t;

/* Referencing this links the wrappers in. */
void inpw_wiiuse_wrap_link(void);
/* Where a report's extension bytes start, counting the report ID; -1 for a
 * report without any.  `len` gets how many there are. */
int inpw_ext_offset(u8 report, int *len);

/* Each handshake is true when the accessory is its own; `data` is the 224
 * bytes wiiuse read from 0xa40020.  The reports come from interrupt context,
 * after wiiuse has seen them. */
bool inpw_udraw_handshake(struct wiimote_t *wm, const ubyte *data, uword len);
void inpw_udraw_report(struct wiimote_t *wm);
bool inpw_ext_handshake(struct wiimote_t *wm, const ubyte *data, uword len);
void inpw_ext_report(struct wiimote_t *wm);

#endif
