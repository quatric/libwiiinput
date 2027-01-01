/* SPDX-License-Identifier: GPL-3.0-or-later */
/* IOS58 drops any USB device whose configuration descriptor is over 2,048
 * bytes.  This gives it a 4,096 byte buffer of ours and raises the limit, in
 * memory only.  Found and written by cmyksoda for WiiCam:
 * https://github.com/cmyksoda/WiiCam/issues/1
 * Copyright (c) 2026 cmyksoda */

#ifdef HAVE_CAMERA

#include <string.h>

#include <gccore.h>
#include <ogc/cache.h>
#include <ogc/ios.h>
#include <ogc/machine/processor.h>

#include "input_camera.h"

#define AHBPROT      0x0D800064
#define MEM2_PROT    0x0D8B420A

/* Module 13 (/dev/usb/usb) as IOS58 v6176 loads it, physical 0x13650000. */
#define CORE(off)    (0x93650000u + (off))

#define LIMIT_AT     CORE(0x0BD0)
#define LIMIT_OLD    0xE35E0B02u /* cmp lr, #0x800 */
#define LIMIT_NEW    0xE35E0A01u /* cmp lr, #0x1000 */
#define CLEAR_AT     CORE(0x0DB8)
#define CLEAR_OLD    0xE3A02B02u /* mov r2, #0x800 */
#define CLEAR_NEW    0xE3A02A01u /* mov r2, #0x1000 */
#define BUFFER_OLD   0x13654500u /* IOS's own 2,048 bytes */

#define PPC_RAM_TOP  0x13600000u /* what is above belongs to IOS */
#define BUFFER_BYTES 4096u

static const u32 pointers[4] = {CORE(0x0B30), CORE(0x0C28), CORE(0x0D80), CORE(0x0F90)};
static bool patched;

static bool have_access(void)
{
    return read32(AHBPROT) == 0xFFFFFFFF;
}

static void flush_core(void)
{
    u32 a;

    for (a = CORE(0x0B00); a < CORE(0x1000); a += 32) {
        DCFlushRange((void *)a, 32);
        ICInvalidateRange((void *)a, 32);
    }
}

/* Kept for good once taken. */
static u8 *take_buffer(void)
{
    static u8 *buffer;
    u32 lo, hi, base, level;

    if (buffer) return buffer;
    _CPU_ISR_Disable(level);
    lo = (u32)SYS_GetArena2Lo();
    hi = (u32)SYS_GetArena2Hi();
    base = (hi - BUFFER_BYTES) & ~31u;
    if (base >= lo && base < hi) {
        buffer = (u8 *)base;
        SYS_SetArena2Hi(buffer);
    }
    _CPU_ISR_Restore(level);
    return buffer;
}

int32_t CAM_PatchIOS(void)
{
    u32 limit, clear, physical;
    u16 protection;
    u8 *buffer;
    bool known;
    int i;

    if (patched) return CAM_OK;
    if (IOS_GetVersion() != 58 || !have_access()) return CAM_ENOTSUP;
    buffer = take_buffer();
    if (!buffer) return CAM_ENOMEM;
    physical = MEM_VIRTUAL_TO_PHYSICAL(buffer);
    memset(buffer, 0, BUFFER_BYTES);
    DCFlushRange(buffer, BUFFER_BYTES);

    /* IOS's memory reads as all ones until its protection is lifted, so the
     * check comes after that. */
    protection = read16(MEM2_PROT);
    write16(MEM2_PROT, 2);

    /* As IOS loaded it, or as an app that did not clean up left it. */
    limit = read32(LIMIT_AT);
    clear = read32(CLEAR_AT);
    known = (limit == LIMIT_OLD || limit == LIMIT_NEW) && (clear == CLEAR_OLD || clear == CLEAR_NEW);
    for (i = 0; i < 4 && known; i++) {
        u32 p = read32(pointers[i]);

        if (p != BUFFER_OLD && p >= PPC_RAM_TOP) known = false;
    }
    if (known) {
        /* the larger buffer before the larger limit */
        for (i = 0; i < 4; i++)
            write32(pointers[i], physical);
        write32(CLEAR_AT, CLEAR_NEW);
        write32(LIMIT_AT, LIMIT_NEW);
        flush_core();
        patched = true;
    }
    write16(MEM2_PROT, protection);
    return known ? CAM_OK : CAM_ENOTSUP;
}

void CAM_UnpatchIOS(void)
{
    u16 protection;
    int i;

    if (!patched || !have_access()) return;
    protection = read16(MEM2_PROT);
    write16(MEM2_PROT, 2);
    write32(LIMIT_AT, LIMIT_OLD);
    write32(CLEAR_AT, CLEAR_OLD);
    for (i = 0; i < 4; i++)
        write32(pointers[i], BUFFER_OLD);
    flush_core();
    write16(MEM2_PROT, protection);
    patched = false;
}

#endif /* HAVE_CAMERA */
