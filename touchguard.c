/*
 * touchguard.c — ultra-optimized version, zero blocking in the event loop.
 *
 * v3.14 changes (universal pinch fix — see CHANGELOG.md):
 * - No more resync to the last slot in a frame. forward_frame() resyncs
 *   to the first slot in the frame and re-asserts the slot before every
 *   event whose slot changed, using the per-event slot stored when the
 *   event was read. Events with no SLOT selector of their own (legal in
 *   Type B, and common on many drivers) can no longer land on the
 *   wrong finger and make a pinch wander.
 * - An out-of-range SLOT value is ignored (previous slot kept), never
 *   clamped to slot 0.
 * - Stale / wake / log-flush work only runs between frames, never in
 *   the middle of one, so it cannot split a pinch with an extra SYN.
 * - emit() retries EINTR and a briefly-busy uinput (EAGAIN) instead
 *   of silently dropping the event.
 * - Excess fingers are suppressed per-slot, immediately, on the
 *   very first over-limit frame: only the newest excess slots are
 *   released, the first max_fingers keep passing, and suppression
 *   stays on until a finger actually lifts. The old all-or-nothing
 *   block (release everything, wait for a full lift) is gone.
 *   v3.14.2: v3.14 waited 2 frames before acting, and counted
 *   visible fingers *excluding* already-suppressed slots, so the
 *   count dropped back to the limit the frame after suppressing
 *   and the suppression cleared itself. The excess finger leaked
 *   through on touch-down (no new frame arrives while it is
 *   still), then flickered in and out while it moved. See
 *   CHANGELOG.md.
 * - v3.14.3: an excess finger is quarantined until IT lifts.
 *   v3.14.2 cleared every excess flag as soon as the raw count
 *   fell back to the limit, so when the kept finger lifted
 *   first, a still-down excess/ghost finger was promoted and
 *   its next move reached Android as a brand-new touch (its
 *   touch-down had been dropped, and raw BTN_TOUCH was still
 *   1 because the excess finger was physically down). Now
 *   admission is decided once, at touch-down: the first
 *   max_fingers are admitted, every later finger is excess
 *   for its whole contact. A new finger is admitted as soon
 *   as an admitted place is free, even while quarantined
 *   ghost fingers are still down -- the user's real touch
 *   must never wait for ghosts to lift. Existing admitted
 *   fingers keep passing, so a pinch is not killed.
 *   BTN_TOUCH on the
 *   virtual device is synthesised from admitted fingers
 *   only; the raw BTN_TOUCH is never forwarded.
 * - Type A panels (no ABS_MT_SLOT) no longer fail setup: the daemon
 *   translates SYN_MT_REPORT-delimited contacts to Type B slots on
 *   the virtual device. Best-effort only — see CHANGELOG.md.
 * - The daemon writes touchguard.pid and touchguard.status so the
 *   WebUI can tell it is running without depending on pgrep or on
 *   parsing /proc/<pid>/stat, which varies by ROM and toolbox.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>

/* Fallback module directory and scratch flags. Overridable at build time
 * (-DTG_MODDIR=... -DTG_TMPDIR=...) purely so the daemon can be exercised off
 * a phone; the defaults are the real paths and a normal build never sets them. */
#ifndef TG_MODDIR
#define TG_MODDIR "/data/adb/modules/touchguard"
#endif
#ifndef TG_TMPDIR
#define TG_TMPDIR "/data/local/tmp"
#endif

#define MAX_SLOTS 16
#define DEFAULT_MAX_FINGERS 2
#define DEFAULT_STALE_MS    30000
#define DEFAULT_STALE_PX    15
#define DEFAULT_TOP_ZONE_PCT      15
#define DEFAULT_TOP_ZONE_STALE_MS 1500
#define DEFAULT_WAKE_GRACE_MS     6000
#define DEFAULT_VERBOSE_LOG       0
#define DEFAULT_MAX_BLOCK_MS 4000
#define DEFAULT_STALE_PAUSE_S     3

/* Stuck-touch pause: when a touch is stuck for the configured time, the
 * filter stops itself for a few seconds and then starts again, instead of
 * only hiding that one touch. It exits with EXIT_PAUSE (EX_TEMPFAIL, "try
 * again shortly") so the supervisor can tell a deliberate pause from a
 * crash. Only the daemon stops: the touch panel itself is never reset, and
 * the screen is never touched. */
#define EXIT_PAUSE            75
#define PAUSE_BURST_MAX       3     /* at most this many pauses ...        */
#define PAUSE_BURST_WINDOW_S  60    /* ... per this many seconds           */

#define MAX_FINGERS_CONF "max_fingers.conf"
#define STALE_MS_CONF "stale_ms.conf"
#define STALE_PX_CONF "stale_px.conf"
#define TOP_ZONE_PCT_CONF "top_zone_pct.conf"
#define TOP_ZONE_STALE_MS_CONF "top_zone_stale_ms.conf"
#define WAKE_GRACE_MS_CONF "wake_grace_ms.conf"
#define VERBOSE_LOG_CONF "verbose_log.conf"
#define MAX_BLOCK_MS_CONF "max_block_ms.conf"
#define STALE_PAUSE_S_CONF "stale_pause_s.conf"
#define PAUSE_STATE_FILE  TG_TMPDIR "/touchguard_pause_state"
#define DISABLE_FLAG      TG_TMPDIR "/touchguard_disable"
#define PID_FILE          TG_TMPDIR "/touchguard.pid"
#define SUPERVISOR_PID_FILE TG_TMPDIR "/touchguard-supervisor.pid"
#define STATUS_FILE       "touchguard.status"
#define LOG_FILE          "touchguard.log"

/* Keep the trailing slash, including for /touchguard and ./touchguard.
 * A bare command name has no directory, so keep the module default. */
static char module_dir[PATH_MAX] = TG_MODDIR "/";

static void set_module_dir(const char *program) {
    const char *slash = strrchr(program, '/');
    if (!slash) return;
    size_t len = (size_t)(slash - program) + 1;
    if (len >= sizeof(module_dir)) return;
    memcpy(module_dir, program, len);
    module_dir[len] = '\0';
}

static int module_path(char path[PATH_MAX], const char *name) {
    int len = snprintf(path, PATH_MAX, "%s%s", module_dir, name);
    if (len >= 0 && len < PATH_MAX) return 1;
    errno = ENAMETOOLONG;
    return 0;
}

static FILE *open_module_file(const char *name, const char *mode) {
    char path[PATH_MAX];
    return module_path(path, name) ? fopen(path, mode) : NULL;
}

/* Excess fingers are suppressed on the first over-limit frame.
 * No hysteresis: a one-frame ghost that appears above the limit
 * is exactly what should be released, and the fingers that were
 * already down (the oldest) are never the ones suppressed, so a
 * real gesture is not interrupted. Waiting even one frame leaks
 * the touch-down itself, because a still finger sends no further
 * frame to trigger the suppression later. */

/* Fast circular log buffer — no blocking I/O in the event loop */
#define LOG_RING_SIZE 32768
static char log_ring[LOG_RING_SIZE];
static int log_head = 0;  /* where to write next */
static long long last_log_flush = 0;  /* last time we flushed to disk */
static FILE *log_fp = NULL;

static int real_fd = -1;
static int ui_fd = -1;
static volatile sig_atomic_t running = 1;

static void handle_signal(int sig) {
    (void)sig;
    running = 0;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}

static int read_int_config(const char *name, int def, int lo, int hi) {
    FILE *f = open_module_file(name, "r");
    if (!f) return def;
    int v = 0;
    int ok = (fscanf(f, "%d", &v) == 1);
    fclose(f);
    if (!ok || v < lo || v > hi) return def;
    return v;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* Screen-state detection, for the wake-stall watchdog below. Different
 * kernels expose backlight brightness under different sysfs paths, so try
 * the common ones and use whichever is actually readable. If none work,
 * the watchdog simply can't run -- everything else still functions
 * exactly as before, this is purely additive. */
static const char *BACKLIGHT_CANDIDATES[] = {
    "/sys/class/backlight/panel0-backlight/brightness",
    "/sys/class/backlight/panel0/brightness",
    "/sys/class/leds/lcd-backlight/brightness",
    "/sys/class/backlight/backlight/brightness",
    NULL
};

static int probe_backlight_path(char *out, size_t out_size) {
    for (int i = 0; BACKLIGHT_CANDIDATES[i] != NULL; i++) {
        FILE *f = fopen(BACKLIGHT_CANDIDATES[i], "r");
        if (!f) continue;
        int v;
        int ok = (fscanf(f, "%d", &v) == 1);
        fclose(f);
        if (ok) {
            strncpy(out, BACKLIGHT_CANDIDATES[i], out_size - 1);
            out[out_size - 1] = '\0';
            return 1;
        }
    }
    return 0;
}

/* Returns 1 if screen appears on, 0 if off, -1 if the read failed (in
 * which case the caller should just skip this check, not treat it as a
 * state change). */
static int read_screen_on(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int v;
    int ok = (fscanf(f, "%d", &v) == 1);
    fclose(f);
    if (!ok) return -1;
    return v > 0 ? 1 : 0;
}

/* The virtual device's current slot, as far as we know. -1 means
 * unknown: the next forward must emit an explicit SLOT first. Kept
 * here (not in main) so every helper that emits a SLOT event —
 * forward_frame, stale-hide, excess release — can keep it in sync. */
static int virtual_slot = -1;
/* Virtual BTN_TOUCH state. Synthesised from admitted fingers
 * only (v3.14.3): the raw BTN_TOUCH stays 1 while any excess
 * finger is physically down, even after every admitted finger
 * has lifted, which made Android treat the next excess move
 * as a live touch. */
static int virtual_btn = 0;

/* Write one event, retrying EINTR and a briefly-busy uinput. The old
 * code silently dropped the event on the first EAGAIN, which is
 * exactly what made a fast pinch lose a move and jump. A few short
 * POLLOUT waits are still far cheaper than a lost finger. */
void emit_raw(int fd, struct input_event *e) {
    int tries = 0;
    for (;;) {
        ssize_t r = write(fd, e, sizeof(*e));
        if (r == (ssize_t)sizeof(*e)) return;
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN && tries < 5) {
            struct pollfd pfd;
            pfd.fd = fd; pfd.events = POLLOUT; pfd.revents = 0;
            (void)poll(&pfd, 1, 2);
            tries++;
            continue;
        }
        return; /* give up after retries: dropping one event is bad, stalling forever is worse */
    }
}

static void emit(int fd, struct input_event *e) {
    emit_raw(fd, e);
    if (e->type == EV_ABS && e->code == ABS_MT_SLOT) virtual_slot = e->value;
}

/* Fast log to the ring buffer — no disk I/O here, ever, even on wrap.
 * A burst that fills the ring faster than the 10s timer flushes it will
 * lose its oldest buffered lines to being overwritten -- that's the
 * correct tradeoff: losing some diagnostic text beats blocking real-time
 * input processing on disk I/O during the exact moment it's under most
 * load. (v2.8's verbose mode could hit this ring size in ~290 lines of
 * touch chatter; the old code called fflush() synchronously right here
 * when that happened -- a real stall inside the hot path. Fixed in v3.0.) */
static void log_ring_write(const char *msg) {
    int len = strlen(msg);
    if (len == 0) return;
    if (len >= LOG_RING_SIZE) len = LOG_RING_SIZE - 1; /* never happens in practice, just safe */

    int remaining = LOG_RING_SIZE - log_head;
    if (len > remaining) {
        log_head = 0;
        remaining = LOG_RING_SIZE;
    }

    memcpy(log_ring + log_head, msg, len);
    log_head += len;
}

static void log_flush_if_needed(void) {
    long long now = now_ms();
    /* Flush every 10 seconds or when wrapping happens */
    if (log_fp && (log_head > 0) && (now - last_log_flush >= 10000)) {
        fwrite(log_ring, 1, log_head, log_fp);
        fflush(log_fp);
        log_head = 0;
        last_log_flush = now;
    }
}

static void log_flush_now(void) {
    if (log_fp && log_head > 0) {
        fwrite(log_ring, 1, log_head, log_fp);
        fflush(log_fp);
        log_head = 0;
        last_log_flush = now_ms();
    }
}

static void write_status_file(const char *event_dev, int max_fingers) {
    FILE *f = open_module_file(STATUS_FILE, "w");
    if (!f) return;
    fprintf(f, "pid=%d\nevent=%s\nmax_fingers=%d\nstarted=%lld\n",
            (int)getpid(), event_dev ? event_dev : "",
            max_fingers, (long long)time(NULL));
    fclose(f);
}

static void remove_status_files(void) {
    char path[PATH_MAX];
    unlink(PID_FILE);
    if (module_path(path, STATUS_FILE)) unlink(path);
    virtual_slot = -1;
    virtual_btn = 0;
}

static void do_cleanup(void) {
    /* Flush any pending log before cleanup */
    log_flush_now();
    if (log_fp) { fclose(log_fp); log_fp = NULL; }
    remove_status_files();
    
    if (real_fd >= 0) {
        ioctl(real_fd, EVIOCGRAB, 0);
        close(real_fd);
        real_fd = -1;
    }
    if (ui_fd >= 0) {
        ioctl(ui_fd, UI_DEV_DESTROY);
        close(ui_fd);
        ui_fd = -1;
    }
}

/* Flap guard for the stuck-touch pause. A pause hands the touchscreen back to
 * Android for a few seconds, which is fine now and then but defeats the point
 * of the filter if it repeats: a ghost that keeps coming back would keep the
 * filter switched off most of the time. So at most PAUSE_BURST_MAX pauses are
 * allowed per PAUSE_BURST_WINDOW_S seconds; beyond that the stuck touch is
 * only hidden, as before, until the window clears. Every pause is a fresh
 * process, so the history lives in a small file. Timestamps are monotonic
 * seconds, which means entries left over from before a reboot look like they
 * are in the future and are discarded rather than trusted. If the file can't
 * be read or written the guard degrades to "allow", never to "block". */
static int pause_allowed(const char *path, long long now_s) {
    long long keep[PAUSE_BURST_MAX + 1];
    int n = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        long long v;
        while (fscanf(f, "%lld", &v) == 1) {
            if (v <= now_s && now_s - v < PAUSE_BURST_WINDOW_S && n < PAUSE_BURST_MAX) keep[n++] = v;
        }
        fclose(f);
    }
    if (n >= PAUSE_BURST_MAX) return 0;
    keep[n++] = now_s;
    f = fopen(path, "w");
    if (f) {
        for (int i = 0; i < n; i++) fprintf(f, "%lld\n", keep[i]);
        fclose(f);
    }
    return 1;
}

/* Returns 1 and fills *out_has_slot when the real panel has ABS_MT_SLOT
 * (Type B). Returns 1 with *out_has_slot = 0 for a Type A panel: the
 * virtual device still advertises SLOT (Type B), and the main loop
 * translates SYN_MT_REPORT-delimited Type A contacts into slots.
 * Returns 0 only when the panel has no MT position axes at all, which
 * is not a touchscreen this filter can use. */
static int setup_uinput(int real, int ui, int *out_has_slot) {
    struct uinput_user_dev uidev;
    struct input_absinfo abs_x, abs_y, abs_slot, abs_track, abs_press, abs_major;
    int has_pressure = ioctl(real, EVIOCGABS(ABS_MT_PRESSURE), &abs_press) >= 0;
    int has_major    = ioctl(real, EVIOCGABS(ABS_MT_TOUCH_MAJOR), &abs_major) >= 0;
    int has_slot = ioctl(real, EVIOCGABS(ABS_MT_SLOT), &abs_slot) >= 0;
    int has_track = ioctl(real, EVIOCGABS(ABS_MT_TRACKING_ID), &abs_track) >= 0;

    if (ioctl(real, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) < 0) return 0;
    if (ioctl(real, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) < 0) return 0;
    if (!has_slot) {
        /* Type A: no slot axis to copy. Advertise 0..9, which covers
         * every Type A panel in practice; the loop assigns contacts
         * to slots 0, 1, 2, ... in SYN_MT_REPORT order. */
        memset(&abs_slot, 0, sizeof(abs_slot));
        abs_slot.minimum = 0; abs_slot.maximum = 9;
    }
    if (!has_track) {
        memset(&abs_track, 0, sizeof(abs_track));
        abs_track.minimum = 0; abs_track.maximum = 65535;
    }
    if (out_has_slot) *out_has_slot = has_slot;

    ioctl(ui, UI_SET_EVBIT, EV_SYN);
    ioctl(ui, UI_SET_EVBIT, EV_ABS);
    ioctl(ui, UI_SET_EVBIT, EV_KEY);
    ioctl(ui, UI_SET_KEYBIT, BTN_TOUCH);

    ioctl(ui, UI_SET_ABSBIT, ABS_MT_SLOT);
    ioctl(ui, UI_SET_ABSBIT, ABS_MT_TRACKING_ID);
    ioctl(ui, UI_SET_ABSBIT, ABS_MT_POSITION_X);
    ioctl(ui, UI_SET_ABSBIT, ABS_MT_POSITION_Y);
    if (has_pressure) ioctl(ui, UI_SET_ABSBIT, ABS_MT_PRESSURE);
    if (has_major)    ioctl(ui, UI_SET_ABSBIT, ABS_MT_TOUCH_MAJOR);

#ifdef INPUT_PROP_DIRECT
    ioctl(ui, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
#endif

    memset(&uidev, 0, sizeof(uidev));
    strncpy(uidev.name, "TouchGuard Virtual Touchscreen", UINPUT_MAX_NAME_SIZE - 1);
    uidev.id.bustype = BUS_VIRTUAL;
    uidev.id.vendor  = 0x1234;
    uidev.id.product = 0x5678;
    uidev.id.version = 1;

    uidev.absmin[ABS_MT_SLOT] = abs_slot.minimum;
    uidev.absmax[ABS_MT_SLOT] = abs_slot.maximum;
    uidev.absmin[ABS_MT_TRACKING_ID] = abs_track.minimum;
    uidev.absmax[ABS_MT_TRACKING_ID] = abs_track.maximum;
    uidev.absmin[ABS_MT_POSITION_X] = abs_x.minimum;
    uidev.absmax[ABS_MT_POSITION_X] = abs_x.maximum;
    uidev.absmin[ABS_MT_POSITION_Y] = abs_y.minimum;
    uidev.absmax[ABS_MT_POSITION_Y] = abs_y.maximum;
    if (has_pressure) {
        uidev.absmin[ABS_MT_PRESSURE] = abs_press.minimum;
        uidev.absmax[ABS_MT_PRESSURE] = abs_press.maximum;
    }
    if (has_major) {
        uidev.absmin[ABS_MT_TOUCH_MAJOR] = abs_major.minimum;
        uidev.absmax[ABS_MT_TOUCH_MAJOR] = abs_major.maximum;
    }

    if (write(ui, &uidev, sizeof(uidev)) < 0) return 0;
    if (ioctl(ui, UI_DEV_CREATE) < 0) return 0;

    return 1;
}

static int count_visible(int slot_active[MAX_SLOTS], int slot_suppressed[MAX_SLOTS]) {
    int c = 0;
    for (int s = 0; s < MAX_SLOTS; s++) {
        if (slot_active[s] && !slot_suppressed[s]) c++;
    }
    return c;
}

/* Fingers Android is actually being shown: admitted at touch-down
 * and not stale-hidden since. Excess/quarantined fingers never
 * count here, however long they stay down. */
static int count_admitted(int slot_active[MAX_SLOTS], int slot_admitted[MAX_SLOTS],
                          int slot_suppressed[MAX_SLOTS]) {
    int c = 0;
    for (int s = 0; s < MAX_SLOTS; s++) {
        if (slot_active[s] && slot_admitted[s] && !slot_suppressed[s]) c++;
    }
    return c;
}

/* Emit BTN_TOUCH on the virtual device iff the admitted-finger
 * count says it changed. No SYN here: the caller is either inside
 * a frame (forward_frame emits the frame SYN right after) or
 * emits its own SYN immediately after calling this. */
static void emit_btn_touch(int ui, int admitted_count) {
    int want = admitted_count > 0 ? 1 : 0;
    if (want == virtual_btn) return;
    struct input_event btn;
    memset(&btn, 0, sizeof(btn));
    btn.type = EV_KEY; btn.code = BTN_TOUCH; btn.value = want;
    emit(ui, &btn);
    virtual_btn = want;
}

/* Admission control, decided once per contact at touch-down.
 *
 * Called once per SYN frame, before the frame is forwarded.
 * The first max_fingers contacts are admitted and keep passing
 * for their whole contact. Every contact that arrives while
 * the limit is already admitted is quarantined as excess for
 * ITS WHOLE CONTACT: it is never promoted when an admitted
 * finger lifts. But a NEW contact is admitted as soon as an
 * admitted place is free, even while quarantined ghost
 * contacts are still down -- the user's real touch must never
 * be blocked waiting for ghosts to lift. The quarantined
 * contacts stay dropped the whole time; only the new contact
 * passes.
 *
 * v3.14.2 instead re-decided from scratch every frame and
 * cleared all excess flags once the raw count fell back to
 * the limit. So at limit 1: real finger down, ghost fingers
 * blocked; real finger lifted first; the still-down ghost
 * became the "1 allowed finger", its touch-down had already
 * been dropped and raw BTN_TOUCH was still 1, so its next
 * move landed in Android as a new touch -- and the next new
 * finger during the burst was admitted the same way. Touches
 * kept coming and going with no real finger on the screen.
 *
 * Existing admitted fingers are never disturbed by a burst,
 * so a 2-finger pinch at limit 2 survives a 3rd ghost finger,
 * and if one pinch finger lifts, a new real finger can take
 * its place while the ghost stays quarantined. The synthetic
 * releases are emitted without a SYN -- forward_frame()
 * emits the frame's own SYN_REPORT right after, so a gesture
 * is never split. Returns 1 while any excess contact is down
 * (for the failsafe timer), 0 otherwise. */
static int suppress_excess(int ui, int slot_active[MAX_SLOTS], int slot_suppressed[MAX_SLOTS],
                           int slot_excess[MAX_SLOTS], int slot_admitted[MAX_SLOTS],
                           long long slot_seq[MAX_SLOTS],
                           int max_fingers, int *suppressing, long long *suppress_since_ms) {
    int visible_raw = count_visible(slot_active, slot_suppressed);

    /* A contact that has lifted loses its admission/quarantine
     * here as well as at the release event itself, so a reused
     * slot number is never born admitted or born quarantined.
     * This is per-slot only: other still-down excess contacts
     * keep their quarantine. */
    for (int s = 0; s < MAX_SLOTS; s++) {
        if (!slot_active[s]) { slot_admitted[s] = 0; slot_excess[s] = 0; }
    }

    /* Admission is by admitted places only, never by raw
     * visible count: quarantined ghosts still down do not
     * block a new real finger from taking a free place. */
    int admitted = count_admitted(slot_active, slot_admitted, slot_suppressed);

    /* New contacts this frame, in arrival order (slot_seq is
     * assigned when the touch-down event is read, so contacts
     * that land in the same frame keep their real order). */
    int order[MAX_SLOTS];
    int n = 0;
    for (int s = 0; s < MAX_SLOTS; s++)
        if (slot_active[s] && !slot_admitted[s] && !slot_excess[s] && !slot_suppressed[s])
            order[n++] = s;
    for (int i = 1; i < n; i++) {
        int k = order[i], j = i - 1;
        while (j >= 0 && slot_seq[order[j]] > slot_seq[k]) { order[j + 1] = order[j]; j--; }
        order[j + 1] = k;
    }

    for (int i = 0; i < n; i++) {
        int s = order[i];
        if (admitted < max_fingers) {
            slot_admitted[s] = 1;
            admitted++;
            continue;
        }
        slot_excess[s] = 1;
        char buf[160];
        snprintf(buf, sizeof(buf), "slot %d suppressed as excess finger (%d visible, max %d)\n",
                 s, visible_raw, max_fingers);
        log_ring_write(buf);
        struct input_event sel, rel;
        memset(&sel, 0, sizeof(sel));
        memset(&rel, 0, sizeof(rel));
        sel.type = EV_ABS; sel.code = ABS_MT_SLOT; sel.value = s;
        rel.type = EV_ABS; rel.code = ABS_MT_TRACKING_ID; rel.value = -1;
        emit(ui, &sel);
        emit(ui, &rel);
    }

    int any_excess = 0;
    for (int s = 0; s < MAX_SLOTS; s++)
        if (slot_active[s] && slot_excess[s]) any_excess = 1;
    if (any_excess && !*suppressing) *suppress_since_ms = now_ms();
    if (!any_excess) *suppress_since_ms = 0;
    *suppressing = any_excess;
    return any_excess;
}

static int is_per_slot_abs(unsigned short code) {
    return code >= ABS_MT_SLOT && code <= ABS_MT_TOOL_Y;
}

/* Forward one complete SYN frame to the virtual device.
 *
 * v3.13 bug, fixed here: it emitted ABS_MT_SLOT = cur_slot — the LAST
 * slot in the frame — before forwarding anything. Any event in the
 * frame with no SLOT selector of its own (legal in Type B, and what
 * many drivers do when the slot has not changed) was then applied to
 * that last slot, so two pinch fingers swapped and the zoom wandered.
 * This version resyncs to frame_slot[0] and re-asserts the slot
 * before every per-slot event whose slot changed, using the slot
 * recorded when the event was read. Global events (SYN_REPORT,
 * BTN_TOUCH) are forwarded as-is, with no slot change. Events for
 * suppressed slots are dropped, except their TRACKING_ID -1 release,
 * which must still reach Android so a suppressed finger that lifts
 * does not look stuck — that release is forwarded, then the slot is
 * no longer suppressed. */
static void forward_frame(int ui, struct input_event *buf, int *slots, int len,
                          int slot_active[MAX_SLOTS], int slot_admitted[MAX_SLOTS],
                          int slot_suppressed[MAX_SLOTS], int slot_excess[MAX_SLOTS],
                          int verbose_log) {
    /* BTN_TOUCH is synthesised from admitted fingers only, in
     * this same frame (the frame SYN below closes it). The raw
     * BTN_TOUCH is dropped in the loop: it stays 1 while an
     * excess finger is physically down, long after the last
     * admitted finger lifted. */
    emit_btn_touch(ui, count_admitted(slot_active, slot_admitted, slot_suppressed));
    int syn_sent = 0;
    for (int i = 0; i < len; i++) {
        struct input_event *e = &buf[i];
        int s = slots[i];
        if (e->type == EV_SYN && e->code == SYN_REPORT) {
            emit(ui, e);
            syn_sent = 1;
            continue;
        }
        if (e->type == EV_KEY && e->code == BTN_TOUCH) continue; /* synthesised above */
        if (e->type == EV_ABS && s >= 0 && s < MAX_SLOTS &&
            (slot_suppressed[s] || slot_excess[s])) {
            /* A suppressed slot's release still goes through, so the
             * finger lifting does not wedge Android. */
            if (!(e->type == EV_ABS && e->code == ABS_MT_TRACKING_ID && e->value == -1))
                continue;
        }
        if (e->type == EV_ABS && is_per_slot_abs(e->code)) {
            if (s >= 0 && s < MAX_SLOTS && s != virtual_slot) {
                struct input_event sel;
                memset(&sel, 0, sizeof(sel));
                sel.type = EV_ABS; sel.code = ABS_MT_SLOT; sel.value = s;
                emit(ui, &sel);
            }
            if (e->code == ABS_MT_SLOT) continue; /* already emitted above; avoid a duplicate */
        }
        if (verbose_log && e->type == EV_ABS &&
            e->code == ABS_MT_TRACKING_ID && e->value == -1) {
            char vb[64];
            snprintf(vb, sizeof(vb), "[v] virtual release: slot %d (forwarded)\n", s);
            log_ring_write(vb);
        }
        emit(ui, e);
    }
    if (!syn_sent) {
        struct input_event syn;
        memset(&syn, 0, sizeof(syn));
        syn.type = EV_SYN; syn.code = SYN_REPORT; syn.value = 0;
        emit(ui, &syn);
    }
}

static int check_stale_slots(int ui, int slot_active[MAX_SLOTS], int slot_admitted[MAX_SLOTS],
                               int slot_suppressed[MAX_SLOTS],
                               long long slot_start_ms[MAX_SLOTS],
                               int slot_start_x[MAX_SLOTS], int slot_start_y[MAX_SLOTS],
                               int slot_cur_x[MAX_SLOTS], int slot_cur_y[MAX_SLOTS],
                               int slot_in_top_zone[MAX_SLOTS],
                               long long stale_ms, int stale_px, long long top_zone_stale_ms,
                               int verbose_log) {
    long long t = now_ms();
    int hidden = 0;
    for (int s = 0; s < MAX_SLOTS; s++) {
        /* Only admitted fingers can go stale. An excess finger is
         * already quarantined; stale-hiding it too would count as
         * a stuck touch and trigger the pause-restart, handing
         * the panel back to Android in the middle of a burst. */
        if (!slot_active[s] || !slot_admitted[s] || slot_suppressed[s]) continue;
        if (slot_start_x[s] == INT_MIN) continue;

        /* A contact that started in the configured top region (notification
         * shade / status bar area) gets a much shorter leash. A real
         * interaction up there is almost always a quick tap or swipe, not a
         * long motionless hold -- so this doesn't meaningfully affect
         * genuine use, but lets a ghost that likes to show up there get
         * caught in ~1-2s instead of sharing the full press-and-hold
         * allowance the rest of the screen gets. */
        long long applicable_stale_ms = (slot_in_top_zone[s] == 1) ? top_zone_stale_ms : stale_ms;

        long long age = t - slot_start_ms[s];
        if (age < applicable_stale_ms) continue;

        int dx = slot_cur_x[s] - slot_start_x[s];
        int dy = slot_cur_y[s] - slot_start_y[s];
        if (dx < 0) dx = -dx;
        if (dy < 0) dy = -dy;
        if (dx > stale_px || dy > stale_px) continue;

        /* Stale detected — log to ring, hide it */
        char buf[160];
        snprintf(buf, sizeof(buf), "slot %d stale after %lldms with no movement%s, hiding it\n",
                 s, age, slot_in_top_zone[s] == 1 ? " (top zone)" : "");
        log_ring_write(buf);
        if (verbose_log) {
            char vb[64];
            snprintf(vb, sizeof(vb), "[v] virtual release: slot %d (stale-hide)\n", s);
            log_ring_write(vb);
        }

        struct input_event sel, rel;
        memset(&sel, 0, sizeof(sel));
        memset(&rel, 0, sizeof(rel));
        sel.type = EV_ABS; sel.code = ABS_MT_SLOT; sel.value = s;
        rel.type = EV_ABS; rel.code = ABS_MT_TRACKING_ID; rel.value = -1;
        emit(ui, &sel);
        emit(ui, &rel);
        slot_suppressed[s] = 1;
        slot_admitted[s] = 0;
        hidden++;

        emit_btn_touch(ui, count_admitted(slot_active, slot_admitted, slot_suppressed));
        {
            struct input_event syn;
            memset(&syn, 0, sizeof(syn));
            syn.type = EV_SYN; syn.code = SYN_REPORT; syn.value = 0;
            emit(ui, &syn);
        }
    }
    return hidden;
}

static void force_clear_if_stuck(int ui, int slot_active[MAX_SLOTS], int slot_admitted[MAX_SLOTS],
                                  int slot_suppressed[MAX_SLOTS], int slot_excess[MAX_SLOTS],
                                  int *suppressing, long long suppress_since_ms,
                                  long long max_block_ms) {
    if (!*suppressing) return;
    if (now_ms() - suppress_since_ms < max_block_ms) return;

    char buf[128];
    snprintf(buf, sizeof(buf), "blocked for over %lldms, forcing clear as a failsafe\n", max_block_ms);
    log_ring_write(buf);

    /* Excess contacts have been quarantined for the full
     * failsafe window (measured from when the burst began,
     * not from the latest excess finger). Convert them to
     * stale-hidden: they stay dropped until they themselves
     * lift, but they no longer count as an active burst.
     * Admitted fingers are NEVER touched here -- a real finger
     * the user is holding must not be cut off because a ghost
     * is stuck down beside it. Excess contacts were already
     * released on the virtual device when quarantined, so no
     * release or BTN change is emitted. */
    (void)ui; (void)slot_admitted;
    for (int s = 0; s < MAX_SLOTS; s++) {
        if (slot_active[s] && slot_excess[s]) {
            slot_suppressed[s] = 1;
            slot_excess[s] = 0;
        }
    }
    *suppressing = 0;
}

#ifndef TG_UNIT_TEST
int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s /dev/input/eventN  [features: stuck-touch-pause universal-pinch-fix excess-immediate excess-quarantine]\n", argv[0]);
        return 1;
    }

    set_module_dir(argv[0]);
    install_signal_handlers();

    real_fd = open(argv[1], O_RDONLY);
    if (real_fd < 0) {
        fprintf(stderr, "cannot open %s: %s\n", argv[1], strerror(errno));
        return 1;
    }

    ui_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (ui_fd < 0) {
        fprintf(stderr, "cannot open /dev/uinput: %s\n", strerror(errno));
        close(real_fd);
        return 1;
    }

    int has_slot = 1;
    if (!setup_uinput(real_fd, ui_fd, &has_slot)) {
        fprintf(stderr, "uinput setup failed: %s\n", strerror(errno));
        do_cleanup();
        return 1;
    }

    if (ioctl(real_fd, EVIOCGRAB, 1) < 0) {
        fprintf(stderr, "EVIOCGRAB failed: %s\n", strerror(errno));
        do_cleanup();
        return 1;
    }

    usleep(200000);

    /* Open log file for ring buffer flush */
    log_fp = open_module_file(LOG_FILE, "a");
    if (!log_fp) {
        fprintf(stderr, "cannot open log: %s\n", strerror(errno));
        do_cleanup();
        return 1;
    }

    int max_fingers = read_int_config(MAX_FINGERS_CONF, DEFAULT_MAX_FINGERS, 1, 9);
    long long stale_ms = (long long)read_int_config(STALE_MS_CONF, DEFAULT_STALE_MS, 500, 120000);
    int stale_px = read_int_config(STALE_PX_CONF, DEFAULT_STALE_PX, 0, 500);
    long long max_block_ms = (long long)read_int_config(MAX_BLOCK_MS_CONF, DEFAULT_MAX_BLOCK_MS, 500, 30000);
    int top_zone_pct = read_int_config(TOP_ZONE_PCT_CONF, DEFAULT_TOP_ZONE_PCT, 0, 100);
    long long top_zone_stale_ms = (long long)read_int_config(TOP_ZONE_STALE_MS_CONF, DEFAULT_TOP_ZONE_STALE_MS, 200, 60000);
    long long wake_grace_ms = (long long)read_int_config(WAKE_GRACE_MS_CONF, DEFAULT_WAKE_GRACE_MS, 500, 60000);
    int verbose_log = read_int_config(VERBOSE_LOG_CONF, DEFAULT_VERBOSE_LOG, 0, 1);
    int stale_pause_s = read_int_config(STALE_PAUSE_S_CONF, DEFAULT_STALE_PAUSE_S, 0, 30);
    char pause_desc[24];
    if (stale_pause_s > 0) snprintf(pause_desc, sizeof(pause_desc), "%ds", stale_pause_s);
    else snprintf(pause_desc, sizeof(pause_desc), "off");

    char backlight_path[256];
    int have_backlight = probe_backlight_path(backlight_path, sizeof(backlight_path));
    int screen_on_state = 1;      /* assume on at startup, avoid a false trigger immediately */
    int watching_for_wake_stall = 0;
    long long screen_on_since_ms = 0;
    long long last_backlight_check = 0;
    if (have_backlight) {
        int v = read_screen_on(backlight_path);
        if (v >= 0) screen_on_state = v;
    }

    /* Work out where "top zone" ends in the panel's own raw coordinate
     * space (not pixels -- these don't always match screen resolution
     * 1:1), so this scales correctly regardless of panel/resolution. */
    struct input_absinfo abs_y_range;
    int top_zone_y_max = INT_MIN; /* if the query fails, nothing qualifies -- feature just no-ops */
    if (ioctl(real_fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y_range) == 0) {
        top_zone_y_max = abs_y_range.minimum +
            (int)(((long long)(abs_y_range.maximum - abs_y_range.minimum) * top_zone_pct) / 100);
    }

    fprintf(stderr, "touchguard active on %s: max %d finger%s, stale timeout %lldms/%dpx, "
            "top-zone timeout %lldms (top %d%%), block failsafe %lldms, wake watchdog %s, stuck-touch pause %s, protocol %s\n",
            argv[1], max_fingers, max_fingers == 1 ? "" : "s", stale_ms, stale_px,
            top_zone_stale_ms, top_zone_pct, max_block_ms,
            have_backlight ? "active" : "unavailable (no backlight path found)", pause_desc,
            has_slot ? "B" : "A (translated to B)");

    /* Pid + status files: the WebUI reads these instead of depending
     * on pgrep / /proc/<pid>/stat, which differ by ROM and toolbox.
     * Written only after grab + uinput + log are all up, so a stale
     * file can never claim a half-started daemon is running. */
    {
        FILE *pf = fopen(PID_FILE, "w");
        if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
    }
    write_status_file(argv[1], max_fingers);

    int slot_active[MAX_SLOTS], slot_suppressed[MAX_SLOTS], slot_excess[MAX_SLOTS], slot_in_top_zone[MAX_SLOTS];
    int slot_admitted[MAX_SLOTS];
    int slot_tracking_id[MAX_SLOTS];
    long long slot_seq[MAX_SLOTS];
    long long next_slot_seq = 1;
    long long slot_start_ms[MAX_SLOTS];
    int slot_start_x[MAX_SLOTS], slot_start_y[MAX_SLOTS];
    int slot_cur_x[MAX_SLOTS], slot_cur_y[MAX_SLOTS];
    memset(slot_active, 0, sizeof(slot_active));
    memset(slot_suppressed, 0, sizeof(slot_suppressed));
    memset(slot_excess, 0, sizeof(slot_excess));
    memset(slot_admitted, 0, sizeof(slot_admitted));
    memset(slot_seq, 0, sizeof(slot_seq));
    for (int s = 0; s < MAX_SLOTS; s++) slot_tracking_id[s] = -1;
    memset(slot_in_top_zone, 0, sizeof(slot_in_top_zone));
    for (int s = 0; s < MAX_SLOTS; s++) {
        slot_start_ms[s] = 0;
        slot_start_x[s] = slot_start_y[s] = INT_MIN;
        slot_cur_x[s] = slot_cur_y[s] = 0;
    }

    int cur_slot = 0;
    /* Per-slot excess suppression (v3.14, fixed in v3.14.2),
     * replacing the old all-or-nothing `blocked` flag.
     * suppressing = excess slots are currently hidden.
     * v3.14.2: no hysteresis counter — suppression is immediate
     * on the first over-limit frame, and stays on until a finger
     * lifts (see suppress_excess()). */
    int suppressing = 0;
    long long suppress_since_ms = 0;
    /* Type A translation state: slot assigned to the contact being
     * reported in the current frame, advancing on SYN_MT_REPORT. */
    int type_a_slot = 0;
    int type_a_seen_contact = 0;
    int event_count = 0;  /* for lazy stale checking */
    long long last_stale_check = now_ms();
    long long last_real_event_ms = now_ms();

    struct input_event ev;
    struct input_event frame_buf[512];
    int frame_slot[512];
    int frame_len = 0;

    /* One read() syscall pulls whatever's actually queued (up to 64
     * events) instead of one syscall per event. Real events still get
     * processed one at a time, identically to before -- this only cuts
     * syscall count, which matters specifically during a high-rate burst
     * (a genuine ghost-touch episode), not during ordinary single/double
     * finger use where events are already sparse. */
    struct input_event read_batch[64];
    int read_batch_count = 0;
    int read_batch_pos = 0;

    struct pollfd pfd;
    pfd.fd = real_fd;
    pfd.events = POLLIN;

    int pause_exit = 0;   /* set when the loop ends because a stuck touch asked for a pause */

    while (running) {
        if (access(DISABLE_FLAG, F_OK) == 0) {
            fprintf(stderr, "disable flag present, exiting cleanly\n");
            break;
        }

        /* v3.14: stale / wake / log-flush work only runs BETWEEN frames
         * (frame_len == 0). The old code ran it at the top of the loop
         * even with a half-read frame buffered, and check_stale_slots()
         * emits its own SYN_REPORT — so a pinch was split in two, and
         * the two halves reached Android as separate gestures. A pinch
         * also hits 100 events in under a second, so the old check
         * fired mid-pinch on every device, not just on one driver. */
        int between_frames = (frame_len == 0);

        /* Lazy stale check: every 100 events or every 5 seconds */
        long long now = now_ms();
        if (between_frames && (event_count >= 100 || (now - last_stale_check >= 5000))) {
            int newly_hidden = check_stale_slots(ui_fd, slot_active, slot_admitted, slot_suppressed, slot_start_ms,
                               slot_start_x, slot_start_y, slot_cur_x, slot_cur_y,
                               slot_in_top_zone, stale_ms, stale_px, top_zone_stale_ms, verbose_log);
            force_clear_if_stuck(ui_fd, slot_active, slot_admitted, slot_suppressed, slot_excess,
                                 &suppressing, suppress_since_ms, max_block_ms);

            /* A touch was stuck for its configured time: stop the filter for a
             * few seconds and start it again. The same shape as the wake
             * watchdog below: leave through the normal cleanup path (which
             * releases the grab and destroys the virtual device) and let the
             * supervisor bring up a fresh instance after the pause, rather
             * than trying to re-initialise in place. */
            if (newly_hidden > 0 && stale_pause_s > 0) {
                if (pause_allowed(PAUSE_STATE_FILE, now_ms() / 1000)) {
                    log_flush_now();   /* keep the log in order: the "hiding it" line first */
                    fprintf(stderr, "stuck touch: stopping the filter for %ds, then it restarts by itself\n", stale_pause_s);
                    pause_exit = 1;
                    break;
                } else {
                    char pb[160];
                    snprintf(pb, sizeof(pb), "stuck touch again, but the filter already paused %d times in the last %d s, so it only hides the touch this time\n",
                             PAUSE_BURST_MAX, PAUSE_BURST_WINDOW_S);
                    log_ring_write(pb);
                }
            }
            event_count = 0;
            last_stale_check = now;
        }

        /* Wake-stall watchdog: checked on its own ~1s cadence (cheaper than
         * the stale check, and needs to notice a wake promptly). Some
         * touch controllers don't cleanly resume after the screen sleeps
         * and wakes -- this device's own driver appears to be one of them.
         * If the screen turns back on and NO real touch data arrives for
         * a full grace period despite that, this daemon's connection to
         * the real device is almost certainly stale. Rather than try to
         * repair that in-place, exit cleanly (which already releases
         * everything correctly) and let the supervisor bring up a fresh
         * instance with a fresh open+grab -- far simpler and far more
         * reliable than hand-rolled in-process re-initialization. */
        if (between_frames && have_backlight && (now - last_backlight_check >= 1000)) {
            int v = read_screen_on(backlight_path);
            last_backlight_check = now;
            if (v >= 0) {
                if (v == 1 && screen_on_state == 0) {
                    /* off -> on transition just happened */
                    watching_for_wake_stall = 1;
                    screen_on_since_ms = now;
                }
                screen_on_state = v;
            }
            if (watching_for_wake_stall) {
                if (last_real_event_ms > screen_on_since_ms) {
                    watching_for_wake_stall = 0; /* real data arrived, all is well */
                } else if (now - screen_on_since_ms >= wake_grace_ms) {
                    fprintf(stderr, "screen woke but no touch data arrived after %lldms, "
                                    "restarting to force a clean resync with the touch driver\n",
                            wake_grace_ms);
                    running = 0;
                }
            }
        }

        /* Flush logs every 10 seconds — between frames only, for the
         * same reason: a disk flush in the middle of a pinch stalls
         * the frame and makes the zoom jump when the backlog lands. */
        if (between_frames) log_flush_if_needed();

        if (read_batch_pos >= read_batch_count) {
            /* Local buffer exhausted -- wait for and fetch more. If we
             * still have buffered events, none of this runs at all: going
             * through poll() when we already have data ready would add up
             * to 500ms of pointless delay before processing something we
             * already have in hand. */
            /* 500ms, not 200ms: a real touch event wakes poll() immediately
             * either way -- this timeout only governs how often the process
             * wakes for nothing, during genuinely idle stretches. Waking
             * 5x/sec forever (the old 200ms) can keep the SoC from ever
             * reaching its deepest idle states, background battery drain.
             * 500ms still gives 3 chances to notice a stale contact within
             * the tightest configured window (top_zone_stale_ms, default
             * 1500ms) -- comfortable margin, not a tuning compromise. */
            int pr = poll(&pfd, 1, 500);
            if (pr < 0) {
                if (errno == EINTR) continue;
                fprintf(stderr, "poll error: %s\n", strerror(errno));
                break;
            }
            if (pr == 0) continue;
            if (!(pfd.revents & POLLIN)) continue;

            ssize_t rn = read(real_fd, read_batch, sizeof(read_batch));
            if (rn <= 0) {
                if (errno == EINTR) continue;
                fprintf(stderr, "read ended: %s\n", strerror(errno));
                break;
            }
            read_batch_count = (int)(rn / (ssize_t)sizeof(struct input_event));
            read_batch_pos = 0;
        }
        ev = read_batch[read_batch_pos++];

        event_count++;
        last_real_event_ms = now_ms();

        /* Type A translation: contacts are delimited by SYN_MT_REPORT,
         * not by SLOT. Assign them to slots 0, 1, 2, ... in order
         * within each frame, and synthesise a SLOT event for the
         * virtual (Type B) device. A SYN_MT_REPORT with no contact
         * data before it is just a separator, not a new contact. */
        int ignore_ev = 0;
        if (!has_slot) {
            if (ev.type == EV_SYN && ev.code == SYN_MT_REPORT) {
                if (type_a_seen_contact) {
                    type_a_slot++;
                    if (type_a_slot >= MAX_SLOTS) type_a_slot = MAX_SLOTS - 1;
                    type_a_seen_contact = 0;
                }
                cur_slot = type_a_slot;
                /* Do not forward SYN_MT_REPORT itself: the virtual
                 * device is Type B and has no use for it. */
                ignore_ev = 1;
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                type_a_slot = 0;
                type_a_seen_contact = 0;
                cur_slot = 0;
            } else {
                type_a_seen_contact = 1;
                cur_slot = type_a_slot;
                /* Type A has no SLOT event to forward; forward_frame()
                 * will emit one from frame_slot[] before the data. */
            }
        } else if (ev.type == EV_ABS && ev.code == ABS_MT_SLOT) {
            /* v3.14: an out-of-range SLOT is ignored, keeping the
             * previous slot. The old code clamped it to 0, which
             * silently moved another finger's data onto finger 0. */
            if (ev.value < 0 || ev.value >= MAX_SLOTS) {
                ignore_ev = 1;
            } else {
                cur_slot = ev.value;
            }
        }

        if (!ignore_ev && frame_len < 512) {
            frame_buf[frame_len] = ev;
            frame_slot[frame_len] = cur_slot;
            frame_len++;
        }

        if (ev.type == EV_ABS && ev.code == ABS_MT_TRACKING_ID) {
            if (ev.value == -1) {
                if (verbose_log) {
                    char vb[64];
                    snprintf(vb, sizeof(vb), "[v] real release: slot %d\n", cur_slot);
                    log_ring_write(vb);
                }
                slot_active[cur_slot] = 0;
                slot_suppressed[cur_slot] = 0;
                /* Clear admission and quarantine for THIS slot
                 * only, so a new finger reusing this slot number
                 * is born neither admitted nor quarantined.
                 * Other still-down excess fingers keep their
                 * quarantine -- clearing them here (or when the
                 * raw count fell to the limit) is what let a
                 * ghost take over after the real finger lifted. */
                slot_excess[cur_slot] = 0;
                slot_admitted[cur_slot] = 0;
                slot_tracking_id[cur_slot] = -1;
            } else if (!slot_active[cur_slot] || slot_tracking_id[cur_slot] != ev.value) {
                /* A new contact: either the slot was free, or the
                 * driver reused it with a fresh tracking id
                 * without a release in between. Either way it
                 * goes through admission control from scratch. */
                if (verbose_log) {
                    char vb[64];
                    snprintf(vb, sizeof(vb), "[v] real touch-down: slot %d\n", cur_slot);
                    log_ring_write(vb);
                }
                slot_active[cur_slot] = 1;
                slot_suppressed[cur_slot] = 0;
                slot_admitted[cur_slot] = 0;
                slot_excess[cur_slot] = 0;
                slot_tracking_id[cur_slot] = ev.value;
                slot_seq[cur_slot] = next_slot_seq++;
                slot_start_ms[cur_slot] = now_ms();
                slot_start_x[cur_slot] = INT_MIN;
                slot_start_y[cur_slot] = INT_MIN;
            }
        } else if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_X) {
            slot_cur_x[cur_slot] = ev.value;
            if (slot_start_x[cur_slot] == INT_MIN) slot_start_x[cur_slot] = ev.value;
        } else if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_Y) {
            slot_cur_y[cur_slot] = ev.value;
            if (slot_start_y[cur_slot] == INT_MIN) {
                slot_start_y[cur_slot] = ev.value;
                slot_in_top_zone[cur_slot] =
                    (top_zone_y_max != INT_MIN && ev.value <= top_zone_y_max) ? 1 : 0;
            }
        }

        if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            /* v3.14.2: suppress excess fingers immediately, on this
             * very frame, and keep them suppressed until a finger
             * lifts. suppress_excess() counts raw visible fingers
             * (ignoring the excess flag), so it cannot clear itself.
             * The frame is then forwarded with excess slots dropped
             * by forward_frame() — never the good fingers. No extra
             * SYN is emitted here: forward_frame() sends the
             * frame's own SYN_REPORT, so a gesture is never split. */
            int was_suppressing = suppressing;
            suppress_excess(ui_fd, slot_active, slot_suppressed, slot_excess,
                            slot_admitted, slot_seq,
                            max_fingers, &suppressing, &suppress_since_ms);
            if (was_suppressing && !suppressing) {
                /* The burst is fully over: every excess finger
                 * has lifted. Admitted fingers were never
                 * interrupted, and new real fingers were admitted
                 * throughout. */
                log_ring_write("excess fingers gone, resuming pass-through\n");
            }
            forward_frame(ui_fd, frame_buf, frame_slot, frame_len,
                          slot_active, slot_admitted,
                          slot_suppressed, slot_excess, verbose_log);

            frame_len = 0;
        }
    }

    do_cleanup();
    fprintf(stderr, "touchguard stopped\n");
    return pause_exit ? EXIT_PAUSE : 0;
}
#endif /* TG_UNIT_TEST */
