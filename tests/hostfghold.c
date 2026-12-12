/* host test for src/lfc/fghold.h: when LFC stands down for ps5-mvfg */
#include <stdio.h>
#include "../src/lfc/fghold.h"

static int legacy_calls;
static int legacy_yes(void) { legacy_calls++; return 1; }
static int legacy_no(void) { legacy_calls++; return 0; }

static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } else printf("ok: %s\n", m); } while (0)

int main(void)
{
    CHECK(fg_hold_decide(-1, 0, 0, 0, legacy_yes) == 0 && legacy_calls == 0, "no mvfg: LFC runs, its log is not read");
    CHECK(fg_hold_decide(0, 0, 0, 0, legacy_no) == 1, "measuring: stand down");
    CHECK(fg_hold_decide(29, 4242, 0, 4242, legacy_no) == 1, "measuring 29 s: stand down");
    CHECK(fg_hold_decide(30, 0, 0, 0, legacy_yes) == 0, "measuring folder 30 s old, no mvfg running: stale, LFC runs");
    legacy_calls = 0;
    CHECK(fg_hold_decide(-1, 4242, 0, 4242, legacy_yes) == 0 && legacy_calls == 0,
          "launcher speaks the handshake, not measuring: LFC runs, its log is not read");
    CHECK(fg_hold_decide(31, 4242, 0, 4242, legacy_yes) == 0, "handshake launcher, stale measuring folder: LFC runs");
    CHECK(fg_hold_decide(-1, 4242, 0, 0, legacy_yes) == 1, "older launcher (no handshake file), loading: stand down");
    CHECK(fg_hold_decide(-1, 4242, 0, 0, legacy_no) == 0, "older launcher, frame generation running: LFC runs");
    CHECK(fg_hold_decide(-1, 4242, 0, 777, legacy_yes) == 1, "handshake file of another (old) launcher: the log decides");
    CHECK(fg_hold_decide(-1, 0, 1, 0, legacy_yes) == 1, "ps5-mvfg.elf without the launcher: the log decides");
    CHECK(fg_hold_decide(-1, 0, 1, 0, legacy_no) == 0, "ps5-mvfg.elf without the launcher, log not loading: LFC runs");
    CHECK(lfc_may_engage(0.0, 0) == 1, "no frame generation session: LFC may lock at once");
    CHECK(lfc_may_engage(0.5, 1) == 0, "frame generation session, low for 0.5 s (a pause in generation): held");
    CHECK(lfc_may_engage(2.9, 1) == 0, "frame generation session, low for 2.9 s: held");
    CHECK(lfc_may_engage(3.0, 1) == 1, "frame generation session, low for 3 s (generation off): LFC may lock");
    printf(fails ? "FAIL\n" : "PASS\n");
    return fails != 0;
}
