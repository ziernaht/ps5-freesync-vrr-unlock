/* LFC daemon for PS5 (DCN 2.0), offset-free. Writes ONLY OTG0 V_TOTAL_MIN / MAX / MID.
 * Idea: HSgod's ViceTuner (github.com/HSgod/ps5-fpsunlocker-gta6), which does LFC inside one game through its flip
 * rate. This is a different method (display controller registers, every game); no code from it.
 *
 * Invariants it relies on (checked at start, fails safe):
 *   - page-table root from the payload SDK (proc -> vmspace -> pmap: pm_pml4 - pm_cr3 = direct-map base)
 *   - GPU register BAR at physical 0xe0600000, mapped uncached 4K in the direct map (checked in the page tables)
 *   - AMD DCN 2.0 register layout, block base 0x34c0: OTG0 H_TOTAL +0x1b2a, V_TOTAL +0x1b2f, V_TOTAL_MIN/MAX/MID/CONTROL
 *     +0x1b30..+0x1b33 (stored value-1), frame count +0x1b4c, last refresh lines +0x1b97; HUBPn (stride 0xdc from
 *     +0x5a0) primary surface address +0x6a
 * Nothing Sony-specific is hard-coded: the VRR range is whatever the driver programmed (baseline MIN/MAX).
 * Firmware with its own LFC (its strings in kernel data, see native_lfc): runs anyway (Sony's may not cover FreeSync
 * over HDMI, and how it is switched on is not known); /data/ps5-vrr-unlock/lfc-native leaves it to Sony's instead.
 *
 * Loop (~1.5 kHz; 50 Hz while the frame time is well inside the range, see idle.h):
 *   - TSC per line calibrated from refreshes (frame counter + hardware line count of the last refresh, +0x1b97).
 *   - flip = change of the primary surface address of the animating plane (on 4.51 the game is HUBP1, 3840x2160
 *     source, UI is HUBP0), kept until it stops flipping or another plane leads for 3 s (plane.h); frame time = smoothed average of flip intervals (~20 frames, hitches ignored), in lines.
 *   - frame time > 0.92 x baseline MAX -> LFC on: k = smallest with F/k <= 0.85 x MAX, MIN = MAX = MID = F/k
 *     (clamped to the baseline range), rewritten when the target moves > 3%.
 *   - frame time < 0.85 x MAX (multiplier would be 1), or no flip for 4 x MAX -> baseline written back (VRR as the driver set it).
 *   - registers not ours and not baseline (mode change, HDR toggle, firmware's own LFC) -> hands off, waits until they
 *     are stable for 2 s, takes them as the new baseline.
 *   - frame generation (ps5-mvfg) measuring the refresh -> stands down (baseline restored), see fghold.h / fg_hold.
 *     While frame generation runs, LFC locks only once the low frame time has lasted 3 s (fghold.h, lfc_may_engage).
 *   - every LFC on / off / held and plane change is logged with the console's time of day.
 *   - game (big app) closes -> baseline restored, waits for the next game. Status every 5 s in /data/vrr-lfcd.txt.
 * Part of vrr-on.elf: after VRR is turned on the payload stays resident (lfc_start + lfc_run; the display watch runs in
 * the same loop). Toggle: sending vrr-on.elf while it runs (pid file present + log written in the last 7 s) creates
 * /data/vrr-lfc-toggle (lfc_toggle_running): the resident one turns LFC off (VRR range restored) or back on. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/time.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <stdlib.h>
#include "lfcd.h"
#include "fghold.h"
#include <ps5/kernel.h>
#include "idle.h"
#include "plane.h"
uint64_t sceKernelGetTscFrequency(void);
uint64_t sceKernelReadTsc(void);
int sceSystemServiceGetAppIdOfRunningBigApp(void);
typedef struct { char useless1[45]; char message[3075]; } lfc_notify_t;
int sceKernelSendNotificationRequest(int, lfc_notify_t *, unsigned long, int);

#define GPU_REG_PA 0xe0600000UL
#define BLK 0x34c0u
#define R_HT (BLK + 0x1b2a)
#define R_VT (BLK + 0x1b2f)
#define R_MIN (BLK + 0x1b30)
#define R_MAX (BLK + 0x1b31)
#define R_MID (BLK + 0x1b32)
#define R_CTL (BLK + 0x1b33)
#define R_FRAME (BLK + 0x1b4c)
#define R_LAST (BLK + 0x1b97)
#define R_SURF(n) (BLK + 0x5a0 + (n) * 0xdc + 0x6a) /* HUBPn primary surface address (low) */
#define NHUBP 4
#define AMASK 0x000FFFFFFFFFF000UL
#define TOGGLEFILE "/data/vrr-lfc-toggle"
#define LFC_NATIVE "/data/ps5-vrr-unlock/lfc-native"
#define PIDFILE "/data/vrr-lfcd.pid"
#define LOGFILE "/data/vrr-lfcd.txt"
#define LFC_ACTIVE "/data/ps5-vrr-unlock/lfc-active" /* there while LFC is armed for a game (fghold.h) */

static uint64_t regs, g_pml4, g_dmap;
static double hz;
static int kptr(uint64_t p) { return (p >> 48) == 0xffff && p != ~0UL; }
static uint64_t rq(uint64_t a) { uint64_t v = 0; if (kptr(a)) (void)kernel_copyout((intptr_t)a, &v, 8); return v; }
static uint32_t rr(uint32_t idx) { uint32_t v = 0; (void)kernel_copyout((intptr_t)(regs + (uint64_t)idx * 4), &v, 4); return v; }
static void wr(uint32_t idx, uint32_t v) { (void)kernel_copyin(&v, (intptr_t)(regs + (uint64_t)idx * 4), 4); }

/* vtotal range in lines (not minus 1); keeps MIN <= MAX at every step */
static void set_range(uint32_t mn, uint32_t mx)
{
    const uint32_t cur_max = rr(R_MAX) + 1;
    if (mn > cur_max) { wr(R_MAX, mx - 1); wr(R_MIN, mn - 1); }
    else { wr(R_MIN, mn - 1); wr(R_MAX, mx - 1); }
    wr(R_MID, mn - 1);
}

static int find_regs(FILE *t)
{
    const uint64_t proc = (uint64_t)kernel_get_proc(getpid()), vms = rq(proc + KERNEL_OFFSET_PROC_P_VMSPACE);
    const uint64_t pmap = vms + KERNEL_OFFSET_VMSPACE_VM_PMAP, pml4 = rq(pmap + 0x20), cr3 = rq(pmap + 0x28), dmap = pml4 - cr3;
    if (!kptr(pml4) || (cr3 & 0xfff) || (dmap & 0x3fffffffUL)) { fprintf(t, "pmap root not sane\n"); return 0; }
    g_pml4 = pml4;
    g_dmap = dmap;
    const uint64_t va = dmap + GPU_REG_PA;
    uint64_t e = rq(pml4 + ((va >> 39) & 0x1ff) * 8);
    for (int l = 0, sh = 30; (e & 1) && l < 3; l++, sh -= 9) {
        if (l && (e & 0x80)) { fprintf(t, "register page is a large page, refusing\n"); return 0; }
        e = rq(dmap + (e & AMASK) + ((va >> sh) & 0x1ff) * 8);
    }
    fprintf(t, "dmap %#lx regs va %#lx pte %#lx\n", (unsigned long)dmap, (unsigned long)va, (unsigned long)e);
    if (!(e & 1) || !((e >> 4) & 1) || (e & AMASK) != GPU_REG_PA) { fprintf(t, "register page not an uncached map of the BAR\n"); return 0; }
    regs = va;
    return 1;
}

/* bytes readable at va (up to the end of its page; 4K, 2M or 1G), 0 when not mapped: nothing unmapped is ever read */
static uint64_t mapped(uint64_t va)
{
    uint64_t e = rq(g_pml4 + ((va >> 39) & 0x1ff) * 8);
    for (int l = 0, sh = 30; l < 3; l++, sh -= 9) {
        if (!(e & 1)) return 0;
        e = rq(g_dmap + (e & AMASK) + ((va >> sh) & 0x1ff) * 8);
        if (!(e & 1)) return 0;
        if (l < 2 && (e & 0x80)) return (1UL << sh) - (va & ((1UL << sh) - 1));
    }
    return 0x1000 - (va & 0xfff);
}

/* Sony's own LFC (newer firmware: seen in 13.60's display driver, "lfc active:%d insert:%d,%d, count:%d"; 4.51 has
 * none): its strings in the kernel's data segment (read-only scan of the first 32 MB, mapped pages only).
 * 1 = found, 0 = not found */
static int native_lfc(FILE *t)
{
    static const char *const pat[] = {"lfc active:", "lfc mode "};
    static unsigned char b[0x10000 + 16];
    const uint64_t base = (uint64_t)KERNEL_ADDRESS_DATA_BASE, end = base + 0x2000000;
    uint64_t scanned = 0;
    size_t keep = 0;
    for (uint64_t va = base; va < end;) {
        uint64_t n = mapped(va);
        if (!n) { va = (va | 0xfff) + 1; keep = 0; continue; }
        if (n > 0x10000) n = 0x10000;
        if (va + n > end) n = end - va;
        if (kernel_copyout((intptr_t)va, b + keep, n)) { va += n; keep = 0; continue; }
        const size_t len = keep + n;
        for (unsigned i = 0; i < sizeof pat / sizeof pat[0]; i++) {
            const size_t pl = strlen(pat[i]);
            for (size_t o = 0; o + pl <= len; o++)
                if (b[o] == (unsigned char)pat[i][0] && !memcmp(b + o, pat[i], pl)) {
                    fprintf(t, "firmware has its own LFC (\"%s\" at kdata+%#lx)\n", pat[i], (unsigned long)(va - keep + o - base));
                    return 1;
                }
        }
        keep = len < 16 ? len : 16; /* a string across two reads */
        memmove(b, b + len - keep, keep);
        scanned += n;
        va += n;
    }
    fprintf(t, "no LFC of the firmware's own (%lu MB of kernel data scanned)\n", (unsigned long)(scanned >> 20));
    return 0;
}

static int sane(uint32_t mn, uint32_t mx) { return mn >= 200 && mx >= mn && mx < 0x7fff; }

static FILE *t;
/* the console's local time of day for log lines (the log is compared with what is seen on the screen) */
static const char *ts(void)
{
    static char b[16];
    const time_t now = time(NULL);
    struct tm tm;
    if (!localtime_r(&now, &tm) || !strftime(b, sizeof b, "%H:%M:%S", &tm)) snprintf(b, sizeof b, "--:--:--");
    return b;
}
static void note(const char *m)
{
    lfc_notify_t n;
    memset(&n, 0, sizeof n);
    snprintf(n.message, sizeof n.message, "%s", m);
    sceKernelSendNotificationRequest(0, &n, sizeof n, 0);
}

static int read_pid(void)
{
    FILE *pf = fopen(PIDFILE, "r");
    int p = 0;
    if (pf) { if (fscanf(pf, "%d", &p) != 1) p = 0; fclose(pf); }
    return p;
}

/* LFC_ACTIVE: made when a game's LFC is armed, touched about once a second, removed once the range is back */
static void lfc_active(int on)
{
    if (!on) { (void)unlink(LFC_ACTIVE); return; }
    (void)mkdir("/data/ps5-vrr-unlock", 0755);
    FILE *f = fopen(LFC_ACTIVE, "w");
    if (f) { fprintf(f, "%d\n", getpid()); fclose(f); }
}

int lfc_toggle_running(void)
{
    struct stat st;
    const int opid = read_pid();
    if (opid <= 0 || opid == getpid() || stat(LOGFILE, &st) || time(NULL) - st.st_mtime >= 7)
        return 0;
    FILE *sf = fopen(TOGGLEFILE, "w");
    if (sf) fclose(sf);
    return 1;
}

int lfc_start(void)
{
    t = fopen(LOGFILE, "w");
    if (!t) return -1;
    (void)unlink(TOGGLEFILE);
    lfc_active(0); /* one left by a run that ended without its cleanup (a reboot ends it too) */
    FILE *pf = fopen(PIDFILE, "w");
    if (pf) { fprintf(pf, "%d\n", getpid()); fclose(pf); }
    hz = (double)sceKernelGetTscFrequency();
    fprintf(t, "LFC daemon fw %#x tsc %.0f\n", kernel_get_fw_version(), hz);
    if (!find_regs(t)) { fclose(t); t = NULL; (void)unlink(PIDFILE); return -1; }
    /* our LFC runs on every firmware; LFC_NATIVE hands it to Sony's own where the firmware has one (only then is the
     * kernel scanned) */
    if (!access(LFC_NATIVE, F_OK) && native_lfc(t)) {
        fprintf(t, LFC_NATIVE " exists: Sony's LFC is used, this one does not run\n");
        fclose(t); t = NULL; (void)unlink(PIDFILE); return 1;
    }
    fflush(t);
    return 0;
}

enum { S_CLOSED, S_TOGGLE, S_TAKEOVER, S_INACTIVE, S_FG };

/* frame generation (ps5-mvfg): the handshake is in fghold.h. Before it, LFC read the launcher's log; that is kept for an
 * mvfg launcher that does not speak the handshake (fg_loading_legacy): from its game's start until the launcher's log
 * says frame generation is running (process names "auto-ps5-mvfg.elf" / "ps5-mvfg.elf"). Other games are not affected. */
#define FG_MEASURING "/data/ps5-fg/state/measuring"
#define FG_HANDSHAKE "/data/ps5-fg/state/lfc-handshake"
#define FG_LOG "/data/ps5-fg/logs/ps5-fg-auto.txt"
/* the running mvfg launcher's pid (0: none); *other = another mvfg payload runs */
static int fg_procs(int *other)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    *other = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) || !len) return 0;
    len += len / 4;
    unsigned char *buf = malloc(len);
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0)) { free(buf); return 0; }
    int launcher = 0;
    for (unsigned char *q = buf; q + sizeof(int) <= buf + len;) {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)q;
        if (ki->ki_structsize <= 0) break;
        if (strstr(ki->ki_comm, "auto-ps5-mvfg") || strstr(ki->ki_tdname, "auto-ps5-mvfg"))
            launcher = ki->ki_pid;
        else if (strstr(ki->ki_comm, "ps5-mvfg") || strstr(ki->ki_tdname, "ps5-mvfg"))
            *other = 1;
        q += ki->ki_structsize;
    }
    free(buf);
    return launcher;
}
/* the mvfg launcher's last "cycle" line: 0 = none / armed / closed, 1 = the game started or frame generation loaded
 * (loading), 2 = frame generation running */
static int fg_log_state(void)
{
    FILE *f = fopen(FG_LOG, "r");
    if (!f) return 0;
    char b[2048], *last = NULL;
    if (fseek(f, 0, SEEK_END) == 0) { const long n = ftell(f); (void)fseek(f, n > (long)sizeof b - 1 ? n - (long)sizeof b + 1 : 0, SEEK_SET); }
    const size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n"))
        if (strstr(l, "cycle ")) last = l;
    /* the launcher logs "the game started" only for its own title, then "frame generation loaded" / "... running";
     * any other game leaves its last line at "armed - waiting for the game launch": LFC as usual there */
    if (!last) return 0;
    if (strstr(last, "frame generation running")) return 2;
    return strstr(last, "the game started") || strstr(last, "frame generation loaded") ? 1 : 0;
}
static int fg_loading_legacy(void) { return fg_log_state() == 1; }
/* 1 = a frame generation session: an mvfg launcher (or payload) runs and its log says loaded / running (fghold.h,
 * lfc_may_engage); updated with fg_hold, about once a second */
static int g_fg_session;
/* why the last stand-down was: 1 = an older mvfg launcher's log (no handshake), 0 = the handshake (measuring) */
static int g_fg_legacy;
/* 1 = LFC must not touch the refresh now (fghold.h) */
static int fg_hold(void)
{
    struct stat st;
    long age = -1;
    if (!stat(FG_MEASURING, &st)) {
        age = (long)(time(NULL) - st.st_mtime);
        if (age < 0) age = 0; /* the clock went back: count it as new, FG_MEASURING_MAX_S still ends it */
    }
    int other = 0, hs = 0;
    const int launcher = fg_procs(&other);
    FILE *f = launcher > 0 ? fopen(FG_HANDSHAKE, "r") : NULL;
    if (f) { if (fscanf(f, "%d", &hs) != 1) hs = 0; fclose(f); }
    g_fg_legacy = !(age >= 0 && age < FG_MEASURING_MAX_S);
    g_fg_session = (launcher > 0 || other) && fg_log_state() >= 1;
    return fg_hold_decide(age, launcher, other, hs, fg_loading_legacy);
}

/* the once-a-second work of the resident payload (the display watch); 0 = no more of it */
static int (*g_tick)(void);
static void tick(void) { if (g_tick && !g_tick()) g_tick = NULL; }

/* toggle asked (vrr-on.elf sent again) / another instance, checked about once a second */
static int stop_reason(void)
{
    if (!access(TOGGLEFILE, F_OK)) { (void)unlink(TOGGLEFILE); return S_TOGGLE; }
    if (read_pid() != getpid()) return S_TAKEOVER;
    return -1;
}

/* one game: runs until the game closes, a stop is asked, or VRR is not active (S_INACTIVE, nothing written) */
static int session(int app)
{
    static int logged_inactive;
    const uint32_t ht = rr(R_HT) + 1, vt = rr(R_VT) + 1;
    uint32_t bmin = rr(R_MIN) + 1, bmax = rr(R_MAX) + 1;
    const uint32_t ctl = rr(R_CTL);
    if (ht < 200 || vt < 200 || !sane(bmin, bmax) || bmin >= bmax || (ctl & 3) != 3) {
        if (logged_inactive != app) {
            fprintf(t, "game %#x: OTG0 H_TOTAL %u V_TOTAL %u MIN %u MAX %u CONTROL %#x: VRR not active, waiting\n", (unsigned)app, ht, vt,
                    bmin, bmax, ctl);
            fflush(t);
            logged_inactive = app;
        }
        return S_INACTIVE;
    }
    logged_inactive = 0;
    if (fg_hold()) return S_FG;
    fprintf(t, "%s game %#x: OTG0 H_TOTAL %u V_TOTAL %u MIN %u MAX %u CONTROL %#x, LFC armed\n", ts(), (unsigned)app, ht, vt, bmin, bmax, ctl);
    fflush(t);
    lfc_active(1);

    double tpl = 0;                         /* TSC ticks per line */
    uint64_t fl[6] = {0};                   /* last flip TSCs */
    int nfl = 0, active = 0, foreign = 0, switches = 0, writes = 0, rc = S_CLOSED;
    uint32_t cur = 0, last_frame = rr(R_FRAME), surf[NHUBP], hits[NHUBP] = {0}, prev_hits[NHUBP] = {0};
    int game = -1;
    for (int n = 0; n < NHUBP; n++) surf[n] = rr(R_SURF(n));
    uint64_t next_pick = sceKernelReadTsc() + (uint64_t)hz, next_check = next_pick;
    uint64_t last_frame_tsc = sceKernelReadTsc(), stable_since = 0, next_status = last_frame_tsc + (uint64_t)(5 * hz);
    uint32_t fmn = 0, fmx = 0;
    double flast = 0, favg = 0;
    uint64_t fl_used = 0, calm_since = 0, low_since = 0;
    int idle = 0, idles = 0, held_logged = 0;
    plane_pick_t pp = {-1, 0};
    for (;;) {
        const uint64_t now = sceKernelReadTsc();
        /* the slow poll (idle.h): only the line count of the last refresh and the range, until one of them says wake */
        if (idle && lfc_idle_wake(rr(R_LAST) >> 16, bmin, bmax, rr(R_MIN) + 1, rr(R_MAX) + 1)) {
            idle = 0;
            nfl = 0;
            favg = 0;
            calm_since = 0;
            for (int n = 0; n < NHUBP; n++) { surf[n] = rr(R_SURF(n)); hits[n] = 0; }
            next_pick = now + (uint64_t)hz;
            last_frame = rr(R_FRAME);
            last_frame_tsc = now;
        }
        if (!idle) {
            /* refresh: calibrate ticks per line from the hardware's own line count of the last refresh */
            const uint32_t fr = rr(R_FRAME);
            if (fr != last_frame) {
                const uint32_t lines = rr(R_LAST) >> 16;
                if (fr == last_frame + 1 && lines >= bmin && lines <= bmax + 2) {
                    const double v = (double)(now - last_frame_tsc) / lines;
                    tpl = tpl ? tpl * 0.95 + v * 0.05 : v;
                }
                last_frame = fr;
                last_frame_tsc = now;
            }
            /* flip: surface address change on the animating plane (re-picked every second) */
            for (int n = 0; n < NHUBP; n++) {
                const uint32_t a = rr(R_SURF(n));
                if (a == surf[n]) continue;
                surf[n] = a;
                hits[n]++;
                if (n == game) {
                    memmove(fl, fl + 1, 5 * sizeof fl[0]);
                    fl[5] = now;
                    if (nfl < 6) nfl++;
                }
            }
            if (now >= next_pick) {
                next_pick = now + (uint64_t)hz;
                const int best = plane_pick(&pp, game, hits, NHUBP);
                if (best != game) {
                    fprintf(t, "%s plane %d -> %d (flips last second:", ts(), game, best);
                    for (int n = 0; n < NHUBP; n++) fprintf(t, " %u", hits[n]);
                    fprintf(t, ")\n");
                    fflush(t);
                    game = best; nfl = 0; favg = 0;
                }
                memcpy(prev_hits, hits, sizeof hits);
                memset(hits, 0, sizeof hits);
            }
            /* ownership check */
            const uint32_t mn = rr(R_MIN) + 1, mx = rr(R_MAX) + 1;
            const int ours = active ? (mn == cur && mx == cur) : (mn == bmin && mx == bmax);
            if (!ours) {
                if (!foreign) { fprintf(t, "%s registers changed to %u/%u by someone else, hands off\n", ts(), mn, mx); fflush(t); }
                if (!foreign || mn != fmn || mx != fmx) { foreign = 1; fmn = mn; fmx = mx; stable_since = now; active = 0; }
                else if (now - stable_since > (uint64_t)(2 * hz) && sane(mn, mx) && mn < mx) {
                    bmin = mn; bmax = mx; foreign = 0; nfl = 0;
                    fprintf(t, "%s new baseline %u/%u\n", ts(), bmin, bmax); fflush(t);
                }
            } else if (!foreign && tpl > 0) {
                /* frame time in lines: median of the last 3 intervals */
                double F = 0;
                const int stale = game < 0 || (nfl && (double)(now - fl[5]) > 4.0 * bmax * tpl);
                if (nfl == 6 && !stale) {
                    double iv[5];
                    for (int i = 0; i < 5; i++) iv[i] = (double)(fl[i + 1] - fl[i]);
                    for (int i = 1; i < 5; i++)
                        for (int j = i; j > 0 && iv[j] < iv[j - 1]; j--) { const double x = iv[j]; iv[j] = iv[j - 1]; iv[j - 1] = x; }
                    const double med = iv[2] / tpl, last_iv = (double)(fl[5] - fl[4]) / tpl;
                    /* smoothed average (~20 frames); a frame more than 40% off the median (hitch) is ignored;
                       a sustained change (median 25% away from the average) resets it so real fps changes are followed fast */
                    if (!favg || med > favg * 1.25 || med < favg * 0.75) favg = med;
                    else if (fl[5] != fl_used && last_iv > med * 0.6 && last_iv < med * 1.4) favg = favg * 0.95 + last_iv * 0.05;
                    fl_used = fl[5];
                    F = favg;
                    flast = F;
                }
                if (!lfc_idle_calm(F, bmax, active))
                    calm_since = 0;
                else if (!calm_since)
                    calm_since = now;
                else if (now - calm_since > (uint64_t)(LFC_IDLE_CALM_S * hz)) {
                    idle = 1;
                    idles++;
                }
                /* LFC on: the frame time past 0.92 x MAX; during a frame generation session only once that has lasted
                   FG_ENGAGE_S (fghold.h: a pause in generation must not lock the refresh under it) */
                if (!active && F > 0.92 * bmax) {
                    if (!low_since) low_since = now;
                    const double low_s = (double)(now - low_since) / hz;
                    if (lfc_may_engage(low_s, g_fg_session)) {
                        active = 1;
                        switches++;
                        cur = 0;
                        held_logged = 0;
                        fprintf(t, "%s LFC on: plane %d frame %.1f ms (%.1f fps)%s\n", ts(), game, F * tpl * 1000 / hz,
                                hz / (F * tpl), g_fg_session ? ", frame generation session: low for 3 s" : "");
                        fflush(t);
                    } else if (!held_logged) {
                        held_logged = 1;
                        fprintf(t, "%s LFC held: plane %d frame %.1f ms, frame generation session (waits %.0f s)\n", ts(), game,
                                F * tpl * 1000 / hz, FG_ENGAGE_S);
                        fflush(t);
                    }
                } else if (!active && F > 0) {
                    if (low_since && held_logged) { fprintf(t, "%s LFC not needed: frame %.1f ms again\n", ts(), F * tpl * 1000 / hz); fflush(t); }
                    low_since = 0;
                    held_logged = 0;
                }
                if (active && (stale || (F > 0 && F < 0.85 * bmax))) {
                    fprintf(t, "%s LFC off: %s\n", ts(), stale ? "no flips on the plane (stale)" : "frame time back inside the range");
                    if (!stale) fprintf(t, "%s   frame %.1f ms (%.1f fps)\n", ts(), F * tpl * 1000 / hz, hz / (F * tpl));
                    fflush(t);
                    low_since = 0;
                    set_range(bmin, bmax);
                    writes++;
                    active = 0;
                    cur = 0;
                } else if (active && F > 0) {
                    int k = 1;
                    while (F / k > 0.85 * bmax) k++;
                    uint32_t p = (uint32_t)(F / k + 0.5);
                    if (p < bmin) p = bmin;
                    if (p > bmax) p = bmax;
                    if (!cur || (p > cur ? p - cur : cur - p) * 100 > 3 * cur) {
                        set_range(p, p);
                        writes++;
                        cur = p;
                    }
                }
            }
        }
        if (now >= next_check) {
            next_check = now + (uint64_t)hz;
            tick();
            const int sr = stop_reason();
            if (sr >= 0) { rc = sr; break; }
            if (sceSystemServiceGetAppIdOfRunningBigApp() != app) { rc = S_CLOSED; break; }
            if (fg_hold()) { rc = S_FG; break; }
            (void)utimes(LFC_ACTIVE, NULL);
        }
        if (now >= next_status) {
            next_status = now + (uint64_t)(5 * hz);
            if (ftell(t) > (1 << 20)) { fclose(t); t = fopen(LOGFILE, "w"); if (!t) { rc = S_TAKEOVER; break; } }
            fprintf(t, "%s status: %s%s%s plane %d (%u flips/s) frame %.0f lines (%.1f ms) target %u lines (%.1f Hz) | line %.3f us | switches %d writes %d slow polls %d\n",
                    ts(), active ? "LFC" : "VRR", foreign ? " (hands off)" : "", idle ? " (slow poll)" : "", game, game >= 0 ? prev_hits[game] : 0, flast,
                    flast * tpl * 1000 / hz, cur, cur && tpl ? hz / (cur * tpl) : 0, tpl * 1e6 / hz, switches, writes, idles);
            fflush(t);
        }
        usleep(idle ? LFC_IDLE_US : 500);
    }
    if (!foreign) set_range(bmin, bmax);
    lfc_active(0); /* after the range is back: mvfg measures once this is gone */
    if (t) {
        fprintf(t, "%s %s, registers %u/%u\n", ts(), rc == S_TOGGLE ? "LFC turned off" : rc == S_TAKEOVER ? "another instance took over"
                    : rc == S_FG ? (g_fg_legacy ? "frame generation loading (an older mvfg), LFC stands down" : "frame generation measuring the refresh, LFC stands down") : "game closed",
                rr(R_MIN) + 1, rr(R_MAX) + 1);
        fflush(t);
    }
    return rc;
}

void lfc_run(int (*every_second)(void))
{
    int rc = S_TAKEOVER, fg_logged = 0, on = 1;
    g_tick = every_second;
    for (;;) {
        const int sr = stop_reason();
        if (sr == S_TOGGLE) {
            on = !on;
            fprintf(t, "LFC turned %s\n", on ? "on" : "off");
            fflush(t);
            note(on ? "LFC on." : "LFC off.\nVRR stays on until reboot. Send again to turn LFC back on.");
        } else if (sr >= 0) {
            rc = sr;
            break;
        }
        const int app = on ? sceSystemServiceGetAppIdOfRunningBigApp() : 0;
        if (app > 0 && app != -1) {
            rc = session(app);
            if (rc == S_TAKEOVER || !t) break;
            if (rc == S_TOGGLE) {
                on = 0;
                fprintf(t, "LFC turned off\n");
                note("LFC off.\nVRR stays on until reboot. Send again to turn LFC back on.");
            }
            if (rc == S_FG && !fg_logged) { fprintf(t, g_fg_legacy ? "frame generation loading (an older mvfg): LFC stands down until it runs\n" : "frame generation measuring the refresh: LFC stands down until it is done\n"); fflush(t); }
            fg_logged = rc == S_FG;
        }
        (void)utimes(LOGFILE, NULL); /* heartbeat: a running daemon is one whose log changed in the last 7 s */
        usleep(1000000);
        tick();
    }
    if (t) { fprintf(t, "exit: %s\n", rc == S_TAKEOVER ? "another instance took over" : "stopped"); fclose(t); }
    (void)unlink(TOGGLEFILE);
    lfc_active(0);
    if (read_pid() == getpid()) (void)unlink(PIDFILE);
}
