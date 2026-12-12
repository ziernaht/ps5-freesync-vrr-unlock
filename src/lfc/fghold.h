/* fghold.h - when LFC stands down for ps5-mvfg's frame generation (lfcd.c: fg_hold). Pure logic: the host test
 * (tests/hostfghold.c) runs it on made-up readings.
 *
 * mvfg measures the display's refresh when frame generation loads, and again after its menu switches the output to
 * 120 Hz. A refresh measured under an LFC lock reads the locked rate (~60 Hz on a 120 Hz output) and frame generation
 * stays at one generated frame for the session. The handshake, both sides (mvfg: native/m3b3/lfc_hold.inc):
 *  - FG_MEASURING, a folder mvfg holds from just before it measures until it is done: LFC stands down (the display's
 *    range restored) while it is there and younger than FG_MEASURING_MAX_S (a game that crashed leaves it behind);
 *  - LFC_ACTIVE, there while LFC is armed for a game (touched about once a second, its pid in it): mvfg waits for it to
 *    go before it measures;
 *  - FG_HANDSHAKE, the pid of an mvfg launcher that speaks this. Only with an older launcher (no file, or not its pid)
 *    is its log read as before (fg_loading_legacy: from the game's start until frame generation runs). */
#ifndef FGHOLD_H
#define FGHOLD_H

#define FG_MEASURING_MAX_S 30

/* While frame generation runs, its output (60-120 flips/s) stays inside the VRR range. Its flip rate drops to the
 * game's real rate only while generation pauses (its menu, a generator or resolution change, a loading stretch), and an
 * LFC lock taken then fixes the refresh under frame generation's pacing, which was measured at the display's own rate:
 * on the screen, parts of frames stall or tear until the lock is released. So during a frame generation session LFC
 * steps in only once the low rate has lasted FG_ENGAGE_S (generation really off, e.g. turned off in its menu). */
#define FG_ENGAGE_S 3.0

/* low_s: how long the frame time has been past LFC's threshold (seconds); fg_session: an mvfg launcher runs and its log
 * says frame generation is loaded or running. 1 = LFC may lock the refresh now */
static inline int lfc_may_engage(double low_s, int fg_session)
{
    return !fg_session || low_s >= FG_ENGAGE_S;
}

/* measuring_age_s: age of FG_MEASURING in seconds, < 0 when it is not there; launcher_pid: the running mvfg launcher
 * (0: none); other_mvfg: another mvfg payload runs (ps5-mvfg.elf without the launcher); handshake_pid: FG_HANDSHAKE's
 * pid (0: none); legacy_loading: the launcher's log says frame generation is loading (only read when it matters).
 * 1 = stand down */
static inline int fg_hold_decide(long measuring_age_s, int launcher_pid, int other_mvfg, int handshake_pid,
                                 int (*legacy_loading)(void))
{
    if (measuring_age_s >= 0 && measuring_age_s < FG_MEASURING_MAX_S)
        return 1;
    if (!launcher_pid && !other_mvfg)
        return 0;
    if (launcher_pid > 0 && handshake_pid == launcher_pid)
        return 0;
    return legacy_loading ? legacy_loading() : 0;
}

#endif
