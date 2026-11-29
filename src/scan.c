/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  The scanner's engine (scan.h)
 */

#include "scan.h"

#include <stdlib.h>
#include <string.h>

#define HOLD_HYST_DB  3.0f      /* once stopped, it stays busy down to this much under the threshold */
#define QUIET_RISE_DB 0.3f      /* the quiet level let up on every visit (slower = more sensitive) */
#define WAIT_MAX      3         /* dwells to wait for a first reading (a slow S-meter) */
#define KNOWN_MIN     3         /* quiet levels known before a first visit counts on their median */

static struct {
    int          n, cur, passes;
    int          dwell_ms, hang_ms;
    float        stop_db, margin_db;
    scan_state_t state;
    int64_t      tuned_ms, active_ms, hold_start;
    double       sum;           /* the readings of this look */
    float        peak;          /* strongest reading of this look: fading stations caught */
    int          got;
    bool         tune_due;
    bool         one_shot;      /* one full pass, then stop (full-band survey) */
    float        quiet[SCAN_MAX];
    bool         locked[SCAN_MAX];
    scan_hit_t   hits[SCAN_HITS_MAX];
    int          hits_n;
    int64_t      hit_ms;
    bool         hit_live;      /* hits[0] is the hold under way */
} s = {.cur = -1, .dwell_ms = 250, .hang_ms = 3000, .stop_db = NAN, .margin_db = 10.0f};

void scan_init(int n) {
    s.n      = n < 0 ? 0 : n > SCAN_MAX ? SCAN_MAX : n;
    s.cur    = -1;
    s.state  = SCAN_STOPPED;
    s.passes = 0;
    s.hits_n = 0;
    for (int i = 0; i < SCAN_MAX; i++) {
        s.quiet[i]  = NAN;
        s.locked[i] = false;
    }
}

void scan_config(int dwell_ms, int hang_ms, float stop_db, float margin_db) {
    s.dwell_ms  = dwell_ms < 60 ? 60 : dwell_ms;
    s.hang_ms   = hang_ms < 0 ? 0 : hang_ms;
    s.stop_db   = stop_db;
    s.margin_db = margin_db;
}

void scan_one_shot(bool on) {
    s.one_shot = on;
}

static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;

    return (x > y) - (x < y);
}

/* The median of the quiet levels known, NAN with fewer than KNOWN_MIN */
static float quiet_median(void) {
    static float v[SCAN_MAX];
    int          k = 0;

    for (int i = 0; i < s.n; i++)
        if (!isnan(s.quiet[i]) && !s.locked[i]) v[k++] = s.quiet[i];
    if (k < KNOWN_MIN) return NAN;
    qsort(v, k, sizeof(float), cmp_float);
    return v[k / 2];
}

float scan_quiet(int i) {
    return i >= 0 && i < s.n ? s.quiet[i] : NAN;
}

float scan_threshold(int i) {
    if (i < 0 || i >= s.n) return NAN;
    if (!isnan(s.stop_db)) return s.stop_db;

    float q = isnan(s.quiet[i]) ? quiet_median() : s.quiet[i];

    return isnan(q) ? NAN : q + s.margin_db;
}

/* The next one from i on that is not locked out, -1 when they all are */
static int next_from(int i) {
    for (int k = 0; k < s.n; k++) {
        int j = ((i + k) % s.n + s.n) % s.n;

        if (!s.locked[j]) return j;
    }
    return -1;
}

static void tune(int i, int64_t now) {
    if (i < 0) {
        s.state = SCAN_STOPPED;
        s.cur   = -1;
        return;
    }
    if (s.cur >= 0 && i <= s.cur) s.passes++;
    /* One full pass then stop: the wrap to the start of the list ends a survey */
    if (s.one_shot && s.passes >= 1) {
        s.state    = SCAN_STOPPED;
        s.cur      = -1;
        s.tune_due = false;
        return;
    }
    s.cur      = i;
    s.tuned_ms = now;
    s.sum      = 0;
    s.peak     = -INFINITY;
    s.got      = 0;
    s.tune_due = true;
    s.hit_live = false;
}

void scan_start(int i, int64_t now_ms) {
    if (!s.n) return;
    s.state = SCAN_SEEKING;
    s.cur   = -1;
    tune(next_from(i), now_ms);
}

void scan_stop(void) {
    s.state = SCAN_STOPPED;
}

void scan_pause(bool on, int64_t now_ms) {
    if (on && (s.state == SCAN_SEEKING || s.state == SCAN_HOLD)) {
        s.state = SCAN_PAUSED;
    } else if (!on && s.state == SCAN_PAUSED) {
        s.state = SCAN_SEEKING;
        tune(next_from(s.cur + 1), now_ms);
    }
}

void scan_skip(int64_t now_ms) {
    if (s.state == SCAN_STOPPED || !s.n) return;
    s.state = SCAN_SEEKING;
    tune(next_from(s.cur + 1), now_ms);
}

static void hit_begin(int i, time_t wall, float db, int64_t now) {
    memmove(&s.hits[1], &s.hits[0], sizeof(scan_hit_t) * (SCAN_HITS_MAX - 1));
    s.hits[0] = (scan_hit_t){i, wall, 0, db};
    if (s.hits_n < SCAN_HITS_MAX) s.hits_n++;
    s.hit_ms     = now;
    s.hold_start = now;   /* survey: a hard deadline, independent of a fading signal */
    s.hit_live   = true;
}

void scan_touch(int64_t now_ms) {
    if (s.state == SCAN_SEEKING && s.cur >= 0) {
        s.state    = SCAN_HOLD;     /* keyed while it looked: it stays on that one */
        s.hit_live = false;         /* not heard: no line in the list */
    }
    if (s.state == SCAN_HOLD) s.active_ms = now_ms;
}

void scan_reading(int64_t now_ms, float db) {
    if (isnan(db) || s.cur < 0) return;

    if (s.state == SCAN_SEEKING) {
        if (now_ms - s.tuned_ms < s.dwell_ms / 3) return;    /* still settling (shorter: catch fast fades) */
        s.sum += db;
        if (db > s.peak) s.peak = db;
        s.got++;
    } else if (s.state == SCAN_HOLD || s.state == SCAN_PAUSED) {
        float thr = scan_threshold(s.cur);

        if (!isnan(thr) && db >= thr - HOLD_HYST_DB) s.active_ms = now_ms;
        if (s.state == SCAN_HOLD && s.hit_live) {
            if (db > s.hits[0].peak) s.hits[0].peak = db;
            s.hits[0].secs = (int)((s.active_ms - s.hit_ms) / 1000);
        }
    }
}

int scan_tick(int64_t now_ms, time_t wall) {
    if (s.tune_due) {
        s.tune_due = false;
        return s.cur;
    }
    if (s.state == SCAN_HOLD) {
        /* Normal scans wait for the signal to go away before moving on. A full-band
         * survey must cover the whole band: a broadcast never falls below the
         * threshold, so use a fixed deadline from when it was found, not the
         * still-loud reading (which would keep refreshing active_ms forever). */
        int64_t idle = s.one_shot ? s.hold_start : s.active_ms;

        if (now_ms - idle > s.hang_ms) {
            s.state = SCAN_SEEKING;
            tune(next_from(s.cur + 1), now_ms);
            if (s.tune_due) {
                s.tune_due = false;
                return s.cur;
            }
        }
        return -1;
    }
    if (s.state != SCAN_SEEKING || s.cur < 0) return -1;

    int64_t age = now_ms - s.tuned_ms;

    if (age < s.dwell_ms || (!s.got && age < (int64_t)s.dwell_ms * WAIT_MAX)) return -1;

    int i = s.cur;

    if (s.got) {
        float avg  = (float)(s.sum / s.got);
        float peak = isnan(s.peak) ? avg : s.peak;
        float thr  = scan_threshold(i);

        /* Stop on the strongest reading of the look: a fading station only has to
         * peak over the threshold once, not hold its average there. The quiet level
         * still learns from the average so a single spike does not poison it. */
        if (!isnan(thr) && peak >= thr) {
            s.state     = SCAN_HOLD;
            s.active_ms = now_ms;
            hit_begin(i, wall, peak, now_ms);
            return -1;
        }
        if (isnan(s.quiet[i]) || avg < s.quiet[i]) s.quiet[i] = avg;
        else s.quiet[i] = fminf(avg, s.quiet[i] + QUIET_RISE_DB);
    }
    tune(next_from(i + 1), now_ms);
    if (s.tune_due) {
        s.tune_due = false;
        return s.cur;
    }
    return -1;
}

void scan_lockout(int i, bool on) {
    if (i >= 0 && i < s.n) s.locked[i] = on;
}

bool scan_locked(int i) {
    return i >= 0 && i < s.n && s.locked[i];
}

scan_state_t scan_state(void) {
    return s.state;
}

int scan_current(void) {
    return s.cur;
}

int scan_passes(void) {
    return s.passes;
}

int scan_hits_n(void) {
    return s.hits_n;
}

const scan_hit_t *scan_hit(int k) {
    return k >= 0 && k < s.hits_n ? &s.hits[k] : NULL;
}
