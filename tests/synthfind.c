/* Host test for src/find on a small hand-made process image (no console memory needed): code that follows the
 * patterns find.c documents, and a live settings table reached through a data pointer. Checks every result of the
 * finders, that they refuse a "current value" field that cannot be one, and which state-file patches src/state.h
 * believes.
 *   synthfind   (exit status 0 when everything is as expected) */
#include "../src/find/find.h"
#include "../src/state.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define CODE 0x400000u
#define DATA 0x500000u
#define TABLE (DATA + 0x100)
#define N 10       /* table entries */
#define IDX_VRR 7  /* entry of v_vrr */
#define IDX_MT 8   /* entry of v_vrr_monitor_type */
#define FIELD_AT 0x19 /* offset in CODE of the disp32 of "cmp [rbx+0xb0],eax" (v_vrr's field) */

/* as --64, intel syntax:
 * 00 load:   lea rdi,[rbp-0x200]; mov edx,0xa0; call stub
 *            mov eax,[rbp-0x18c]; cmp [rbx+0xb0],eax       (-0x200 + 7 * 0x10 + 4)
 *            mov ecx,[rbp-0x17c]; cmp [rbx+0xb4],ecx; ret  (-0x200 + 8 * 0x10 + 4)
 * 2a rd_vrr: cmp byte [rbp-0x28],0; jne d1; mov edi,0x0A720000; jmp READ; d1: ret
 * 38 rd_mt:  cmp byte [rbp-0x29],0; jne d2; mov edi,0x0A730000; jmp READ; d2: ret
 * 46 READ:   lea rsi,[rbp-0x30]; call stub; test eax,eax; jns S; xor eax,eax; jmp T
 * 57 S:      mov eax,[rbp-0x30]
 * 5a T:      mov [rbx+0x10],eax; ret
 * 5e stub:   ret */
static const uint8_t CODE_BYTES[] = {
    0x48, 0x8d, 0xbd, 0x00, 0xfe, 0xff, 0xff, 0xba, 0xa0, 0x00, 0x00, 0x00, 0xe8, 0x4d, 0x00, 0x00,
    0x00, 0x8b, 0x85, 0x74, 0xfe, 0xff, 0xff, 0x39, 0x83, 0xb0, 0x00, 0x00, 0x00, 0x8b, 0x8d, 0x84,
    0xfe, 0xff, 0xff, 0x39, 0x8b, 0xb4, 0x00, 0x00, 0x00, 0xc3, 0x80, 0x7d, 0xd8, 0x00, 0x75, 0x07,
    0xbf, 0x00, 0x00, 0x72, 0x0a, 0xeb, 0x0f, 0xc3, 0x80, 0x7d, 0xd7, 0x00, 0x75, 0x07, 0xbf, 0x00,
    0x00, 0x73, 0x0a, 0xeb, 0x01, 0xc3, 0x48, 0x8d, 0x75, 0xd0, 0xe8, 0x0f, 0x00, 0x00, 0x00, 0x85,
    0xc0, 0x79, 0x04, 0x31, 0xc0, 0xeb, 0x03, 0x8b, 0x45, 0xd0, 0x89, 0x43, 0x10, 0xc3, 0xc3,
};
static uint8_t code[0x100], data[0x1000];

static int mread(void *u, uint64_t a, void *buf, size_t n)
{
    (void)u;
    if (a >= CODE && a + n <= CODE + sizeof code)
        memcpy(buf, code + (a - CODE), n);
    else if (a >= DATA && a + n <= DATA + sizeof data)
        memcpy(buf, data + (a - DATA), n);
    else
        return -1;
    return 0;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void image(uint32_t vrr_field)
{
    memset(code, 0xcc, sizeof code);
    memcpy(code, CODE_BYTES, sizeof CODE_BYTES);
    put32(code + FIELD_AT, vrr_field);
    memset(data, 0, sizeof data);
    put32(data, TABLE); /* the data pointer that makes the table the live one */
    for (int i = 0; i < N; i++) {
        const uint32_t key = i == 0 ? VR_KEY_FIRST : i == IDX_VRR ? VR_KEY_VRR : i == IDX_MT ? VR_KEY_MONITOR_TYPE
                                                                                            : 0x0A100000u + (i << 16);
        put32(data + (TABLE - DATA) + i * 0x10, key);
        put32(data + (TABLE - DATA) + i * 0x10 + 4, 1); /* stored value */
    }
}

static int bad;
#define CHECK(what, got, want)                                                                                         \
    do {                                                                                                               \
        if ((uint64_t)(got) != (uint64_t)(want)) {                                                                     \
            printf("  FAIL %s: got %#" PRIx64 ", expected %#" PRIx64 "\n", what, (uint64_t)(got), (uint64_t)(want));   \
            bad++;                                                                                                     \
        }                                                                                                              \
    } while (0)

/* runs the finders on the image; returns vr_find_setting's result for v_vrr (and checks v_vrr_monitor_type) */
static int run(uint32_t vrr_field, vr_setting *s)
{
    image(vrr_field);
    const vr_region rg[2] = {{CODE, CODE + sizeof code, 5}, {DATA, DATA + sizeof data, 3}};
    const vr_mem mem = {mread, NULL, rg, 2};
    vr_ctx *c = vr_open(&mem, NULL);
    vr_table t;
    if (!c || vr_find_table(c, &t)) {
        printf("  FAIL: settings table\n");
        bad++;
        vr_close(c);
        return -1;
    }
    CHECK("table", t.addr, TABLE);
    CHECK("entries", t.n, N);
    vr_setting m;
    CHECK("monitor type found", vr_find_setting(c, &t, VR_KEY_MONITOR_TYPE, 2, &m), 0);
    CHECK("monitor type field", m.field, 0xb4);
    CHECK("monitor type read site", m.read_site, CODE + 0x3e);
    const int rc = vr_find_setting(c, &t, VR_KEY_VRR, 2, s);
    vr_close(c);
    return rc;
}

int main(void)
{
    vr_setting s;
    printf("synthetic image: the patterns as documented\n");
    CHECK("vrr found", run(0xb0, &s), 0);
    CHECK("idx", s.idx, IDX_VRR);
    CHECK("stored", s.stored, TABLE + IDX_VRR * 0x10 + 4);
    CHECK("field", s.field, 0xb0);
    CHECK("current", s.current, TABLE + 0xb0);
    CHECK("read site", s.read_site, CODE + 0x30);
    CHECK("read fn", s.read_fn, CODE + 0x46);
    CHECK("store", s.store, CODE + 0x5a);
    CHECK("patch at", s.patch_at, CODE + 0x2a);
    CHECK("patch len", s.patch_len, 13);
    /* mov eax,2; jmp store (rel32: 0x5a - (0x2a + 10)); nop padding */
    static const uint8_t PATCHED[13] = {0xb8, 0x02, 0x00, 0x00, 0x00, 0xe9, 0x26, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90};
    CHECK("patched bytes", memcmp(s.patched, PATCHED, sizeof PATCHED), 0);
    CHECK("original bytes", memcmp(s.orig, CODE_BYTES + 0x2a, 13), 0);

    printf("state file (src/state.h): the finders' and the profiles' patches are believed, damaged ones are not\n");
    vr_patch p = {s.key, s.value, s.patch_at, s.patch_len, {0}, {0}, s.stored, s.current};
    memcpy(p.orig, s.orig, (size_t)s.patch_len);
    memcpy(p.patched, s.patched, (size_t)s.patch_len);
    CHECK("the finders' patch", state_sane(&p, VR_KEY_VRR), 1);
    CHECK("... as the other setting", state_sane(&p, VR_KEY_MONITOR_TYPE), 0);
    vr_patch p451 = PROFILES[0].p[0]; /* rel8 jmp; the profile writes no current value, the finders' is at +0x1b0 */
    p451.current = PROFILES[0].table + 0x1b0;
    CHECK("4.51's patch", state_sane(&p451, VR_KEY_VRR), 1);
    CHECK("13.60's patch", state_sane(&PROFILES[1].p[0], VR_KEY_MONITOR_TYPE), 1);
#define DAMAGED(change, what)                                                                                          \
    do {                                                                                                               \
        vr_patch q = p;                                                                                                \
        change;                                                                                                        \
        CHECK("damaged: " what, state_sane(&q, VR_KEY_VRR), 0);                                                        \
    } while (0)
    DAMAGED(q.value = 3, "a value other than 2");
    DAMAGED(q.patch_len = 0, "no patch length");
    DAMAGED(q.patch_len = VR_MAX_PATCH + 1, "a patch longer than the arrays");
    DAMAGED(q.current = 0, "no current value");
    DAMAGED(q.current = q.stored, "current not after stored");
    DAMAGED(q.current = q.stored + STATE_GAP_MAX + 4, "current far from stored");
    DAMAGED(q.patched[0] = 0xcc, "patched bytes not mov eax");
    DAMAGED(q.patched[1] = 3, "patched bytes load another value");
    DAMAGED(q.patched[5] = 0xcc, "patched bytes without the jmp");
    DAMAGED(q.patched[12] = 0xcc, "patched padding not nops");
    DAMAGED(q.orig[6] = 0x90, "original bytes without mov edi,key");

    static const struct {
        uint32_t field;
        const char *why;
    } REFUSE[] = {
        {0x10, "inside the table"},
        {0xb2, "not aligned"},
        {0x1000, "past the table's data region"},
    };
    for (size_t i = 0; i < sizeof REFUSE / sizeof REFUSE[0]; i++) {
        printf("synthetic image: v_vrr's field %#x (%s) must be refused\n", REFUSE[i].field, REFUSE[i].why);
        CHECK("vrr refused", run(REFUSE[i].field, &s) != 0, 1);
    }
    printf(bad ? "%d FAILURE(S)\nFAIL\n" : "PASS\n", bad);
    return bad ? 1 : 0;
}
