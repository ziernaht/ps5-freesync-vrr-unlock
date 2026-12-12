/* state.h - a sanity check on one line of STATE (vrr.c: state_load), which says where to write in SceSysAvControl and
 * what. It catches a damaged file, not one edited on purpose. Pure logic: the host test (tests/synthfind.c) runs it on
 * good and damaged patches. */
#ifndef VRR_STATE_H
#define VRR_STATE_H
#include <string.h>
#include "profiles.h"

/* the current value follows the stored one in the same table (find.c): 96 to 232 bytes on the tested firmware */
#define STATE_GAP_MAX 0x10000

/* 1 = this looks like a patch the finders made for `key` */
static inline int state_sane(const vr_patch *p, uint32_t key)
{
    const int n = p->patch_len;
    if (p->key != key || p->value != 2 || n < 7 || n > VR_MAX_PATCH)
        return 0;
    if (p->current <= p->stored || p->current - p->stored > STATE_GAP_MAX)
        return 0;
    /* patched: mov eax,value; jmp (rel32 when it fits, else rel8); nops */
    if (p->patched[0] != 0xb8 || memcmp(p->patched + 1, &p->value, 4) || p->patched[5] != (n >= 10 ? 0xe9 : 0xeb))
        return 0;
    for (int i = n >= 10 ? 10 : 7; i < n; i++)
        if (p->patched[i] != 0x90)
            return 0;
    /* orig: holds the read that is replaced, mov edi,key */
    for (int i = 0; i + 5 <= n; i++)
        if (p->orig[i] == 0xbf && !memcmp(p->orig + i + 1, &p->key, 4))
            return 1;
    return 0;
}

#endif
