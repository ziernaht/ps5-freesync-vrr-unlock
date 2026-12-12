/* Host test for src/find/lde.c: walks bytes from a file with the length decoder and prints every instruction start
 * (hex address, one per line), or "BAD <address>" where it finds no valid instruction.
 *   hostlde <file> <file offset> <size> <address>   (hex numbers, as readelf -S gives them for .text)
 * tests/unit.sh compares the output with objdump's instruction starts. */
#include "../src/find/lde.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr, "usage: %s <file> <file offset> <size> <address>\n", argv[0]);
        return 2;
    }
    const long off = strtol(argv[2], NULL, 16);
    const size_t size = (size_t)strtoull(argv[3], NULL, 16);
    const uint64_t at = strtoull(argv[4], NULL, 16);
    FILE *f = fopen(argv[1], "rb");
    uint8_t *b = malloc(size ? size : 1);
    if (!f || !b || fseek(f, off, SEEK_SET) || fread(b, 1, size, f) != size) {
        perror(argv[1]);
        return 2;
    }
    fclose(f);
    for (size_t o = 0; o < size;) {
        const int len = lde_len(b + o, size - o);
        if (!len) {
            printf("BAD %" PRIx64 "\n", at + o);
            o++;
            continue;
        }
        printf("%" PRIx64 "\n", at + o);
        o += (size_t)len;
    }
    free(b);
    return 0;
}
