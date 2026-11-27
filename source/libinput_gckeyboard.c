/* GameCube ASCII keyboard on a controller port. Stock libogc's PAD code skips
 * it (devkitPro/libogc#256 teaches it), so it is switched on and read here
 * over SI, with the same init command and key bytes. */
#include "libinput_internal.h"
#include <ogc/si.h>
#include <string.h>

#define KB_INIT_CMD 0x00540000u

static struct {
    bool on;
    u8   held[3], down[3], up[3];
} kb[4];

static bool has(const u8 *a, u8 k) { return a[0] == k || a[1] == k || a[2] == k; }

/* keys in `a` that `b` lacks, packed to the front */
static void diff(u8 out[3], const u8 a[3], const u8 b[3])
{
    int n = 0;
    memset(out, 0, 3);
    for (int i = 0; i < 3; i++)
        if (a[i] && !has(b, a[i]))
            out[n++] = a[i];
}

void inpw_gckeyboard_update(void)
{
    for (int c = 0; c < 4; c++) {
        memset(kb[c].down, 0, 3);
        memset(kb[c].up, 0, 3);

        if (SI_DecodeType(SI_GetType(c)) != SI_GC_KEYBOARD) {
            kb[c].on = false;
            memset(kb[c].held, 0, 3);
            continue;
        }
        if (!kb[c].on) {
            u32 scratch[2];
            SI_GetResponse(c, scratch);
            SI_SetCommand(c, KB_INIT_CMD);
            SI_EnablePolling(0x80000000u >> c);
            kb[c].on = true;
        }

        u32 buf[2];
        if (!SI_GetResponse(c, buf) || (buf[0] & 0x80000000u))
            continue;
        /* The keys sit where a pad's C-stick and left trigger are. */
        u8 keys[3] = { buf[1] >> 24, buf[1] >> 16, buf[1] >> 8 };
        /* 1 and 2 mean too many keys are down: keep the last state. */
        if (has(keys, 1) || has(keys, 2))
            continue;

        diff(kb[c].down, keys, kb[c].held);
        diff(kb[c].up, kb[c].held, keys);
        memcpy(kb[c].held, keys, 3);
    }
}

static s32 copy(int chan, u8 keys[3], const u8 *src)
{
    if (!keys)
        return 0;
    memset(keys, 0, 3);
    if (chan < 0 || chan > 3 || !kb[chan].on)
        return 0;
    int n = 0;
    for (int i = 0; i < 3; i++)
        if (src[i]) {
            keys[i] = src[i];
            n++;
        }
    return n;
}

s32 INPUT_GCKeyboardHeld(int chan, u8 keys[3]) { return copy(chan, keys, chan >= 0 && chan < 4 ? kb[chan].held : NULL); }
s32 INPUT_GCKeyboardDown(int chan, u8 keys[3]) { return copy(chan, keys, chan >= 0 && chan < 4 ? kb[chan].down : NULL); }
s32 INPUT_GCKeyboardUp(int chan, u8 keys[3])   { return copy(chan, keys, chan >= 0 && chan < 4 ? kb[chan].up : NULL); }
