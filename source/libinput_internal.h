#ifndef LIBINPUT_INTERNAL_H
#define LIBINPUT_INTERNAL_H

#include "input_wii.h"

extern int inpw_screen_w, inpw_screen_h;

void inpw_set_source(const char *name);

s32 inpw_pads_init(u32 flags);
void inpw_pads_shutdown(void);
void inpw_pads_update(void);
void inpw_pads_set_screen(int w, int h);

void inpw_gckeyboard_update(void);

s32 inpw_keyboard_init(void);
void inpw_keyboard_shutdown(void);
void inpw_keyboard_update(void);

s32 inpw_mouse_init(void);
void inpw_mouse_shutdown(void);
void inpw_mouse_update(void);
void inpw_mouse_set_bounds(int w, int h);
void inpw_cursor_update(void);

#ifdef HAVE_WPADQUEUE
void inpw_wpadqueue_link(void);
#endif

#ifdef HAVE_GCADAPTER
void inpw_gcadapter_init(bool enabled);
void inpw_gcadapter_shutdown(void);
void inpw_gcadapter_update(void);
#endif

#ifdef HAVE_HIDPADS
void inpw_hidpads_init(bool enabled);
void inpw_hidpads_shutdown(void);
/* a pad with a layout, which the tablet scan leaves unopened */
bool inpw_hidpads_claims(u16 vid, u16 pid);
#endif

#ifdef HAVE_WHEEL
void inpw_wheel_init(bool enabled);
void inpw_wheel_shutdown(void);
void inpw_wheel_update(void);
#endif

#ifdef HAVE_TOYS
void inpw_toys_init(bool enabled);
void inpw_toys_shutdown(void);
void inpw_toys_update(void);
#endif

#ifdef HAVE_EXTENSIONS
void inpw_ext_init(bool with_pointer);
void inpw_ext_update(void);
#endif

#ifdef HAVE_TABLET
#include "input_tablet.h"
/* the uDraw, for the TB_* calls in libinput_tablet.c */
bool inpw_udraw_pop(tb_sample *out);
bool inpw_udraw_state(tb_sample *out);
bool inpw_udraw_info(tb_info *info);
void inpw_udraw_extent(s32 *w, s32 *h);
#endif

#endif
