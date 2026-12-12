/* x86-64 instruction length decoder: enough of the encoding (legacy prefixes, REX, VEX, EVEX, the 1-byte, 0F, 0F38
 * and 0F3A maps, ModRM/SIB/displacement/immediate) to walk compiler-generated code instruction by instruction.
 * Returns the length (1..15), or 0 for an invalid or truncated encoding. */
#include "lde.h"

/* 1-byte map: does the opcode take a ModRM byte (bit set) */
static const uint8_t MODRM1[32] = {
    /* 00-3f: x0-x3 of each ALU row */
    0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f,
    /* 40-7f: 62 63 69 6b */
    0x00, 0x00, 0x00, 0x00, 0x0c, 0x0a, 0x00, 0x00,
    /* 80-bf: 80-8f */
    0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /* c0-ff: c0 c1 c4 c5 c6 c7 | d0-d3 d8-df | f6 f7 fe ff */
    0xf3, 0x00, 0x0f, 0xff, 0x00, 0x00, 0xc0, 0xc0,
};
static int has_modrm1(uint8_t op) { return (MODRM1[op >> 3] >> (op & 7)) & 1; }

/* 0F map without a ModRM byte */
static int no_modrm0f(uint8_t op)
{
    switch (op) {
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0b: case 0x0e:
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x37:
    case 0x77: case 0xa0: case 0xa1: case 0xa2: case 0xa8: case 0xa9: case 0xaa:
        return 1;
    }
    return (op >= 0x80 && op <= 0x8f) || (op >= 0xc8 && op <= 0xcf);
}
static int imm8_0f(uint8_t op)
{
    return (op >= 0x70 && op <= 0x73) || op == 0xa4 || op == 0xac || op == 0xba || op == 0xc2 || op == 0xc4 ||
           op == 0xc5 || op == 0xc6;
}

/* ModRM + SIB + displacement length (the ModRM byte included) */
static int modrm_len(const uint8_t *p, size_t n)
{
    if (n < 1)
        return 0;
    const uint8_t m = p[0], mod = m >> 6, rm = m & 7;
    int len = 1;
    if (mod == 3)
        return 1;
    if (rm == 4) {
        if (n < 2)
            return 0;
        len++;
        if (mod == 0 && (p[1] & 7) == 5)
            len += 4;
    } else if (mod == 0 && rm == 5)
        len += 4;
    if (mod == 1)
        len += 1;
    else if (mod == 2)
        len += 4;
    return (size_t)len <= n ? len : 0;
}

int lde_len(const uint8_t *p, size_t n)
{
    size_t i = 0;
    int op16 = 0, ad32 = 0, rexw = 0, repne = 0;
    if (n > 15)
        n = 15;
    for (;; i++) { /* legacy prefixes */
        if (i >= n)
            return 0;
        const uint8_t b = p[i];
        if (b == 0x66)
            op16 = 1;
        else if (b == 0xf2)
            repne = 1;
        else if (b == 0x67)
            ad32 = 1;
        else if (!(b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 ||
                   b == 0x64 || b == 0x65))
            break;
    }
    if ((p[i] & 0xf0) == 0x40) { /* REX */
        rexw = (p[i] >> 3) & 1;
        if (++i >= n)
            return 0;
    }
    uint8_t op = p[i];
    int map = 0, vex = 0;
    if (op == 0xc4 || op == 0xc5 || op == 0x62) { /* VEX / EVEX (always, in 64-bit mode) */
        vex = 1;
        if (op == 0xc5) {
            if (i + 2 >= n)
                return 0;
            map = 1;
            i += 2;
        } else if (op == 0xc4) {
            if (i + 3 >= n)
                return 0;
            map = p[i + 1] & 0x1f;
            i += 3;
        } else {
            if (i + 4 >= n)
                return 0;
            map = p[i + 1] & 0x07;
            i += 4;
        }
        if (map < 1 || map > 3)
            return 0;
        op = p[i];
    } else if (op == 0x0f) {
        if (++i >= n)
            return 0;
        op = p[i];
        map = 1;
        if (op == 0x38 || op == 0x3a) {
            map = op == 0x38 ? 2 : 3;
            if (++i >= n)
                return 0;
            op = p[i];
        }
    }
    i++; /* past the opcode */
    int modrm = 0, imm = 0;
    if (map == 0) {
        modrm = has_modrm1(op);
        if ((op <= 0x3f && (op & 7) == 4) || (op >= 0x70 && op <= 0x7f) || op == 0x6a || op == 0x6b || op == 0x80 ||
            op == 0x83 || op == 0xa8 || (op >= 0xb0 && op <= 0xb7) || op == 0xc0 || op == 0xc1 || op == 0xc6 ||
            op == 0xcd || (op >= 0xe0 && op <= 0xe7) || op == 0xeb)
            imm = 1;
        else if ((op <= 0x3f && (op & 7) == 5) || op == 0x68 || op == 0x69 || op == 0x81 || op == 0xa9 ||
                 op == 0xc7)
            imm = op16 && !rexw ? 2 : 4; /* REX.W wins over 66: imm32 */
        else if (op == 0xe8 || op == 0xe9)
            imm = 4;
        else if (op >= 0xb8 && op <= 0xbf)
            imm = rexw ? 8 : (op16 ? 2 : 4);
        else if (op >= 0xa0 && op <= 0xa3)
            imm = ad32 ? 4 : 8;
        else if (op == 0xc2 || op == 0xca)
            imm = 2;
        else if (op == 0xc8)
            imm = 3;
        else if (op == 0xf6 || op == 0xf7) {
            if (i >= n)
                return 0;
            if (((p[i] >> 3) & 7) < 2)
                imm = op == 0xf6 ? 1 : (op16 && !rexw ? 2 : 4);
        }
        if (op == 0x82 || op == 0x9a || op == 0xd4 || op == 0xd5 || op == 0xd6 || op == 0xea)
            return 0;
    } else if (map == 1) {
        modrm = vex ? op != 0x77 : !no_modrm0f(op);
        if (!vex && op >= 0x80 && op <= 0x8f)
            imm = 4;
        else if (imm8_0f(op))
            imm = 1;
        else if (!vex && op == 0x78 && (op16 || repne))
            imm = 2; /* SSE4a extrq / insertq: imm8, imm8 */
    } else {
        modrm = 1;
        imm = map == 3;
    }
    if (modrm) {
        const int m = modrm_len(p + i, n - i);
        if (!m)
            return 0;
        i += m;
    }
    i += imm;
    return i <= n ? (int)i : 0;
}

int lde_branch(const uint8_t *p, int len, uint64_t at, uint64_t *target)
{
    size_t i = 0;
    while (i < (size_t)len && (p[i] == 0x66 || p[i] == 0xf2 || p[i] == 0xf3 || p[i] == 0x2e || p[i] == 0x3e))
        i++;
    if (i < (size_t)len && (p[i] & 0xf0) == 0x40)
        i++;
    if (i >= (size_t)len)
        return 0;
    const uint8_t op = p[i];
    if ((op >= 0x70 && op <= 0x7f) || op == 0xeb || (op >= 0xe0 && op <= 0xe3)) {
        *target = at + len + (int8_t)p[len - 1];
        return op == 0xeb ? 2 : 1;
    }
    if (op == 0xe8 || op == 0xe9 || (op == 0x0f && i + 1 < (size_t)len && p[i + 1] >= 0x80 && p[i + 1] <= 0x8f)) {
        int32_t r;
        const uint8_t *q = p + len - 4;
        r = (int32_t)((uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24);
        *target = at + len + (int64_t)r;
        return op == 0xe8 ? 3 : (op == 0xe9 ? 2 : 1);
    }
    return 0;
}
