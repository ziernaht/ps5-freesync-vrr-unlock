/* vrr-on.elf / vrr-probe.elf - system VRR (FreeSync / HDMI VRR) for PS5, any firmware the finders
 * understand. Memory only (SceSysAvControl and, on 4.51, the kernel's VRR flag): nothing goes to the registry, and a
 * reboot undoes everything.
 *  - firmware with a profile (src/profiles.h: 4.51, 13.60): the exact bytes tested on real consoles;
 *  - other firmware: the finders (src/find) locate the same things from the settings' registry key ids; what they
 *    found is kept in STATE so it can be recognised and undone later (the patch hides the key id it was found by).
 * Settings forced to 2: v_vrr on firmware before 5.02 (no VRR setting), v_vrr_monitor_type from 5.02 (the VRR
 * setting exists, but FreeSync monitors need monitor type 2).
 * Turning it off is a reboot. VRR_MODE 1 on, 2 probe (writes nothing to the console's memory: reports what the finders and the profile
 * see, for a firmware that is not supported yet). Every write is refused unless the bytes/values there are exactly
 * the expected ones. Report: /data/ps5-vrr-unlock.txt (on), /data/vrr-probe.txt + /data/vrr-probe/ (probe). */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "find/find.h"
#include "profiles.h"
#include "state.h"
#include "lfc/lfcd.h"

int probe_dump(pid_t pid); /* probe.c */

#ifndef VRR_MODE
#define VRR_MODE 1
#endif
#define CHECK (VRR_MODE == 2)
#define LOG (CHECK ? "/data/vrr-probe.txt" : "/data/ps5-vrr-unlock.txt")
#define STATEDIR "/data/ps5-vrr-unlock"
#define STATE STATEDIR "/state.txt"
#define CHUNK 0x10000
#define LOG_MAX (256 * 1024) /* the "on" report is appended to on every run (autoloaders): start over past this */

static FILE *g_out;
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
    if (g_out) {
        va_start(a, fmt);
        vfprintf(g_out, fmt, a);
        va_end(a);
    }
}
/* one write per line, not one per say() call (hx() and probe.c's hexdump() call it once per byte); a hard crash can
 * lose an unfinished line. A size is given because not every libc takes 0. */
static void line_buffered(FILE *f) { setvbuf(f, NULL, _IOLBF, BUFSIZ); }

typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
static void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void notify(const char *fmt, ...)
{
    notify_request_t req;
    memset(&req, 0, sizeof req);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof req.message, fmt, ap);
    va_end(ap);
    say("  [notification] %s\n", req.message);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}
/* a failure says whether this run changed anything (g_wrote): only then is a reboot needed before trying again */
static int g_wrote;
static void fail(void)
{
    if (CHECK)
        notify("VRR probe: could not run.\nNothing changed. Details: %s", LOG);
    else if (g_wrote)
        notify("VRR: could not apply.\nPart was changed: reboot before trying again. Details: %s", LOG);
    else
        notify("VRR: could not apply.\nNothing changed. Details: %s", LOG);
}

/* ---- the SceSysAvControl process ---- */
static pid_t g_pid;

/* the lowest pid whose process name contains `name`, -1 if none: one reading of the process list */
static pid_t find_pid(const char *name)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) || !len)
        return -1;
    len += len / 4; /* processes can start between the two calls */
    unsigned char *buf = malloc(len);
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0)) {
        free(buf);
        return -1;
    }
    pid_t found = -1;
    for (size_t o = 0; o + sizeof(int) <= len;) {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)(buf + o);
        const int ss = ki->ki_structsize;
        if (ss <= 0 || (size_t)ss > len - o)
            break;
        if ((size_t)ss >= offsetof(struct kinfo_proc, ki_comm) + sizeof ki->ki_comm && strstr(ki->ki_comm, name) &&
            (found < 0 || ki->ki_pid < found))
            found = ki->ki_pid;
        o += (size_t)ss;
    }
    free(buf);
    return found;
}
static uint32_t rd(uint64_t a) { uint32_t v = 0xdeadbeef; kernel_proc_copyout(g_pid, a, &v, 4); return v; }

/* sysctl kern.proc.vmmap: struct kinfo_vmentry, size at +0, start +8, end +16, prot +56 */
static int regions(vr_region *rg, int max)
{
    int mib[4] = {CTL_KERN, KERN_PROC, 32 /* KERN_PROC_VMMAP */, g_pid};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) || !len)
        return -1;
    len += 8192;
    unsigned char *vm = malloc(len);
    if (!vm || sysctl(mib, 4, vm, &len, NULL, 0)) {
        free(vm);
        return -1;
    }
    int n = 0;
    for (size_t o = 0; o + 64 < len && n < max;) {
        const int ss = *(int *)(vm + o);
        if (ss <= 0)
            break;
        rg[n].s = *(uint64_t *)(vm + o + 8);
        rg[n].e = *(uint64_t *)(vm + o + 16);
        rg[n].prot = *(int *)(vm + o + 56);
        if (rg[n].prot & 6)
            n++;
        o += ss;
    }
    free(vm);
    return n;
}
static int proc_read(void *u, uint64_t a, void *buf, size_t n)
{
    (void)u;
    for (size_t o = 0; o < n; o += CHUNK)
        if (kernel_proc_copyout(g_pid, a + o, (uint8_t *)buf + o, n - o < CHUNK ? n - o : CHUNK))
            return -1;
    return 0;
}

static void hx(const char *t, const uint8_t *b, int n)
{
    say("    %s:", t);
    for (int i = 0; i < n; i++)
        say(" %02x", b[i]);
    say("\n");
}

/* 0 original, 1 patched, -1 neither */
static int code_state(const vr_patch *p)
{
    uint8_t cur[VR_MAX_PATCH];
    if (kernel_proc_copyout(g_pid, p->patch_at, cur, p->patch_len))
        return -1;
    return !memcmp(cur, p->orig, p->patch_len) ? 0 : !memcmp(cur, p->patched, p->patch_len) ? 1 : -1;
}

static int set_code(const vr_patch *p, int on)
{
    const uint8_t *want = on ? p->patched : p->orig;
    uint8_t cur[VR_MAX_PATCH] = {0};
    const int st = code_state(p);
    kernel_proc_copyout(g_pid, p->patch_at, cur, p->patch_len);
    hx("code now  ", cur, p->patch_len);
    if (st == on) { say("    code: already as wanted\n"); return 0; }
    if (st < 0) { say("    code: unexpected bytes, NOT writing\n"); return -1; }
    const intptr_t page = p->patch_at & ~0x3fffUL;
    const size_t span = ((p->patch_at + p->patch_len - 1) & ~0x3fffUL) - page + 0x4000;
    int prot = kernel_get_vmem_protection(g_pid, page, span);
    if (prot < 0) { say("    code: cannot read protection, NOT writing\n"); return -1; }
    if (kernel_mprotect(g_pid, page, span, prot | 2)) { say("    code: mprotect failed, NOT writing\n"); return -1; }
    g_wrote = 1;
    const int rc = kernel_proc_copyin(g_pid, want, p->patch_at, p->patch_len);
    const int rc2 = kernel_mprotect(g_pid, page, span, prot);
    kernel_proc_copyout(g_pid, p->patch_at, cur, p->patch_len);
    hx("code after", cur, p->patch_len);
    const int ok = !rc && !memcmp(cur, want, p->patch_len);
    say("    code: write rc=%d, protection %#x restored rc=%d -> %s\n", rc, prot, rc2, ok ? "OK" : "MISMATCH");
    return ok ? 0 : -1;
}

static int set_val(const char *what, uint64_t a, uint32_t v)
{
    const uint32_t cur = rd(a);
    if (cur == v) { say("    %s already %u\n", what, v); return 0; }
    if (cur > 2) { say("    %s is %u (unexpected), NOT writing\n", what, cur); return -1; }
    g_wrote = 1;
    const int rc = kernel_proc_copyin(g_pid, &v, a, 4);
    say("    %s %u -> %u rc=%d (readback %u)\n", what, cur, v, rc, rd(a));
    return (rc || rd(a) != v) ? -1 : 0;
}

/* ---- the kernel VRR flag (4.51) via /dev/dce cmd 0x26, the call libSceVideoOut's SetVrrSetting makes ---- */
static uint64_t kflag_read(uint64_t off) { uint64_t v = 0; kernel_copyout(KERNEL_ADDRESS_TEXT_BASE + off, &v, 8); return v; }
static int set_kflag(uint64_t off, uint64_t want)
{
    const uint64_t cur = kflag_read(off);
    if (cur == want) { say("  kernel VRR flag already %lu\n", (unsigned long)want); return 0; }
    if (cur > 7) { say("  kernel VRR flag %#lx unexpected, NOT writing\n", (unsigned long)cur); return -1; }
    uint8_t caps[16] = {0};
    kernel_get_ucred_caps(getpid(), caps);
    if (!((caps[7] >> 6) & 1)) { say("  no cap bit 62, kernel VRR flag NOT set\n"); return -1; }
    const int fd = open("/dev/dce", O_RDWR);
    if (fd < 0) { say("  open /dev/dce failed errno=%d, kernel VRR flag NOT set\n", errno); return -1; }
    uint8_t req[32];
    memset(req, 0, sizeof req);
    *(uint32_t *)(req + 0x00) = 0x26;
    *(uint64_t *)(req + 0x18) = want;
    const int rc = ioctl(fd, 0x80208218, req);
    const int err = rc ? errno : 0;
    close(fd);
    say("  kernel VRR flag %lu -> %lu rc=%d errno=%d (readback %lu)\n", (unsigned long)cur, (unsigned long)want, rc, err,
        (unsigned long)kflag_read(off));
    return (rc || kflag_read(off) != want) ? -1 : 0;
}

/* ---- state for firmware without a profile: one line per patch ---- */
typedef struct {
    vr_patch p;
    uint32_t stored0, current0; /* values before the first "on" (for the record) */
} vr_saved;

static void tohex(char *o, const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++)
        sprintf(o + 2 * i, "%02x", b[i]);
}
static int fromhex(uint8_t *b, const char *s, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1)
            return -1;
        b[i] = (uint8_t)v;
    }
    return 0;
}
static int state_load(uint16_t fw, vr_saved *s, int max)
{
    FILE *f = fopen(STATE, "r");
    if (!f)
        return 0;
    char line[512], o[2 * VR_MAX_PATCH + 1], w[2 * VR_MAX_PATCH + 1];
    int n = 0;
    while (n < max && fgets(line, sizeof line, f)) {
        unsigned sfw, key, value, s0, c0;
        unsigned long at, st, cu;
        int len;
        if (sscanf(line, "fw %x key %x value %u at %lx len %d orig %64s patched %64s stored %lx %u current %lx %u", &sfw,
                   &key, &value, &at, &len, o, w, &st, &s0, &cu, &c0) != 11 ||
            sfw != fw || len < 1 || len > VR_MAX_PATCH)
            continue;
        vr_saved *v = &s[n];
        memset(v, 0, sizeof *v);
        v->p = (vr_patch){key, value, at, len, {0}, {0}, st, cu};
        if (fromhex(v->p.orig, o, len) || fromhex(v->p.patched, w, len))
            continue;
        v->stored0 = s0;
        v->current0 = c0;
        n++;
    }
    fclose(f);
    return n;
}
static int state_save(uint16_t fw, const vr_saved *s, int n)
{
    mkdir(STATEDIR, 0755);
    FILE *f = fopen(STATE, "w");
    if (!f)
        return -1;
    char o[2 * VR_MAX_PATCH + 1], w[2 * VR_MAX_PATCH + 1];
    for (int i = 0; i < n; i++) {
        tohex(o, s[i].p.orig, s[i].p.patch_len);
        tohex(w, s[i].p.patched, s[i].p.patch_len);
        fprintf(f, "fw %04x key %08x value %u at %lx len %d orig %s patched %s stored %lx %u current %lx %u\n", fw,
                s[i].p.key, s[i].p.value, (unsigned long)s[i].p.patch_at, s[i].p.patch_len, o, w,
                (unsigned long)s[i].p.stored, s[i].stored0, (unsigned long)s[i].p.current, s[i].current0);
    }
    return fclose(f);
}

/* ---- the finders on the live process ---- */
static void logv(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    say("%s", b);
}
static int discover(uint32_t key, uint32_t value, vr_setting *out, vr_table *t)
{
    static vr_region rg[256];
    const int nr = regions(rg, 256);
    if (nr <= 0) { say("  memory map: failed\n"); return -1; }
    const vr_mem mem = {proc_read, NULL, rg, nr}; /* vr_open keeps at most VR_MAX_REGIONS code and data regions each */
    vr_ctx *c = vr_open(&mem, logv);
    if (!c) { say("  finders: could not read the process\n"); return -1; }
    int rc = vr_find_table(c, t);
    if (!rc) {
        say("  settings table %#lx (%d entries)\n", (unsigned long)t->addr, t->n);
        for (int k = 0; k < 2; k++) { /* both keys are reported; only `key` decides the result */
            const uint32_t kk = k ? VR_KEY_MONITOR_TYPE : VR_KEY_VRR;
            vr_setting s;
            if (vr_find_setting(c, t, kk, value, &s)) {
                if (kk == key)
                    rc = -1;
                continue;
            }
            say("  key %#x: entry %d, stored %#lx = %u, current %#lx (+%#x) = %u, read at %#lx, store %#lx\n", kk,
                s.idx, (unsigned long)s.stored, rd(s.stored), (unsigned long)s.current, s.field, rd(s.current),
                (unsigned long)s.read_site, (unsigned long)s.store);
            hx("orig   ", s.orig, s.patch_len);
            hx("patched", s.patched, s.patch_len);
            if (kk == key)
                *out = s;
        }
    }
    vr_close(c);
    return rc;
}

/* ---- the display: the monitor record SceSysAvControl keeps (profile firmware only) ----
 * +0x365 bit 0: FreeSync, +0x366 / +0x367: its range in Hz; +0x368: HDMI 2.1 VRR, +0x36a / +0x36c (16-bit): its range
 * in Hz (4.51: what the service logs as "VRR(min - max)"; checked for sense before it is shown) */
#define MON_AT 0x365
#define MON_LEN 9
typedef struct {
    int fs, hdmi;          /* 1: the display has FreeSync / HDMI 2.1 VRR */
    int fs_lo, fs_hi;      /* FreeSync range (0: unknown) */
    int hdmi_lo, hdmi_hi;  /* HDMI 2.1 VRR range (0: unknown) */
} mon_t;

static int mon_read(uint64_t sink, uint8_t raw[MON_LEN])
{
    memset(raw, 0, MON_LEN);
    return kernel_proc_copyout(g_pid, sink + MON_AT, raw, MON_LEN);
}

static int sane(int lo, int hi) { return lo > 0 && hi > lo && hi <= 500; }

static mon_t mon_parse(const uint8_t raw[MON_LEN])
{
    mon_t m = {raw[0] & 1, raw[3] != 0, raw[1], raw[2], raw[5] | raw[6] << 8, raw[7] | raw[8] << 8};
    if (!sane(m.fs_lo, m.fs_hi))
        m.fs_lo = m.fs_hi = 0;
    if (!sane(m.hdmi_lo, m.hdmi_hi))
        m.hdmi_lo = m.hdmi_hi = 0;
    return m;
}

/* "FreeSync 48-165 Hz", "HDMI 2.1 VRR 48-120 Hz", "FreeSync" ... ("" for a display without VRR) */
static void mon_name(const mon_t *m, char *buf, size_t n)
{
    if (m->fs && m->fs_lo)
        snprintf(buf, n, "FreeSync %d-%d Hz", m->fs_lo, m->fs_hi);
    else if (m->hdmi && m->hdmi_lo)
        snprintf(buf, n, "HDMI 2.1 VRR %d-%d Hz", m->hdmi_lo, m->hdmi_hi);
    else
        snprintf(buf, n, "%s", m->fs ? "FreeSync" : m->hdmi ? "HDMI 2.1 VRR" : "");
}

static mon_t monitor(uint64_t sink)
{
    uint8_t raw[MON_LEN];
    mon_read(sink, raw);
    const mon_t m = mon_parse(raw);
    say("  monitor: FreeSync %d (%u-%u Hz) HDMI 2.1 VRR %d (%d-%d Hz)\n", m.fs, raw[1], raw[2], m.hdmi,
        raw[5] | raw[6] << 8, raw[7] | raw[8] << 8);
    return m;
}

/* After VRR is on: stay resident and say so when the display changes (another monitor, input or cable). One watcher
 * per boot: its pid is in watch.pid, checked against the live process (every payload is named payload.elf, so the
 * pid matters). /data/ps5-vrr-unlock/nowatch turns it off. Reads 9 bytes a second and writes nothing; a change counts
 * once it has held for two readings (the record moves during an HDMI handshake). */
#define NOWATCH STATEDIR "/nowatch"
#define WATCHPID STATEDIR "/watch.pid"
/* the process name of a pid ("" if there is none) */
static void proc_name(pid_t p, char *buf, size_t n)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, p};
    unsigned char kp[2048];
    size_t len = sizeof kp;
    buf[0] = 0;
    if (!sysctl(mib, 4, kp, &len, NULL, 0) && len >= 0x1bf + 20)
        snprintf(buf, n, "%.19s", (const char *)kp + 0x1bf);
}
/* 1 when an earlier watcher (a live process of our name, pid in WATCHPID) still runs */
static int watcher_running(void)
{
    FILE *f = fopen(WATCHPID, "r");
    int pid = 0;
    if (!f)
        return 0;
    if (fscanf(f, "%d", &pid) != 1)
        pid = 0;
    fclose(f);
    if (pid <= 0 || pid == getpid())
        return 0;
    char me[24], it[24];
    proc_name(getpid(), me, sizeof me);
    proc_name(pid, it, sizeof it);
    return it[0] && !strcmp(me, it);
}
/* let the sender's connection close: the payload keeps running */
static void detach(void)
{
    fflush(stdout);
    const int nul = open("/dev/null", O_RDWR);
    if (nul >= 0) {
        dup2(nul, 0), dup2(nul, 1), dup2(nul, 2);
        if (nul > 2)
            close(nul);
    }
}
static uint64_t w_sink;
static uint8_t w_shown[MON_LEN], w_last[MON_LEN];
/* 1 = this payload is the display watcher (watch_tick once a second from now on) */
static int watch_start(uint64_t sink, const uint8_t first[MON_LEN])
{
    struct stat st;
    if (!stat(NOWATCH, &st)) {
        say("  display watch: off (" NOWATCH ")\n");
        return 0;
    }
    if (watcher_running()) {
        say("  display watch: already running\n");
        return 0;
    }
    mkdir(STATEDIR, 0755);
    FILE *pf = fopen(WATCHPID, "w");
    if (pf) {
        fprintf(pf, "%d\n", getpid());
        fclose(pf);
    }
    char me[24];
    proc_name(getpid(), me, sizeof me);
    say("  display watch: on (pid %d, %s)\n", getpid(), me);
    w_sink = sink;
    memcpy(w_shown, first, MON_LEN);
    memcpy(w_last, first, MON_LEN);
    return 1;
}
/* one reading, about once a second; 0 = stop watching */
static int watch_tick(void)
{
    uint8_t now[MON_LEN];
    if (mon_read(w_sink, now)) {
        say("  display watch: SceSysAvControl unreadable, stopping\n");
        return 0;
    }
    const int held = !memcmp(now, w_last, MON_LEN);
    memcpy(w_last, now, MON_LEN);
    if (!held || !memcmp(now, w_shown, MON_LEN))
        return 1;
    memcpy(w_shown, now, MON_LEN);
    const mon_t m = mon_parse(now);
    char name[48];
    mon_name(&m, name, sizeof name);
    say("  display watch: changed, now FreeSync %d HDMI 2.1 VRR %d (%s)\n", m.fs, m.hdmi, name[0] ? name : "no VRR");
    if (name[0])
        notify("VRR on (%s).", name);
    else
        notify("VRR: this display reports no FreeSync or HDMI 2.1 VRR.\nTurn FreeSync on in the monitor's own menu if it has it.");
    return 1;
}

/* LFC (low framerate compensation, src/lfc): below the VRR range, frames repeat evenly. 1 = started */
static int lfc_begin(void)
{
    const int lrc = lfc_start();
    say("  LFC: %s\n", !lrc ? "on (log /data/vrr-lfcd.txt)"
                      : lrc > 0 ? "off, Sony's own LFC used (/data/ps5-vrr-unlock/lfc-native)"
                                : "register check failed, not running");
    return !lrc;
}
/* stays resident: LFC and the display watch, in one loop (either may be off) */
static void resident(int lfc, int watching)
{
    if (lfc || watching)
        detach();
    if (lfc)
        lfc_run(watching ? watch_tick : NULL);
    else
        while (watching) {
            sleep(1);
            watching = watch_tick();
        }
}

int main(void)
{
    line_buffered(stdout);
    /* sent again while vrr-on runs with LFC: that one turns LFC off (or back on) and says so; VRR stays on */
    if (!CHECK && lfc_toggle_running())
        return 0;
    struct stat lst;
    g_out = fopen(LOG, CHECK || (!stat(LOG, &lst) && lst.st_size > LOG_MAX) ? "w" : "a");
    if (g_out)
        line_buffered(g_out);
    const uint32_t fwfull = kernel_get_fw_version();
    const uint16_t fw = fwfull >> 16;
    say("\nps5-vrr-unlock %s | firmware %#010x\n", CHECK ? "probe" : "on", fwfull);
    g_pid = find_pid("SceSysAvControl");
    say("  SceSysAvControl pid %d\n", g_pid);
    if (g_pid < 0) { say("  not found, NOTHING written\n"); fail(); return 1; }

    const vr_profile *pf = NULL;
    for (size_t i = 0; i < sizeof PROFILES / sizeof PROFILES[0]; i++)
        if (PROFILES[i].fw == fw)
            pf = &PROFILES[i];
    const uint32_t key = fw < 0x0502 ? VR_KEY_VRR : VR_KEY_MONITOR_TYPE;

    vr_saved plan[2];
    int nplan = 0, mismatch = 0;
    if (pf) {
        say("  profile: %s\n", pf->tested);
        /* another build of the same firmware version can move things: then the profile is not used, the finders are */
        const char *bad = rd(pf->table) != VR_KEY_FIRST ? "the settings table is not where the profile has it" : NULL;
        for (int i = 0; !bad && i < pf->npatch; i++) {
            const vr_patch *p = &pf->p[i];
            if (rd(p->stored - 4) != p->key)
                bad = "a key is not where the profile has it";
            else if (code_state(p) < 0)
                bad = "the code is not what the profile expects";
            plan[nplan].p = *p;
            plan[nplan].stored0 = plan[nplan].current0 = 0;
            nplan++;
        }
        if (bad) {
            mismatch = 1;
            say("  profile does not match this console (%s): %s\n", bad, CHECK ? "running the finders" : "using the finders instead");
            pf = NULL;
            nplan = 0;
        }
    }
    if (!pf) {
        if (!mismatch)
            say("  no profile for this firmware: %s\n", CHECK ? "running the finders" : "using the finders (untested firmware)");
        nplan = state_load(fw, plan, 2);
        for (int i = 0; i < nplan; i++)
            if (!state_sane(&plan[i].p, key)) {
                say("  " STATE " fails the sanity check, ignoring it\n");
                nplan = 0;
            } else if (rd(plan[i].p.stored - 4) != plan[i].p.key || code_state(&plan[i].p) < 0) {
                nplan = 0; /* stale (another firmware build?): find again */
            }
        if (nplan)
            say("  using what an earlier run found (" STATE ")\n");
    }

    if (CHECK || !nplan) {
        vr_setting s;
        vr_table t;
        const int rc = discover(key, 2, &s, &t);
        if (CHECK) {
            if (pf && !rc) {
                const vr_patch *p = &pf->p[0];
                const int same = p->key != key || (s.stored == p->stored && (!p->current || s.current == p->current) &&
                                                   p->patch_at >= s.patch_at && p->patch_at < s.patch_at + s.patch_len);
                say("  finders vs profile: %s\n", same ? "consistent" : "DIFFERENT (please report)");
            }
            for (int i = 0; i < nplan; i++) {
                const int st = code_state(&plan[i].p);
                say("  key %#x: code %s, stored %u, current %u\n", plan[i].p.key,
                    st == 1 ? "patched (VRR on)" : st == 0 ? "original" : "UNEXPECTED", rd(plan[i].p.stored),
                    plan[i].p.current ? rd(plan[i].p.current) : 0);
            }
            if (pf && pf->sink)
                monitor(pf->sink);
            int on_now = 0;
            for (int i = 0; i < nplan; i++)
                on_now |= code_state(&plan[i].p) == 1;
            const char *res = rc && on_now ? "VRR is on (the patch hides what the finders look for: check again after a reboot)"
                              : rc  ? "the finders FAILED: this firmware is not understood"
                                    : "the finders found everything: this firmware looks supported";
            say("  check: %s\n", res);
            say("\n== memory report\n");
            probe_dump(g_pid);
            say("\nprobe done; nothing was changed\n");
            notify("VRR probe: %s.\nNothing changed. Report: %s", rc && on_now ? "VRR is on" : rc ? "this firmware is not understood" : "this firmware looks supported", LOG);
            if (g_out)
                fclose(g_out);
            return rc ? 1 : 0;
        }
        if (rc) { say("  finders failed, NOTHING written\n"); notify("VRR: this firmware is not supported yet.\nNothing changed. Please send vrr-probe.elf and report it."); return 1; }
        plan[0].p = (vr_patch){s.key, s.value, s.patch_at, s.patch_len, {0}, {0}, s.stored, s.current};
        memcpy(plan[0].p.orig, s.orig, s.patch_len);
        memcpy(plan[0].p.patched, s.patched, s.patch_len);
        plan[0].stored0 = rd(s.stored);
        plan[0].current0 = rd(s.current);
        nplan = 1;
        if (state_save(fw, plan, nplan)) { say("  cannot write " STATE ", NOTHING written\n"); fail(); return 1; }
    }

    /* the monitor (known only with a profile) */
    mon_t mon = {-1, -1, 0, 0, 0, 0};
    if (pf && pf->sink)
        mon = monitor(pf->sink);
    const int fs = mon.fs, hdmi = mon.hdmi;
    if (fs == 0 && hdmi == 0) {
        say("  this display reports no VRR, NOTHING written\n");
        notify("VRR: this display reports no FreeSync or HDMI 2.1 VRR.\nTurn FreeSync on in the monitor's own menu and try again. "
               "Nothing changed.");
        return 1;
    }
    if (fw >= 0x0502 && fs == 0 && hdmi == 1) {
        say("  HDMI 2.1 VRR display: the system's own VRR setting works, NOTHING written for VRR\n");
        /* Sony's VRR, but LFC can still help (firmware without its own LFC) */
        const int lfc = lfc_begin();
        notify("VRR: this display has HDMI 2.1 VRR%s.\nUse Settings > Screen and Video > Video Output > VRR.", lfc ? " (+ LFC)" : "");
        resident(lfc, 0);
        if (g_out)
            fclose(g_out);
        return 0;
    }

    for (int i = 0; i < nplan; i++) {
        const vr_patch *p = &plan[i].p;
        say("  key %#x:\n", p->key);
        if (set_code(p, 1) || set_val("stored value", p->stored, p->value) ||
            (p->current && set_val("current value", p->current, p->value))) {
            fail();
            return 1;
        }
    }
    /* without the kernel flag (4.51) a game may only get VRR from its second launch */
    const int kflag_ok = !(pf && pf->kflag) || !set_kflag(pf->kflag, 7);

    /* a game that is already running keeps the video mode it opened with: it needs a restart to get VRR */
    char what[64] = "", name[48] = "";
    if (!pf)
        snprintf(what, sizeof what, " (untested firmware)");
    else {
        mon_name(&mon, name, sizeof name);
        if (name[0])
            snprintf(what, sizeof what, " (%s)", name);
    }
    const int lfc = lfc_begin();
    notify("VRR on%s%s.\n%s", what, lfc ? " + LFC" : "",
           kflag_ok ? "Launch your game (restart it if it's already running)."
                    : "Launch your game; if VRR is not active, restart the game once.");
    int watching = 0;
    if (pf && pf->sink) {
        uint8_t raw[MON_LEN];
        if (!mon_read(pf->sink, raw))
            watching = watch_start(pf->sink, raw);
    }
    resident(lfc, watching);
    if (g_out)
        fclose(g_out);
    return 0;
}
