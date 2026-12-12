#!/bin/sh
# Host tests that need no console memory (tests/run.sh needs vrr-probe copies):
#  - the finders (src/find) on a small hand-made process image (tests/synthfind.c);
#  - when LFC stands down for ps5-mvfg's frame generation (src/lfc/fghold.h, tests/hostfghold.c);
#  - the x86-64 length decoder (src/find/lde.c) against objdump: decodes the .text of x86-64 ELF files and checks
#    that every instruction start matches objdump's. Without arguments it checks the test's own build of the finders
#    and /bin/sh; data embedded in .text (hand-written assembly, crypto tables) makes other files differ for that reason.
#  - when LFC polls slowly (src/lfc/idle.h, tests/hostidle.c);
#  - which plane LFC times flips on (src/lfc/plane.h, tests/hostplane.c).
# Needs cc, readelf and objdump (binutils).
#   tests/unit.sh [<elf file>...]
set -e
cd "$(dirname "$0")/.."
OUT="${TMPDIR:-/tmp}/ps5-vrr-unlock-tests"
mkdir -p "$OUT"
${CC:-cc} -O2 -Wall -Wextra -o "$OUT/hostlde" tests/hostlde.c src/find/lde.c
${CC:-cc} -O2 -Wall -Wextra -o "$OUT/hostfind" tests/hostfind.c src/find/find.c src/find/lde.c
${CC:-cc} -O2 -Wall -Wextra -o "$OUT/synthfind" tests/synthfind.c src/find/find.c src/find/lde.c
${CC:-cc} -O2 -Wall -Wextra -o "$OUT/hostfghold" tests/hostfghold.c
fail=0
"$OUT/synthfind" || fail=1
echo
"$OUT/hostfghold" || fail=1
echo
[ $# -gt 0 ] || set -- "$OUT/hostfind" "$(readlink -f /bin/sh)"
for f in "$@"; do
    # [Nr] Name Type Address Off Size ...
    set -- $(readelf -SW "$f" | sed 's/\[ */[/' | awk '$2 == ".text" { print $4, $5, $6 }')
    if [ $# -ne 3 ]; then
        echo "$f: no .text section"
        fail=1
        continue
    fi
    "$OUT/hostlde" "$f" "$2" "$3" "$1" > "$OUT/lde-mine.txt"
    objdump -d --no-show-raw-insn -j .text "$f" | awk -F: '/^ +[0-9a-f]+:/ { gsub(/ /, "", $1); print $1 }' \
        > "$OUT/lde-objdump.txt"
    if grep -v BAD "$OUT/lde-mine.txt" | diff -q - "$OUT/lde-objdump.txt" > /dev/null && \
        ! grep -q BAD "$OUT/lde-mine.txt"; then
        echo "$f: $(wc -l < "$OUT/lde-objdump.txt") instructions, all as objdump"
    else
        echo "$f: DIFFERENT from objdump (first differences below)"
        grep -v BAD "$OUT/lde-mine.txt" | diff - "$OUT/lde-objdump.txt" | head -10
        grep BAD "$OUT/lde-mine.txt" | head -5
        fail=1
    fi
done
echo
${CC:-cc} -O2 -Wall -Wextra -o "$OUT/hostidle" tests/hostidle.c
"$OUT/hostidle" || fail=1
${CC:-cc} -O2 -Wall -Wextra -o "$OUT/hostplane" tests/hostplane.c
"$OUT/hostplane" || fail=1
[ "$fail" = 0 ] && echo "PASS" || { echo "FAIL"; exit 1; }
