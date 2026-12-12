/* see find.h. Patterns (as found on 4.51 and 13.60; registers and displacement sizes may differ):
 *  settings table   0x10-byte entries starting with key 0x0A030000, in writable memory; the live one is reached through
 *                   data pointers, the defaults copy only through RIP-relative lea in code.
 *  load function    lea rdi,[rbp-L]; mov edx,n*0x10; ... memcpy of the table into a local copy, then the registry
 *                   reads into it; afterwards for each setting: mov r32,[rbp-L+idx*0x10+4]; cmp [reg+field],r32
 *  read of a key    [cmp byte [rbp-X],0; jne default]  mov edi,key;  jmp READ
 *  READ             lea rsi,[rbp-Y]; call reg_get; test eax,eax; jns S ...   S: mov eax,[rbp-Y]  <store follows>
 *  patch            at the cmp (or the mov edi): mov eax,value; jmp <after S's load>; nop padding */
#include "find.h"
#include "lde.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define MAX_REGION_SIZE (32UL << 20)
#define MAX_L 16

typedef struct {
    uint64_t base;
    size_t size;
    uint8_t *buf;
    uint8_t *insn, *target; /* bitmaps (code regions) */
} vr_buf;

struct vr_ctx {
    vr_buf code[VR_MAX_REGIONS], data[VR_MAX_REGIONS];
    int ncode, ndata;
    vr_logf log;
};

static void nolog(const char *fmt, ...) { (void)fmt; }
#define LOG (c->log ? c->log : nolog)

static inline int bit(const uint8_t *m, size_t i) { return (m[i >> 3] >> (i & 7)) & 1; }
static inline void setbit(uint8_t *m, size_t i) { m[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static inline uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint64_t u64(const uint8_t *p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }
static inline int32_t s32(const uint8_t *p) { return (int32_t)u32(p); }

/* the code bytes at a (and how many follow it in its region), or NULL */
static const uint8_t *code_at(const vr_ctx *c, uint64_t a, size_t *avail, const vr_buf **rb)
{
    for (int i = 0; i < c->ncode; i++)
        if (a >= c->code[i].base && a < c->code[i].base + c->code[i].size) {
            *avail = c->code[i].size - (a - c->code[i].base);
            if (rb)
                *rb = &c->code[i];
            return c->code[i].buf + (a - c->code[i].base);
        }
    return NULL;
}

int vr_is_insn(const vr_ctx *c, uint64_t a)
{
    size_t n;
    const vr_buf *b;
    return code_at(c, a, &n, &b) ? bit(b->insn, a - b->base) : 0;
}
static int is_target(const vr_ctx *c, uint64_t a)
{
    size_t n;
    const vr_buf *b;
    return code_at(c, a, &n, &b) ? bit(b->target, a - b->base) : 0;
}
/* decoded instruction at a: its length, 0 if a is not an instruction start */
static int insn(const vr_ctx *c, uint64_t a, const uint8_t **p)
{
    size_t n;
    const vr_buf *b;
    const uint8_t *q = code_at(c, a, &n, &b);
    if (!q || !bit(b->insn, a - b->base))
        return 0;
    *p = q;
    return lde_len(q, n);
}

static int load(const vr_mem *m, const vr_region *r, vr_buf *b)
{
    b->base = r->s;
    b->size = (size_t)(r->e - r->s);
    b->buf = malloc(b->size);
    if (!b->buf)
        return -1;
    if (m->read(m->user, r->s, b->buf, b->size)) {
        free(b->buf);
        b->buf = NULL;
        return -1;
    }
    return 0;
}

vr_ctx *vr_open(const vr_mem *m, vr_logf log)
{
    vr_ctx *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->log = log;
    for (int i = 0; i < m->nr; i++) {
        const vr_region *r = &m->rg[i];
        if (r->e <= r->s || r->e - r->s > MAX_REGION_SIZE)
            continue;
        if ((r->prot & 4) && c->ncode < VR_MAX_REGIONS) {
            vr_buf *b = &c->code[c->ncode];
            if (load(m, r, b))
                continue;
            b->insn = calloc(b->size / 8 + 1, 1);
            b->target = calloc(b->size / 8 + 1, 1);
            if (!b->insn || !b->target) {
                c->ncode++; /* so vr_close frees this region too */
                vr_close(c);
                return NULL;
            }
            c->ncode++;
        } else if ((r->prot & 2) && c->ndata < VR_MAX_REGIONS) {
            if (!load(m, r, &c->data[c->ndata]))
                c->ndata++;
        }
    }
    /* linear sweep of every code region; invalid bytes (data in code, padding) are skipped one at a time */
    for (int i = 0; i < c->ncode; i++) {
        vr_buf *b = &c->code[i];
        for (size_t o = 0; o < b->size;) {
            const int len = lde_len(b->buf + o, b->size - o);
            if (!len) {
                o++;
                continue;
            }
            setbit(b->insn, o);
            uint64_t t;
            if (lde_branch(b->buf + o, len, b->base + o, &t)) {
                size_t n;
                const vr_buf *tb;
                if (code_at(c, t, &n, &tb))
                    setbit(tb->target, t - tb->base);
            }
            o += (size_t)len;
        }
    }
    LOG("  find: %d code region(s), %d data region(s)\n", c->ncode, c->ndata);
    return c;
}

void vr_close(vr_ctx *c)
{
    if (!c)
        return;
    for (int i = 0; i < c->ncode; i++) {
        free(c->code[i].buf);
        free(c->code[i].insn);
        free(c->code[i].target);
    }
    for (int i = 0; i < c->ndata; i++)
        free(c->data[i].buf);
    free(c);
}

static int is_key(uint32_t k) { return (k & 0xffff) == 0 && ((k >> 24) == 0x0a || (k >> 24) == 0x09); }

static const uint8_t *data_at(const vr_ctx *c, uint64_t a, size_t need)
{
    for (int i = 0; i < c->ndata; i++)
        if (a >= c->data[i].base && a + need <= c->data[i].base + c->data[i].size)
            return c->data[i].buf + (a - c->data[i].base);
    return NULL;
}

/* code: lea rdi,[rbp-L] followed within 3 instructions by mov edx,size  ->  L values */
static int find_locals(const vr_ctx *c, uint32_t size, int32_t *L, int max)
{
    int n = 0;
    for (int i = 0; i < c->ncode; i++) {
        const vr_buf *b = &c->code[i];
        for (size_t o = 0; o + 8 < b->size; o++) {
            if (!bit(b->insn, o))
                continue;
            const uint8_t *p = b->buf + o;
            int32_t d;
            int len;
            if (p[0] == 0x48 && p[1] == 0x8d && p[2] == 0xbd)
                d = s32(p + 3), len = 7;
            else if (p[0] == 0x48 && p[1] == 0x8d && p[2] == 0x7d)
                d = (int8_t)p[3], len = 4;
            else
                continue;
            uint64_t a = b->base + o + len;
            for (int k = 0; k < 3; k++) {
                const uint8_t *q;
                const int l = insn(c, a, &q);
                if (!l)
                    break;
                if (l == 5 && q[0] == 0xba && u32(q + 1) == size) {
                    int dup = 0;
                    for (int j = 0; j < n; j++)
                        dup |= L[j] == -d;
                    if (!dup && n < max)
                        L[n++] = -d;
                    break;
                }
                a += l;
            }
        }
    }
    return n;
}

/* is `addr` the target of a RIP-relative lea (48/4c 8d /r, mod 0 rm 5) anywhere in the code */
static int lea_refs(const vr_ctx *c, uint64_t addr)
{
    int n = 0;
    for (int i = 0; i < c->ncode; i++) {
        const vr_buf *b = &c->code[i];
        for (size_t o = 0; o + 7 <= b->size; o++)
            if (bit(b->insn, o) && (b->buf[o] & 0xfb) == 0x48 && b->buf[o + 1] == 0x8d && (b->buf[o + 2] & 0xc7) == 5 &&
                b->base + o + 7 + (int64_t)s32(b->buf + o + 3) == addr)
                n++;
    }
    return n;
}
static int ptr_refs(const vr_ctx *c, uint64_t addr)
{
    int n = 0;
    for (int i = 0; i < c->ndata; i++)
        for (size_t o = 0; o + 8 <= c->data[i].size; o += 8)
            n += u64(c->data[i].buf + o) == addr;
    return n;
}

int vr_find_table(vr_ctx *c, vr_table *t)
{
    int found = 0;
    for (int i = 0; i < c->ndata; i++) {
        const vr_buf *b = &c->data[i];
        for (size_t o = 0; o + 0x10 <= b->size; o += 4) {
            if (u32(b->buf + o) != VR_KEY_FIRST)
                continue;
            int n = 0, vrr = 0;
            while (o + (size_t)(n + 1) * 0x10 <= b->size && is_key(u32(b->buf + o + n * 0x10))) {
                vrr |= u32(b->buf + o + n * 0x10) == VR_KEY_VRR;
                n++;
            }
            if (n < 8 || !vrr)
                continue;
            const uint64_t a = b->base + o;
            int32_t L[MAX_L];
            const int nl = find_locals(c, (uint32_t)n * 0x10, L, MAX_L);
            const int pr = ptr_refs(c, a), lr = lea_refs(c, a);
            const int live = pr > 0 && lr == 0 && nl > 0;
            LOG("  find: table at %#lx, %d entries, %d data pointer(s), %d lea ref(s), %d load function(s)%s\n",
                (unsigned long)a, n, pr, lr, nl, live ? "  <- live" : "");
            if (live) {
                if (found++) {
                    LOG("  find: more than one live settings table\n");
                    return -1;
                }
                t->addr = a;
                t->n = n;
            }
        }
    }
    if (!found)
        LOG("  find: no live settings table\n");
    return found == 1 ? 0 : -1;
}

/* mov r32,[rbp+d] (optional REX without W): returns reg (0..15) and d, or -1 */
static int mov_from_rbp(const uint8_t *p, int len, int32_t *d)
{
    int i = 0, rexr = 0;
    if ((p[0] & 0xf8) == 0x40)
        rexr = (p[0] >> 2) & 1, i = 1;
    if (p[i] != 0x8b)
        return -1;
    const uint8_t m = p[i + 1];
    if ((m & 7) != 5 || (m >> 6) == 0 || (m >> 6) == 3)
        return -1;
    if ((m >> 6) == 1 && len == i + 3)
        *d = (int8_t)p[i + 2];
    else if ((m >> 6) == 2 && len == i + 6)
        *d = s32(p + i + 2);
    else
        return -1;
    return ((m >> 3) & 7) | rexr << 3;
}

int vr_find_setting(vr_ctx *c, const vr_table *t, uint32_t key, uint32_t value, vr_setting *s)
{
    memset(s, 0, sizeof *s);
    s->key = key;
    s->value = value;
    /* 1. the entry */
    const uint8_t *tb = data_at(c, t->addr, (size_t)t->n * 0x10);
    if (!tb)
        return LOG("  find %#x: table not readable\n", key), -1;
    s->idx = -1;
    for (int i = 0; i < t->n; i++)
        if (u32(tb + i * 0x10) == key)
            s->idx = i;
    if (s->idx < 0)
        return LOG("  find %#x: key not in the table\n", key), -1;
    s->stored = t->addr + (uint64_t)s->idx * 0x10 + 4;

    /* 2. its field: mov r,[rbp-L+idx*0x10+4]; cmp [base+field],r */
    int32_t L[MAX_L];
    const int nl = find_locals(c, (uint32_t)t->n * 0x10, L, MAX_L);
    int nfield = 0;
    for (int i = 0; i < c->ncode; i++) {
        const vr_buf *b = &c->code[i];
        for (size_t o = 0; o + 16 < b->size; o++) {
            if (!bit(b->insn, o))
                continue;
            const uint8_t *p = b->buf + o;
            const int la = lde_len(p, b->size - o);
            int32_t d;
            const int reg = la ? mov_from_rbp(p, la, &d) : -1;
            if (reg < 0)
                continue;
            int match = 0;
            for (int k = 0; k < nl; k++)
                match |= d == -L[k] + s->idx * 0x10 + 4;
            if (!match)
                continue;
            const uint8_t *q = p + la;
            int j = 0, rexr = 0;
            if ((q[0] & 0xf8) == 0x40)
                rexr = (q[0] >> 2) & 1, j = 1;
            const uint8_t m = q[j + 1];
            if (q[j] != 0x39 || (m >> 6) != 2 || (m & 7) == 4 || (m & 7) == 5 || (((m >> 3) & 7) | rexr << 3) != reg)
                continue;
            const uint32_t f = u32(q + j + 2);
            if (nfield && f != s->field)
                return LOG("  find %#x: two different fields (%#x, %#x)\n", key, s->field, f), -1;
            s->field = f;
            nfield++;
        }
    }
    if (!nfield)
        return LOG("  find %#x: field not found\n", key), -1;
    /* the cmp's base register is not tied to the table, so check what the field must look like: the current values
     * follow the table (4.51: +0x1b0 after 0x160 bytes, 13.60: +0x2e4 after 0x280), one aligned u32 each, in the
     * table's own data region */
    if ((s->field & 3) || s->field < (uint32_t)t->n * 0x10 || !data_at(c, t->addr, (size_t)s->field + 4))
        return LOG("  find %#x: field %#x is not after the table in its region\n", key, s->field), -1;
    s->current = t->addr + s->field;

    /* 3. the read: mov edi,key; jmp READ */
    int nsite = 0;
    for (int i = 0; i < c->ncode; i++) {
        const vr_buf *b = &c->code[i];
        for (size_t o = 0; o + 10 < b->size; o++) {
            if (!bit(b->insn, o) || b->buf[o] != 0xbf || u32(b->buf + o + 1) != key)
                continue;
            const uint8_t *q;
            const int lj = insn(c, b->base + o + 5, &q);
            uint64_t tgt;
            if (!lj || lde_branch(q, lj, b->base + o + 5, &tgt) != 2)
                continue;
            if (nsite++)
                return LOG("  find %#x: more than one read site\n", key), -1;
            s->read_site = b->base + o;
            s->read_fn = tgt;
            s->patch_len = 5 + lj; /* to the end of the jmp, for now */
        }
    }
    if (!nsite)
        return LOG("  find %#x: read site not found\n", key), -1;

    /* 4. READ: lea rsi,[rbp+Y]; call; test eax,eax; jns S  and  S: mov eax,[rbp+Y] */
    {
        const uint8_t *p;
        uint64_t a = s->read_fn;
        int l = insn(c, a, &p);
        int32_t y;
        if (l == 7 && p[0] == 0x48 && p[1] == 0x8d && p[2] == 0xb5)
            y = s32(p + 3);
        else if (l == 4 && p[0] == 0x48 && p[1] == 0x8d && p[2] == 0x75)
            y = (int8_t)p[3];
        else
            return LOG("  find %#x: READ does not start with lea rsi,[rbp+Y]\n", key), -1;
        a += l;
        uint64_t tgt;
        if (!(l = insn(c, a, &p)) || lde_branch(p, l, a, &tgt) != 3)
            return LOG("  find %#x: READ: no call\n", key), -1;
        a += l;
        if ((l = insn(c, a, &p)) != 2 || p[0] != 0x85 || p[1] != 0xc0)
            return LOG("  find %#x: READ: no test eax,eax\n", key), -1;
        a += l;
        if (!(l = insn(c, a, &p)) || lde_branch(p, l, a, &tgt) != 1 || !((l == 2 && p[0] == 0x79) || (l == 6 && p[1] == 0x89)))
            return LOG("  find %#x: READ: no jns\n", key), -1;
        int32_t d;
        if (!(l = insn(c, tgt, &p)) || mov_from_rbp(p, l, &d) != 0 || d != y)
            return LOG("  find %#x: READ: the success path does not load [rbp%+d] into eax\n", key, y), -1;
        s->store = tgt + l;
    }

    /* 5. the "reset" check right before the read: cmp byte [rbp+X],0; jne */
    s->patch_at = s->read_site;
    for (int back = 2; back <= 6; back += 4) { /* jne rel8 (2) or rel32 (6) */
        const uint8_t *p;
        const uint64_t j = s->read_site - back;
        if (insn(c, j, &p) != back || !((back == 2 && p[0] == 0x75) || (back == 6 && p[0] == 0x0f && p[1] == 0x85)))
            continue;
        for (int cl = 4; cl <= 7; cl += 3) { /* 80 7d d8 00 / 80 bd d32 00 */
            if (insn(c, j - cl, &p) == cl && p[0] == 0x80 && p[1] == (cl == 4 ? 0x7d : 0xbd) && p[cl - 1] == 0) {
                s->patch_at = j - cl;
                s->patch_len += back + cl;
            }
        }
    }

    /* 6. the patch: nothing may jump into the middle of the range */
    for (uint64_t a = s->patch_at + 1; a < s->patch_at + s->patch_len; a++)
        if (is_target(c, a))
            return LOG("  find %#x: %#lx inside the patch range is a jump target\n", key, (unsigned long)a), -1;
    if (s->patch_len > VR_MAX_PATCH)
        return LOG("  find %#x: patch range too long\n", key), -1;
    size_t n;
    const uint8_t *src = code_at(c, s->patch_at, &n, NULL);
    if (!src || n < (size_t)s->patch_len)
        return -1;
    memcpy(s->orig, src, s->patch_len);
    uint8_t *w = s->patched;
    w[0] = 0xb8;
    memcpy(w + 1, &value, 4); /* little-endian */
    const int64_t r8 = (int64_t)s->store - (int64_t)(s->patch_at + 7);
    const int64_t r32 = (int64_t)s->store - (int64_t)(s->patch_at + 10);
    if (s->patch_len >= 10) {
        const int32_t r = (int32_t)r32;
        w[5] = 0xe9;
        memcpy(w + 6, &r, 4);
        memset(w + 10, 0x90, s->patch_len - 10);
    } else if (s->patch_len >= 7 && r8 >= -128 && r8 <= 127) {
        w[5] = 0xeb;
        w[6] = (uint8_t)(int8_t)r8;
        memset(w + 7, 0x90, s->patch_len - 7);
    } else
        return LOG("  find %#x: patch range too short (%d bytes)\n", key, s->patch_len), -1;
    return 0;
}
