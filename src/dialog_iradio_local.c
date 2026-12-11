/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * OpenX6X00 - Local radio (APP > Local radio): the 1150 stations compiled into the
 * firmware (iradio_local.c), browsed by region then type and played on the speaker.
 * This window is self-contained: it shares the player helper with the online Web radio
 * but never fetches a list from the network. Opened from its own tile in the APP grid.
 */

#include "dialog_iradio_local.h"
#include "voice.h"
#include "voice_focus.h"

#include "app_frame.h"
#include "audio.h"
#include "board.h"
#include "button_bar.h"
#include "fonts/font_select.h"
#include "gui_events.h"
#include "i18n.h"
#include "iradio_list.h"
#include "iradio_local.h"
#include "key_input.h"
#include "msg_box.h"
#include "radio.h"
#include "scheduler.h"
#include "screen_light.h"
#include "smeter.h"
#include "styles.h"
#include "theme.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef X6100_SBIN
#define X6100_SBIN "/usr/sbin"
#endif

#define HELPER      X6100_SBIN "/x6100-iradio"
#define STATUS_FILE "/tmp/x6100-iradio.status"
#define FAV_FILE    BOARD_DATA "/iradio/local_favorites.tsv"   /* own file, not the Web radio's */
#define FFMPEG      "/usr/bin/ffmpeg"
#define MAX_ST      450
#define MAX_CC      300
#define STALL_MS    3000
#define POLL_MS     200
#define INFO_W      230
#define NOW_H       64
#define TABLE_H     (APP_FRAME_BODY_H - NOW_H - 2)

#define VF(n) (theme_shape.vision ? font_down(&sony_##n, VISION_FONT_STEPS - 1) : &sony_##n)

/* ---------- full-screen audio visualiser ---------- */
#define VIS_BANDS   32                 /* spectrum bars */
#define VIS_FFT     512                /* samples per analysis frame (~11.6 ms @44.1k) */
#define VIS_RATE    44100
#define VIS_HIST    24                /* history frames kept */
#define VIS_H       120               /* analyser area height */
#define VIS_W       (APP_FRAME_W - 24)
#define VIS_X       12
#define VIS_Y       66
#define VIS_BAR_W   16
#define VIS_GAP     2
#define VIS_BASE    (VIS_Y + VIS_H - 20)

/* Two-stage buffering:
 *   L1 = PulseAudio playback queue in audio.c (2 s, already applied).
 *   L2 = application PCM ring below (10 s) filled from the helper as fast as
 *        the network delivers, drained at the speaker's pace -> absorbs jitter.
 */
#define RING_SEC      10
#define RING_RATE     44100
#define RING_SAMPLES  (RING_SEC * RING_RATE)              /* 441000 int16 samples */
#define RING_PREFILL  (RING_RATE * 1)                     /* start after ~1 s buffered */
#define STYLE_FILE    BOARD_DATA "/iradio/vis_style.txt"  /* persisted visualiser style */

/* Five visually distinct styles: each uses a different geometry, not just colour */
#define VIS_STYLE_SPECTRUM 0    /* rising spectrum bars + peak hold */
#define VIS_STYLE_WATERFALL 1   /* scrolling spectrum history heat-map */
#define VIS_STYLE_WAVE     2    /* real audio waveform curve */
#define VIS_STYLE_RING     3    /* circular radial spectrum */
#define VIS_STYLE_METER    4    /* segmented LED level meter */
#define VIS_STYLE_COUNT    5

#define VIS_WAVE_N    64                 /* waveform sample points */
#define VIS_HIST_COLS 32                 /* waterfall: frequency columns */
#define VIS_HIST_ROWS 8                  /* waterfall: time rows */

typedef struct {
    float   bands[VIS_BANDS];         /* 0..1 smoothed spectrum, low..high */
    float   wave[VIS_WAVE_N];         /* -1..1 real time-domain waveform */
    float   level;                    /* 0..1 overall audio level */
    int     kbps;                     /* stream bitrate, 0 if unknown */
    int     delay_ms;                 /* L1 audio buffer delay: low = healthy stream */
    float   quality;                  /* 0..1 derived playback quality */
    int     l2_ms;                    /* L2 ring occupancy in ms (0..RING_SEC*1000) */
} vis_frame_t;

/* 32 bands, logarithmic 55 Hz .. 15 kHz. Coefficients calculated once at startup. */
static float VIS_FREQS[VIS_BANDS];
static float VIS_COEFF[VIS_BANDS];

extern char **environ;

typedef enum { LP_REGION, LP_TYPE, LP_STATIONS, LP_FAV } local_phase_t;
typedef enum { P_IDLE, P_CONNECTING, P_PLAYING, P_ERROR } play_state_t;
typedef enum { END_USER, END_TX, END_HELPER, END_STALL, END_WRITE, END_SPAWN } play_end_t;

/* GUI thread */
static iradio_station_t list[MAX_ST];
static int              list_n, sel;
static iradio_country_t countries[MAX_CC];
static int              countries_n, cc_sel;
static local_phase_t    local_phase = LP_REGION;
static char             local_region[24], local_type[16];
static bool             kbd_open;   /* kept false: no search in this window */

static iradio_station_t favs[MAX_ST];       /* persistent favourites, loaded from FAV_FILE */
static int              favs_n;

static iradio_station_t playing;
static play_state_t     pstate;
static char             pdetail[128], ptitle[128];
static iradio_station_t pending;
static bool             pending_on;
static int              play_gen;
static bool             every;

static atomic_bool play_on, play_alive, tx_seen;

static app_frame_t frame;
static lv_obj_t   *body, *now_lbl, *info_lbl, *table;
static lv_timer_t *status_timer;

/* full-screen visualiser (GUI thread objects; spectrum written by player thread) */
static bool        vis_on;             /* full-screen analyser visible */
static lv_obj_t   *vis_scr;            /* the overlay */
static lv_obj_t   *vis_bars[VIS_BANDS];
static lv_obj_t   *vis_peak[VIS_BANDS];
static lv_obj_t   *vis_wave[VIS_WAVE_N];              /* waveform curve dots */
static lv_obj_t   *vis_grid[VIS_HIST_ROWS][VIS_HIST_COLS]; /* waterfall heat-map cells */
static lv_obj_t   *vis_ring[VIS_BANDS];               /* radial spectrum spokes */
static lv_obj_t   *vis_ring_core;                     /* centre of the ring */
static lv_obj_t   *vis_meter_seg[24];                 /* LED meter segments */
static lv_obj_t   *vis_level, *vis_lvl_lbl, *vis_q_lbl, *vis_meta_lbl, *vis_title, *vis_sub;
static lv_obj_t   *vis_hist;           /* waterfall of past spectra */
static lv_obj_t   *vis_l1_bar, *vis_l2_bar;   /* two-stage buffer gauges */
static lv_obj_t   *vis_l1_lbl, *vis_l2_lbl;
static lv_timer_t *vis_timer;
static vis_frame_t vis_frame;          /* latest analysis, computed by the GUI thread */
static atomic_bool vis_updated;        /* GUI: a repaint is requested (e.g. style change) */
static int16_t     vis_acc[VIS_FFT];   /* raw PCM: player fills, GUI analyses (no FFT on player) */
static atomic_bool vis_raw_ready;      /* player -> GUI: one full analysis frame is ready */

/* L2 ring buffer: SPSC (feeder writes, player reads), indices in samples.
 * head/tail are monotonic 32-bit counters; used = head - tail (mod handled by
 * masking into RING_SAMPLES which is a power-of-two-friendly value via %). */
static int16_t        pcm_ring[RING_SAMPLES];
static atomic_uint    ring_head, ring_tail;   /* sample positions, monotonic */
static atomic_bool    ring_active;            /* L2 in use for current playback */
static int            vis_style = VIS_STYLE_SPECTRUM;  /* selected visualiser style */
static lv_obj_t      *vis_style_lbl;          /* style caption in the overlay */

static inline unsigned ring_used_samples(void) {
    unsigned h = atomic_load(&ring_head), t = atomic_load(&ring_tail);
    return h - t;   /* unsigned wrap is fine while used < RING_SAMPLES */
}

typedef struct { int gen; char url[256]; char uuid[40]; } play_job_t;
typedef struct { int gen; play_end_t why; } play_done_t;

static void construct_cb(lv_obj_t *parent);
static void destruct_cb(void);
static void key_cb(lv_event_t *e);
static bool picking(void);
static void play_cb(button_data_t *b);
static void fav_add_cb(button_data_t *b);
static void fav_list_cb(button_data_t *b);
static void back_cb(button_data_t *b);
static void region_cb(button_data_t *b);
static const char *play_label(void);
static void show(void);   /* the player callbacks call it before its definition */
static void vis_show(bool on);
static void vis_update(void);
static void vis_style_apply(void);
static void vis_style_save(void);

static button_data_t btn_play    = {.type = BTN_TEXT_FN, .label_fn = play_label, .press = play_cb};
static button_data_t btn_fav_add = {.type = BTN_TEXT, .label = "Fav+", .press = fav_add_cb};
static button_data_t btn_fav_list= {.type = BTN_TEXT, .label = "Favs", .press = fav_list_cb};
static button_data_t btn_back    = {.type = BTN_TEXT, .label = "Back", .press = back_cb};
static button_data_t btn_region  = {.type = BTN_TEXT, .label = "Region", .press = region_cb};

static buttons_page_t btn_page = {
    .items = {&btn_play, &btn_fav_add, &btn_fav_list, &btn_back, &btn_region},
};

static dialog_t dialog = {
    .run          = false,
    .construct_cb = construct_cb,
    .destruct_cb  = destruct_cb,
    .key_cb       = key_cb,
    .btn_page     = &btn_page,
};

dialog_t *dialog_iradio_local = &dialog;

/* ---------- the player helper (same helper the online window uses) ---------- */

static const char *status_path(void) {
    const char *p = getenv("X6100_IRADIO_STATUS");
    return p && p[0] ? p : STATUS_FILE;
}

static bool ffmpeg_here(void) {
    const char *p = getenv("X6100_IRADIO_FFMPEG");
    return access(p && p[0] ? p : FFMPEG, X_OK) == 0;
}

static pid_t spawn_helper(char *const argv[], int *out) {
    int                        p[2];
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t          attr;
    sigset_t                   none, dfl;
    pid_t                      pid;

    if (pipe2(p, O_CLOEXEC) != 0) return -1;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_init(&attr);
    sigemptyset(&none);
    sigemptyset(&dfl);
    sigaddset(&dfl, SIGTERM);
    sigaddset(&dfl, SIGPIPE);
    sigaddset(&dfl, SIGINT);
    sigaddset(&dfl, SIGCHLD);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &dfl);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);

    int r = posix_spawn(&pid, HELPER, &fa, &attr, argv, environ);

    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    close(p[1]);
    if (r != 0) { close(p[0]); return -1; }
    *out = p[0];
    return pid;
}

static void end_child(pid_t pid) {
    kill(-pid, SIGTERM);
    for (int i = 0; i < 100; i++) {
        pid_t r = waitpid(pid, NULL, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) return;
        usleep(20000);
    }
    kill(-pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

static bool keep_playing(void) {
    return atomic_load(&play_on) && !atomic_load(&tx_seen) && radio_get_state() == RADIO_RX && !radio_get_modem() &&
           !radio_get_ptt();
}

/* ---------- spectrum analysis (player thread) ---------- */

/* ---------- L2 ring feeder + style persistence ---------- */

/* Feeder: reads PCM from the helper pipe as fast as the network delivers and
 * fills the 10 s ring. When full it applies backpressure (waits). The player
 * drains from the other end at the speaker's pace, so brief outages (>=10 s)
 * never starve the audio. */
static void *ring_feeder(void *arg) {
    int fd = *(int *)arg;
    free(arg);
    union {
        int16_t s[1024];
        uint8_t b[2048];
    } buf;
    size_t have = 0;   /* carry an odd trailing byte so samples stay aligned */
    while (keep_playing() && atomic_load(&ring_active)) {
        unsigned used = ring_used_samples();
        if (used + 1024 > RING_SAMPLES) {   /* ring full: wait for the player */
            usleep(20000);
            continue;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int r = poll(&p, 1, POLL_MS);
        if (r <= 0) continue;
        ssize_t n = read(fd, buf.b + have, sizeof(buf.b) - have);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) break;
        have += (size_t)n;
        size_t ns = have / 2;               /* whole int16 samples */
        if (!ns) continue;
        unsigned h = atomic_load(&ring_head);
        unsigned idx = h % RING_SAMPLES;
        size_t first = ns;
        if (idx + first > RING_SAMPLES) first = RING_SAMPLES - idx;
        memcpy(pcm_ring + idx, buf.s, first * 2);
        if (first < ns) memcpy(pcm_ring, buf.s + first, (ns - first) * 2);
        atomic_store(&ring_head, h + (unsigned)ns);   /* publish after copy */
        have -= ns * 2;
        if (have) buf.b[0] = buf.b[ns * 2];           /* keep the odd byte */
    }
    return NULL;
}

static void vis_style_load(void) {
    FILE *f = fopen(STYLE_FILE, "r");
    if (!f) return;
    int v = -1;
    if (fscanf(f, "%d", &v) == 1 && v >= 0 && v < VIS_STYLE_COUNT)
        vis_style = v;
    fclose(f);
}

static void vis_style_save(void) {
    FILE *f = fopen(STYLE_FILE, "w");
    if (!f) return;
    fprintf(f, "%d\n", vis_style);
    fclose(f);
}

/* Goertzel: one 32-band logarithmic spectrum per VIS_FFT samples. Result is written
 * into vis_frame and flagged with vis_updated; the GUI timer picks it up. */
static void vis_init_freqs(void) {
    for (int b = 0; b < VIS_BANDS; b++) {
        VIS_FREQS[b] = 55.0f * powf(15000.0f / 55.0f, (float)b / (VIS_BANDS - 1));
        VIS_COEFF[b] = 2.0f * cosf(2.0f * 3.14159265f * VIS_FREQS[b] / VIS_RATE);
    }
}

/* Player thread: copy raw samples only. NO floating point / FFT here -- the
 * player must stay real-time so the speaker queue never starves. Once a full
 * analysis window is collected, hand it to the GUI thread to analyse. */
static void vis_feed(const int16_t *s, size_t n, int delay_ms, int l2_ms) {
    static int acc_n;

    vis_frame.delay_ms = delay_ms;
    vis_frame.l2_ms = l2_ms;
    /* Quality: driven by L2 reserve (10 s ring). A healthy ring is full; a
     * draining ring means the network is falling behind the speaker. */
    float q = (float)l2_ms / (float)(RING_SEC * 1000);
    if (q < 0.1f) q = 0.1f; else if (q > 1) q = 1;
    vis_frame.quality = q;

    for (size_t i = 0; i < n; i++) {
        vis_acc[acc_n++] = s[i];
        if (acc_n >= VIS_FFT) {
            acc_n = 0;
            atomic_store(&vis_raw_ready, true);   /* let the GUI analyse this window */
        }
    }
}

/* GUI thread: the heavy Goertzel spectrum + level + waveform analysis. Runs
 * on the timer, NOT on the audio player, so it can never stall the playback. */
static void vis_analyze(void) {
    static float smooth[VIS_BANDS];
    static int   wphase;
    int k, b;

    for (b = 0; b < VIS_BANDS; b++) {
        float coeff = VIS_COEFF[b];
        float q1 = 0, q2 = 0;
        for (k = 0; k < VIS_FFT; k++) {
            float v = vis_acc[k] / 32768.0f;
            float q0 = v + coeff * q1 - q2;
            q2 = q1; q1 = q0;
        }
        float power = q1 * q1 + q2 * q2 - coeff * q1 * q2;
        float mag   = sqrtf(power > 0 ? power : 0) / (VIS_FFT / 2.0f);
        float db    = 20.0f * log10f(mag + 1e-7f);
        float v     = (db + 62.0f) / 62.0f;
        if (v < 0) v = 0; else if (v > 1) v = 1;
        v *= 1.0f + 0.85f * (float)b / (VIS_BANDS - 1);
        if (v > 1) v = 1;
        smooth[b] += (v - smooth[b]) * 0.4f;
        vis_frame.bands[b] = smooth[b];
    }

    float sum = 0;
    for (k = 0; k < VIS_FFT; k++) { float v = vis_acc[k] / 32768.0f; sum += v * v; }
    float rms = sqrtf(sum / VIS_FFT);
    float lv  = (20.0f * log10f(rms + 1e-7f) + 46.0f) / 46.0f;
    if (lv < 0) lv = 0; else if (lv > 1) lv = 1;
    vis_frame.level += (lv - vis_frame.level) * 0.3f;

    for (int w = 0; w < VIS_WAVE_N; w++) {
        int idx = (w * VIS_FFT / VIS_WAVE_N + wphase) % VIS_FFT;
        float samp = vis_acc[idx] / 32768.0f;
        vis_frame.wave[w] += (samp - vis_frame.wave[w]) * 0.5f;
    }
    wphase = (wphase + 3) % VIS_FFT;
}

static void play_done_cb(void *arg);

/* Give the audio feeder a real-time edge over ffmpeg decoding and LVGL drawing,
 * so the speaker queue is always topped up first. Best-effort: ignored if the
 * platform denies it. */
static void vis_boost_thread(void) {
    struct sched_param sp;
    int policy = SCHED_RR;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0) {
        sp.sched_priority = sched_get_priority_min(SCHED_RR) + 2;
        pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    }
}

static void *play_thread(void *arg) {
    play_job_t  job = *(play_job_t *)arg;
    play_done_t done = {.gen = job.gen, .why = END_HELPER};
    char       *argv[] = {(char *)HELPER, (char *)"play", job.url, job.uuid[0] ? job.uuid : NULL, NULL};
    int         fd;
    bool        started = false;

    free(arg);
    vis_boost_thread();
    audio_listen_begin(AUDIO_USER_STATION);

    pid_t pid = spawn_helper(argv, &fd);

    if (pid <= 0) {
        done.why = END_SPAWN;
    } else {
        union {
            int16_t s[2048];
            uint8_t b[4096];
        } buf;

        /* Start the L2 feeder: it fills the ring from the helper as fast as
         * the network allows. Wait for the prefill before opening the speaker. */
        atomic_store(&ring_head, 0);
        atomic_store(&ring_tail, 0);
        atomic_store(&ring_active, true);
        pthread_t feeder;
        pthread_attr_t fattr;
        pthread_attr_init(&fattr);
        pthread_attr_setdetachstate(&fattr, PTHREAD_CREATE_DETACHED);
        int *farg = malloc(sizeof(int));
        if (farg) {
            *farg = fd;
            if (pthread_create(&feeder, &fattr, ring_feeder, farg) != 0) {
                free(farg);
                atomic_store(&ring_active, false);
            }
        } else {
            atomic_store(&ring_active, false);
        }
        pthread_attr_destroy(&fattr);

        while (atomic_load(&ring_active) && keep_playing() &&
               ring_used_samples() < RING_PREFILL)
            usleep(20000);

        while (true) {
            if (!keep_playing()) {
                done.why = atomic_load(&play_on) ? END_TX : END_USER;
                break;
            }
            unsigned used = ring_used_samples();
            if (used < 2) {
                /* ring empty: L2 exhausted (long outage) or helper ended */
                usleep(5000);
                if (!atomic_load(&ring_active)) { done.why = END_HELPER; break; }
                continue;
            }
            if (!started) {
                audio_listen_open(AUDIO_USER_STATION);
                if (keep_playing()) meter_audio_begin();
                started = true;
            }
            size_t ns = used > 1024 ? 1024 : used;
            unsigned t = atomic_load(&ring_tail);
            unsigned idx = t % RING_SAMPLES;
            size_t first = ns;
            if (idx + first > RING_SAMPLES) first = RING_SAMPLES - idx;
            memcpy(buf.s, pcm_ring + idx, first * 2);
            if (first < ns) memcpy(buf.s + first, pcm_ring, (ns - first) * 2);
            atomic_store(&ring_tail, t + (unsigned)ns);   /* consume after copy */

            int res = audio_listen_play(AUDIO_USER_STATION, buf.s, ns, keep_playing, STALL_MS);
            if (res == 0) {
                int dly = audio_listen_delay_ms(AUDIO_USER_STATION);
                int l2 = (int)(ring_used_samples() * 1000 / RING_RATE);
                vis_feed(buf.s, ns, dly, l2);
                meter_audio_feed(buf.s, ns, dly);
            }
            if (res == -1) {
                done.why = atomic_load(&play_on) ? END_TX : END_USER;
                break;
            }
            if (res == -2 || res == -3) {
                done.why = res == -2 ? END_STALL : END_WRITE;
                break;
            }
        }
        atomic_store(&ring_active, false);
        /* feeder exits on its own poll timeout; give it a moment, then close */
        usleep(POLL_MS * 1000 + 50000);
        close(fd);
    }
    meter_audio_end();
    audio_listen_end(AUDIO_USER_STATION);
    if (pid > 0) end_child(pid);
    atomic_store(&play_on, false);
    atomic_store(&play_alive, false);
    while (!scheduler_put(play_done_cb, &done, sizeof(done))) usleep(20000);
    return NULL;
}

static void read_status(void) {
    FILE *f = fopen(status_path(), "r");
    char  line[3][200] = {"", "", ""};

    if (!f) return;
    for (int i = 0; i < 3 && fgets(line[i], sizeof(line[i]), f); i++) {
        line[i][strcspn(line[i], "\r\n")] = 0;
    }
    fclose(f);
    if (!strcmp(line[0], "playing")) {
        bool was = pstate == P_PLAYING;
        pstate = P_PLAYING;
        snprintf(pdetail, sizeof(pdetail), "%s", line[1]);
        snprintf(ptitle, sizeof(ptitle), "%s", line[2]);
        /* enter the full-screen analyser as soon as audio starts */
        if (!was && atomic_load(&play_on)) vis_show(true);
        else vis_update();
    } else if (!strcmp(line[0], "connecting")) {
        pstate = P_CONNECTING;
        snprintf(pdetail, sizeof(pdetail), "%s", line[1]);
        ptitle[0] = 0;
    } else if (!strncmp(line[0], "error ", 6)) {
        pstate = P_ERROR;
        snprintf(pdetail, sizeof(pdetail), "%s", _(line[0] + 6));
        ptitle[0] = 0;
    }
}

static void start_play(const iradio_station_t *s);

static void play_done_cb(void *arg) {
    play_done_t *d = arg;

    if (d->gen != play_gen) return;
    vis_show(false);
    if (dialog.run) {
        ptitle[0] = 0;
        switch (d->why) {
            case END_USER: pstate = P_IDLE; pdetail[0] = 0; break;
            case END_TX:
                pstate = P_IDLE;
                snprintf(pdetail, sizeof(pdetail), "%s", _("Stopped: the radio transmits"));
                break;
            case END_HELPER:
                pstate = P_ERROR;
                snprintf(pdetail, sizeof(pdetail), "%s", _("the station stopped sending"));
                read_status();
                if (pstate != P_ERROR) {
                    pstate = P_ERROR;
                    snprintf(pdetail, sizeof(pdetail), "%s", _("the station stopped sending"));
                }
                break;
            case END_STALL:
                pstate = P_ERROR;
                snprintf(pdetail, sizeof(pdetail), "%s", _("the speaker took no audio"));
                break;
            case END_WRITE:
                pstate = P_ERROR;
                snprintf(pdetail, sizeof(pdetail), "%s", _("the audio could not be played"));
                break;
            case END_SPAWN:
                pstate = P_ERROR;
                snprintf(pdetail, sizeof(pdetail), "%s", _("the player did not start"));
                break;
        }
        if (pending_on) { pending_on = false; start_play(&pending); return; }
        buttons_refresh(&btn_play);
        show();
    }
}

static void stop_play(void) {
    pending_on = false;
    atomic_store(&play_on, false);
    vis_show(false);
    meter_audio_end();
}

static void start_play(const iradio_station_t *s) {
    play_job_t    *job;
    pthread_t      t;
    pthread_attr_t a;

    if (!iradio_playable(s, every)) {
        msg_update_text_fmt("%s: not on this card image (MP3 only), a newer image plays it", s->codec);
        return;
    }
    if (atomic_load(&play_alive)) {
        pending = *s;
        pending_on = true;
        atomic_store(&play_on, false);
        return;
    }
    job = calloc(1, sizeof(*job));
    if (!job) return;
    job->gen = ++play_gen;
    atomic_store(&tx_seen, false);
    snprintf(job->url, sizeof(job->url), "%s", s->url);
    snprintf(job->uuid, sizeof(job->uuid), "%s", s->uuid);
    playing = *s;
    pstate  = P_CONNECTING;
    pdetail[0] = ptitle[0] = 0;
    unlink(status_path());
    atomic_store(&play_on, true);
    atomic_store(&play_alive, true);
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, play_thread, job) != 0) {
        free(job);
        atomic_store(&play_on, false);
        atomic_store(&play_alive, false);
        pstate = P_ERROR;
        snprintf(pdetail, sizeof(pdetail), "%s", _("the player did not start"));
    }
    pthread_attr_destroy(&a);
    buttons_refresh(&btn_play);
    show();
}

static bool is_playing(const char *url) {
    return atomic_load(&play_on) && !strcmp(playing.url, url);
}

/* ---------- built-in data ---------- */

static int local_filter_fill(const char *region, const char *type, iradio_station_t *out, int max) {
    int total = iradio_local_count();
    int n = 0;
    for (int i = 0; i < total && n < max; i++) {
        local_station_t st;
        if (!iradio_local_get(i, &st)) continue;
        if (region[0] && strcmp(region, st.region)) continue;
        if (type[0] && strcmp(type, st.type)) continue;
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, sizeof(out[n].name), "%s", st.name);
        snprintf(out[n].url, sizeof(out[n].url), "%s", st.url);
        const char *ext = strstr(st.url, ".m3u8");
        if (ext) snprintf(out[n].codec, sizeof(out[n].codec), "HLS");
        else if (strstr(st.url, ".mp3")) snprintf(out[n].codec, sizeof(out[n].codec), "MP3");
        n++;
    }
    return n;
}

/* ---------- favourites (own TSV file, same format as the Web radio's) ---------- */

static void load_favs(void) {
    favs_n = iradio_load(FAV_FILE, favs, MAX_ST);
}

static bool is_fav(const char *url) {
    return favs_n > 0 && iradio_find(favs, favs_n, url) >= 0;
}

static void open_favs(void) {
    load_favs();
    local_phase = LP_FAV;
    list_n = favs_n;
    if (list_n > MAX_ST) list_n = MAX_ST;
    memcpy(list, favs, sizeof(list[0]) * list_n);
    sel = 0;
    show();
}

/* Add/remove the station pointed to by list[sel]; works both in the station list and in Favs. */
static void toggle_fav(void) {
    const iradio_station_t *s;
    int i;

    if (kbd_open || picking() || !list_n || sel < 0 || sel >= list_n) return;
    s = &list[sel];
    load_favs();
    i = iradio_find(favs, favs_n, s->url);
    if (i >= 0) {
        memmove(&favs[i], &favs[i + 1], sizeof(favs[0]) * (favs_n - i - 1));
        favs_n--;
    } else if (favs_n >= MAX_ST) {
        msg_update_text_fmt("Favourites: %d at most", MAX_ST);
        return;
    } else {
        favs[favs_n++] = *s;
    }
    if (!iradio_save(FAV_FILE, favs, favs_n)) {
        msg_update_text_fmt("Favourites could not be saved");
        load_favs();
        return;
    }
    msg_update_text_fmt(i >= 0 ? "Removed from favourites: %s" : "Added to favourites: %s", s->name);
    if (local_phase == LP_FAV) {
        int keep = sel;
        list_n = favs_n;
        memcpy(list, favs, sizeof(list[0]) * list_n);
        sel = keep < list_n ? keep : (list_n ? list_n - 1 : 0);
    }
    show();
}

/* Unique values of region or type into countries[]; name[] holds the full UTF-8 value.
 * Counts are accumulated in the same single pass as the unique values (the old code
 * called local_count() once per region/type, re-scanning all 1150 rows each time). */
static int local_fill_pick(bool regions) {
    int n = 0;
    int total = iradio_local_count();
    for (int i = 0; i < total; i++) {
        local_station_t st;
        if (!iradio_local_get(i, &st)) continue;
        if (!regions && local_region[0] && strcmp(local_region, st.region)) continue;
        const char *v = regions ? st.region : st.type;
        int k;
        for (k = 0; k < n; k++) if (!strcmp(countries[k].name, v)) break;
        if (k >= n) {
            if (n >= MAX_CC) break;
            snprintf(countries[n].name, sizeof(countries[n].name), "%s", v);
            countries[n].cc[0] = 0;
            countries[n].stations = 0;
            n++;
            k = n - 1;
        }
        countries[k].stations++;
    }
    return n;
}

static void open_regions(void) {
    local_phase  = LP_REGION;
    local_region[0] = local_type[0] = 0;
    countries_n  = local_fill_pick(true);
    cc_sel       = 0;
    show();
}

static void open_types(void) {
    local_phase = LP_TYPE;
    local_type[0] = 0;
    countries_n = local_fill_pick(false);
    cc_sel      = 0;
    show();
}

static void show_stations(void) {
    local_phase = LP_STATIONS;
    list_n  = local_filter_fill(local_region, local_type, list, MAX_ST);
    sel     = 0;
    show();
}

static void pick_row(int i) {
    if (i < 0 || i >= countries_n) return;
    if (local_phase == LP_REGION) {
        snprintf(local_region, sizeof(local_region), "%s", countries[i].name);
        open_types();
    } else if (local_phase == LP_TYPE) {
        snprintf(local_type, sizeof(local_type), "%s", countries[i].name);
        show_stations();
    }
}

/* ---------- the window ---------- */

static bool picking(void) { return local_phase == LP_REGION || local_phase == LP_TYPE; }

static int rows_shown(void) { return picking() ? countries_n : list_n; }
static int *cur_sel(void) { return picking() ? &cc_sel : &sel; }

static const char *list_title(void) {
    static char title[96];
    if (local_phase == LP_REGION) return _("Local radio - Region");
    if (local_phase == LP_TYPE) {
        snprintf(title, sizeof(title), "%s - %s", local_region, _("Type"));
        return title;
    }
    if (local_phase == LP_FAV) return _("Local radio - Favourites");
    snprintf(title, sizeof(title), "%s - %s", local_region, local_type);
    return title;
}

static void show_row(int r) {
    lv_table_t *t   = (lv_table_t *)table;
    lv_coord_t  y   = 0;
    lv_coord_t  pad = lv_obj_get_style_pad_top(table, LV_PART_MAIN);
    if (r < 0 || r >= (int)t->row_cnt) return;
    for (int i = 0; i < r; i++) y += t->row_h[i];
    lv_coord_t top = pad + y - lv_obj_get_scroll_y(table);
    if (top < 0) lv_obj_scroll_to_y(table, y, LV_ANIM_OFF);
    else if (top + t->row_h[r] > lv_obj_get_height(table))
        lv_obj_scroll_to_y(table, y + t->row_h[r] + 2 * pad - lv_obj_get_height(table), LV_ANIM_OFF);
}

static void table_fill(void) {
    int  n = rows_shown();
    char info[48];

    lv_obj_scroll_to_y(table, 0, LV_ANIM_OFF);
    if (!n) {
        lv_table_set_row_cnt(table, 1);
        lv_table_set_cell_value_fmt(table, 0, 0, "%s", _("No stations"));
        lv_table_set_cell_value(table, 0, 1, "");
        lv_table_clear_cell_ctrl(table, 0, 0, LV_TABLE_CELL_CTRL_TEXT_CROP);
        lv_table_add_cell_ctrl(table, 0, 0, LV_TABLE_CELL_CTRL_MERGE_RIGHT);
        return;
    }
    lv_table_set_row_cnt(table, n);
    lv_table_clear_cell_ctrl(table, 0, 0, LV_TABLE_CELL_CTRL_MERGE_RIGHT);
    for (int r = 0; r < n; r++) {
        if (picking()) {
            lv_table_set_cell_value_fmt(table, r, 0, "%s", countries[r].name);
            snprintf(info, sizeof(info), "%u %s", countries[r].stations, _("stations"));
        } else {
            const iradio_station_t *s = &list[r];
            lv_table_set_cell_value_fmt(table, r, 0, "%s%s",
                                        local_phase == LP_FAV ? "" : is_fav(s->url) ? "* " : "", s->name);
            iradio_info(s, every, info, sizeof(info), _("not playable"));
        }
        lv_table_set_cell_value_fmt(table, r, 1, "%s", info);
        lv_table_add_cell_ctrl(table, r, 0, LV_TABLE_CELL_CTRL_TEXT_CROP);
        lv_table_add_cell_ctrl(table, r, 1, LV_TABLE_CELL_CTRL_TEXT_CROP);
    }
    show_row(*cur_sel());
}

static void label_set(lv_obj_t *l, const char *text) {
    if (strcmp(lv_label_get_text(l), text)) lv_label_set_text_fmt(l, "%s", text);
}

static void show_state(void) {
    char        line[256];
    const char *state;

    switch (pstate) {
        case P_CONNECTING: state = _("Connecting"); break;
        case P_PLAYING:    state = _("Playing"); break;
        case P_ERROR:      state = _("Error"); break;
        default:           state = _("Stopped"); break;
    }
    snprintf(line, sizeof(line), _("Local radio - %s"), list_title());
    label_set(frame.head_left, line);
    label_set(frame.head_right, state);
    lv_obj_set_style_text_color(frame.head_right, pstate == P_PLAYING ? TC(accent) : pstate == P_ERROR ? TC(err)
                                                                                 : TC(text_head), 0);
    label_set(now_lbl, playing.url[0] ? playing.name : _("Nothing playing"));
    lv_obj_set_style_text_color(info_lbl, pstate == P_ERROR ? TC(err) : TC(text_dim), 0);
    snprintf(line, sizeof(line), "%s%s%s", pdetail, pdetail[0] && ptitle[0] ? "   " : "", ptitle);
    label_set(info_lbl, line);
}

static void show(void) {
    if (!dialog.run || !table) return;
    table_fill();
    show_state();
    lv_obj_invalidate(table);
}

static void table_draw_cb(lv_event_t *e) {
    lv_obj_draw_part_dsc_t *dsc = lv_event_get_draw_part_dsc(e);
    if (dsc->part != LV_PART_ITEMS || !rows_shown()) return;
    int row = dsc->id / 2, col = dsc->id % 2;
    if (row == *cur_sel()) {
        dsc->rect_dsc->bg_opa       = LV_OPA_COVER;
        dsc->rect_dsc->bg_color     = TC(sel_bg);
        dsc->rect_dsc->border_color = TC(sel_border);
        dsc->rect_dsc->border_width = 1;
        dsc->rect_dsc->border_opa   = LV_OPA_COVER;
        dsc->rect_dsc->border_side  = col ? LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM | LV_BORDER_SIDE_RIGHT
                                          : LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM | LV_BORDER_SIDE_LEFT;
        dsc->label_dsc->color       = TC(sel_text);
        return;
    }
    if (picking()) {
        if (col) dsc->label_dsc->color = TC(text_dim);
        return;
    }
    if (!iradio_playable(&list[row], every)) dsc->label_dsc->color = TC(text_mute);
    else if (is_playing(list[row].url)) dsc->label_dsc->color = TC(accent);
    else if (col) dsc->label_dsc->color = TC(text_dim);
}

static void status_timer_cb(lv_timer_t *t) {
    (void)t;
    if (atomic_load(&play_on)) read_status();
    if (vis_on) vis_update();
    show_state();
}

static void now_click_cb(lv_event_t *e) {
    (void)e;
    if (atomic_load(&play_on) && !vis_on) vis_show(true);
}

static void move_sel(int d) {
    int n = rows_shown();
    int *s = cur_sel();
    if (!n) return;
    *s = (*s + d + n) % n;
    show_row(*s);
    lv_obj_invalidate(table);
    if (*s < lv_table_get_row_cnt(table)) {
        char        text[300];
        const char *c1 = lv_table_get_cell_value(table, *s, 1);
        snprintf(text, sizeof(text), "%s%s%s, %i of %i", lv_table_get_cell_value(table, *s, 0), c1 && c1[0] ? ", " : "",
                 c1 ? c1 : "", *s + 1, n);
        voice_say_clean(text, true);
    }
}

/* Enter: go one level deeper, or play/stop the station */
static void press(void) {
    if (!rows_shown()) return;
    if (picking()) {
        pick_row(cc_sel);
    } else if (is_playing(list[sel].url)) {
        stop_play();
    } else {
        start_play(&list[sel]);
    }
}

static void key_cb(lv_event_t *e) {
    uint32_t key = *((uint32_t *)lv_event_get_param(e));
    if (kbd_open) return;
    switch (key) {
        case LV_KEY_LEFT:
            if (vis_on) {
                vis_style = (vis_style - 1 + VIS_STYLE_COUNT) % VIS_STYLE_COUNT;
                vis_style_apply(); vis_style_save();
            } else move_sel(-1);
            break;
        case LV_KEY_UP:    if (!vis_on) move_sel(-1); break;
        case LV_KEY_RIGHT:
            if (vis_on) {
                vis_style = (vis_style + 1) % VIS_STYLE_COUNT;
                vis_style_apply(); vis_style_save();
            } else move_sel(1);
            break;
        case LV_KEY_DOWN:  if (!vis_on) move_sel(1); break;
        case LV_KEY_ENTER: if (!vis_on) press(); break;
        case LV_KEY_ESC:
            if (vis_on) vis_show(false);          /* leave full-screen, keep playing */
            else if (local_phase == LP_STATIONS || local_phase == LP_FAV) open_types();
            else if (local_phase == LP_TYPE) open_regions();
            else dialog_destruct();
            break;
        case KEY_VOL_LEFT_EDIT: case KEY_VOL_LEFT_SELECT:  radio_change_vol(-1); break;
        case KEY_VOL_RIGHT_EDIT: case KEY_VOL_RIGHT_SELECT: radio_change_vol(1); break;
        default: break;
    }
}

static void click_cb(lv_event_t *e) {
    (void)e;
    lv_indev_t *indev = lv_indev_get_act();
    if (indev && lv_indev_get_type(indev) == LV_INDEV_TYPE_ENCODER) press();
}

static void table_click_cb(lv_event_t *e) {
    uint16_t r, c;
    (void)e;
    lv_table_get_selected_cell(table, &r, &c);
    if (r == LV_TABLE_CELL_NONE || r >= rows_shown()) return;
    *cur_sel() = r;
    press();
    lv_obj_invalidate(table);
}

static void radio_tx_cb(lv_event_t *e) {
    (void)e;
    pending_on = false;
    if (atomic_load(&play_alive)) {
        atomic_store(&tx_seen, true);
        audio_listen_cut();
    }
}

/* ---------- buttons ---------- */

static const char *play_label(void) {
    return atomic_load(&play_on) || pending_on ? "Stop" : "Play";
}

static void play_cb(button_data_t *b) {
    if (atomic_load(&play_on) || pending_on) stop_play();
    else press();
    buttons_refresh(b);
}

static void back_cb(button_data_t *b) {
    (void)b;
    if (kbd_open) return;
    if (local_phase == LP_STATIONS || local_phase == LP_FAV) open_types();
    else if (local_phase == LP_TYPE) open_regions();
    else dialog_destruct();
}

static void region_cb(button_data_t *b) {
    (void)b;
    if (kbd_open) return;
    open_regions();
}

static void fav_add_cb(button_data_t *b) {
    (void)b;
    toggle_fav();
}

static void fav_list_cb(button_data_t *b) {
    (void)b;
    if (kbd_open) return;
    load_favs();
    if (!favs_n) {
        msg_update_text_fmt("No favourites yet - use Fav+ on a station");
        return;
    }
    open_favs();
}

/* ---------- full-screen visualiser (GUI thread) ---------- */

static lv_color_t vis_bar_color(int b, float v) {
    /* hue sweeps cyan -> green -> yellow -> red as bands rise in level */
    uint16_t h = (uint16_t)(200 - 200 * v) + (uint16_t)(b * 2);
    return lv_color_hsv_to_rgb(h % 360, 85, 100);
}

static void vis_build(lv_obj_t *parent) {
    vis_scr = lv_obj_create(parent);
    lv_obj_remove_style_all(vis_scr);
    lv_obj_set_size(vis_scr, DIALOG_W - 2, DIALOG_H - 2);
    lv_obj_set_style_bg_color(vis_scr, TC(bg), 0);
    lv_obj_set_style_bg_opa(vis_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(vis_scr, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(vis_scr, LV_OBJ_FLAG_HIDDEN);

    vis_title = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_title, VF(24), 0);
    lv_obj_set_style_text_color(vis_title, TC(accent), 0);
    lv_label_set_long_mode(vis_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(vis_title, VIS_W);
    lv_obj_set_pos(vis_title, VIS_X, 10);

    vis_sub = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_sub, VF(20), 0);
    lv_obj_set_style_text_color(vis_sub, TC(text_dim), 0);
    lv_obj_set_width(vis_sub, VIS_W);
    lv_obj_set_pos(vis_sub, VIS_X, 36);

    /* analyser panel background */
    lv_obj_t *panel = lv_obj_create(vis_scr);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, VIS_W, VIS_H);
    lv_obj_set_pos(panel, VIS_X, VIS_Y);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(panel, TC(panel), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_40, 0);
    lv_obj_set_style_border_color(panel, TC(dialog_border), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_opa(panel, LV_OPA_60, 0);
    lv_obj_set_style_radius(panel, 6, 0);

    /* ---- style 0: rising spectrum bars + peak hold ---- */
    int bw = VIS_BAR_W, gap = VIS_GAP;
    int x0 = (VIS_W - (VIS_BANDS * bw + (VIS_BANDS - 1) * gap)) / 2;
    for (int b = 0; b < VIS_BANDS; b++) {
        vis_bars[b] = lv_obj_create(panel);
        lv_obj_remove_style_all(vis_bars[b]);
        lv_obj_set_size(vis_bars[b], bw, 2);
        lv_obj_set_pos(vis_bars[b], x0 + b * (bw + gap), VIS_BASE - VIS_Y - 2);
        lv_obj_set_style_radius(vis_bars[b], 2, 0);
        lv_obj_set_style_bg_color(vis_bars[b], TC(accent), 0);
        lv_obj_set_style_bg_opa(vis_bars[b], LV_OPA_COVER, 0);
        lv_obj_clear_flag(vis_bars[b], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

        vis_peak[b] = lv_obj_create(panel);
        lv_obj_remove_style_all(vis_peak[b]);
        lv_obj_set_size(vis_peak[b], bw, 3);
        lv_obj_set_pos(vis_peak[b], x0 + b * (bw + gap), VIS_BASE - VIS_Y - 2);
        lv_obj_set_style_radius(vis_peak[b], 1, 0);
        lv_obj_set_style_bg_color(vis_peak[b], TC(text_head), 0);
        lv_obj_set_style_bg_opa(vis_peak[b], LV_OPA_COVER, 0);
        lv_obj_clear_flag(vis_peak[b], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }

    /* ---- style 1: waterfall heat-map (columns = frequency, rows = time) ---- */
    int cw = VIS_W / VIS_HIST_COLS, ch = VIS_H / VIS_HIST_ROWS;
    for (int r = 0; r < VIS_HIST_ROWS; r++) {
        for (int c = 0; c < VIS_HIST_COLS; c++) {
            vis_grid[r][c] = lv_obj_create(panel);
            lv_obj_remove_style_all(vis_grid[r][c]);
            lv_obj_set_size(vis_grid[r][c], cw - 1, ch - 1);
            lv_obj_set_pos(vis_grid[r][c], c * cw, r * ch);
            lv_obj_set_style_bg_color(vis_grid[r][c], TC(bg), 0);
            lv_obj_set_style_bg_opa(vis_grid[r][c], LV_OPA_COVER, 0);
            lv_obj_clear_flag(vis_grid[r][c], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        }
    }

    /* ---- style 2: real waveform curve, drawn as a row of linked dots ---- */
    int wstep = VIS_W / VIS_WAVE_N;
    for (int w = 0; w < VIS_WAVE_N; w++) {
        vis_wave[w] = lv_obj_create(panel);
        lv_obj_remove_style_all(vis_wave[w]);
        lv_obj_set_size(vis_wave[w], wstep + 1, 4);
        lv_obj_set_pos(vis_wave[w], w * wstep, VIS_H / 2);
        lv_obj_set_style_radius(vis_wave[w], 2, 0);
        lv_obj_set_style_bg_color(vis_wave[w], TC(accent), 0);
        lv_obj_set_style_bg_opa(vis_wave[w], LV_OPA_COVER, 0);
        lv_obj_clear_flag(vis_wave[w], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }

    /* ---- style 3: circular radial spectrum ---- */
    vis_ring_core = lv_obj_create(panel);
    lv_obj_remove_style_all(vis_ring_core);
    lv_obj_set_size(vis_ring_core, 16, 16);
    lv_obj_set_pos(vis_ring_core, VIS_W / 2 - 8, VIS_H / 2 - 8);
    lv_obj_set_style_radius(vis_ring_core, 8, 0);
    lv_obj_set_style_bg_color(vis_ring_core, TC(accent), 0);
    lv_obj_set_style_bg_opa(vis_ring_core, LV_OPA_COVER, 0);
    lv_obj_clear_flag(vis_ring_core, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    for (int b = 0; b < VIS_BANDS; b++) {
        vis_ring[b] = lv_obj_create(panel);
        lv_obj_remove_style_all(vis_ring[b]);
        lv_obj_set_size(vis_ring[b], 7, 7);
        lv_obj_set_style_radius(vis_ring[b], 3, 0);
        lv_obj_set_style_bg_color(vis_ring[b], TC(accent), 0);
        lv_obj_set_style_bg_opa(vis_ring[b], LV_OPA_COVER, 0);
        lv_obj_clear_flag(vis_ring[b], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }

    /* ---- style 4: segmented LED level meter ---- */
    int mseg = 24, mw = VIS_W / mseg;
    for (int i = 0; i < mseg; i++) {
        vis_meter_seg[i] = lv_obj_create(panel);
        lv_obj_remove_style_all(vis_meter_seg[i]);
        lv_obj_set_size(vis_meter_seg[i], mw - 2, 4 * VIS_H / 5);
        lv_obj_set_pos(vis_meter_seg[i], i * mw + 1, VIS_H / 10);
        lv_obj_set_style_radius(vis_meter_seg[i], 2, 0);
        lv_obj_set_style_bg_color(vis_meter_seg[i], TC(side), 0);
        lv_obj_set_style_bg_opa(vis_meter_seg[i], LV_OPA_20, 0);
        lv_obj_clear_flag(vis_meter_seg[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }

    /* level meter + quality */
    vis_lvl_lbl = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_lvl_lbl, VF(20), 0);
    lv_obj_set_style_text_color(vis_lvl_lbl, TC(text_dim), 0);
    lv_obj_set_pos(vis_lvl_lbl, VIS_X, VIS_Y + VIS_H + 6);

    vis_level = lv_obj_create(vis_scr);
    lv_obj_remove_style_all(vis_level);
    lv_obj_set_size(vis_level, VIS_W, 10);
    lv_obj_set_pos(vis_level, VIS_X, VIS_Y + VIS_H + 30);
    lv_obj_set_style_radius(vis_level, 5, 0);
    lv_obj_set_style_bg_color(vis_level, TC(side), 0);
    lv_obj_set_style_bg_opa(vis_level, LV_OPA_COVER, 0);
    lv_obj_clear_flag(vis_level, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    vis_q_lbl = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_q_lbl, VF(18), 0);
    lv_obj_set_style_text_color(vis_q_lbl, TC(text), 0);
    lv_obj_set_pos(vis_q_lbl, VIS_X, VIS_Y + VIS_H + 46);

    /* Two-stage buffer gauges: L1 (speaker queue) and L2 (10 s ring) */
    vis_l1_lbl = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_l1_lbl, VF(16), 0);
    lv_obj_set_style_text_color(vis_l1_lbl, TC(text_dim), 0);
    lv_obj_set_pos(vis_l1_lbl, VIS_X, VIS_Y + VIS_H + 70);
    vis_l1_bar = lv_obj_create(vis_scr);
    lv_obj_remove_style_all(vis_l1_bar);
    lv_obj_set_size(vis_l1_bar, VIS_W, 8);
    lv_obj_set_pos(vis_l1_bar, VIS_X, VIS_Y + VIS_H + 90);
    lv_obj_set_style_radius(vis_l1_bar, 4, 0);
    lv_obj_set_style_bg_color(vis_l1_bar, TC(side), 0);
    lv_obj_set_style_bg_opa(vis_l1_bar, LV_OPA_COVER, 0);
    lv_obj_clear_flag(vis_l1_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    vis_l2_lbl = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_l2_lbl, VF(16), 0);
    lv_obj_set_style_text_color(vis_l2_lbl, TC(text_dim), 0);
    lv_obj_set_pos(vis_l2_lbl, VIS_X, VIS_Y + VIS_H + 102);
    vis_l2_bar = lv_obj_create(vis_scr);
    lv_obj_remove_style_all(vis_l2_bar);
    lv_obj_set_size(vis_l2_bar, VIS_W, 8);
    lv_obj_set_pos(vis_l2_bar, VIS_X, VIS_Y + VIS_H + 122);
    lv_obj_set_style_radius(vis_l2_bar, 4, 0);
    lv_obj_set_style_bg_color(vis_l2_bar, TC(side), 0);
    lv_obj_set_style_bg_opa(vis_l2_bar, LV_OPA_COVER, 0);
    lv_obj_clear_flag(vis_l2_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    vis_meta_lbl = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_meta_lbl, VF(16), 0);
    lv_obj_set_style_text_color(vis_meta_lbl, TC(text_dim), 0);
    lv_obj_set_pos(vis_meta_lbl, VIS_X, VIS_Y + VIS_H + 138);
    lv_obj_set_width(vis_meta_lbl, VIS_W);
    lv_label_set_long_mode(vis_meta_lbl, LV_LABEL_LONG_DOT);

    vis_style_lbl = lv_label_create(vis_scr);
    lv_obj_set_style_text_font(vis_style_lbl, VF(16), 0);
    lv_obj_set_style_text_color(vis_style_lbl, TC(accent), 0);
    lv_obj_set_pos(vis_style_lbl, VIS_X, VIS_Y + VIS_H + 160);
    lv_obj_set_width(vis_style_lbl, VIS_W);
}

/* style caption strings */
static const char *vis_style_name(int s) {
    switch (s) {
        case VIS_STYLE_WATERFALL: return _("Waterfall");
        case VIS_STYLE_WAVE:      return _("Wave");
        case VIS_STYLE_RING:      return _("Ring");
        case VIS_STYLE_METER:     return _("Meter");
        default:                  return _("Spectrum");
    }
}

/* Hide/show an object without the set_hidden helper (may be absent in this LVGL). */
static inline void vis_hide(lv_obj_t *o, bool hide) {
    if (!o) return;
    if (hide) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    else      lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* Show only the objects belonging to the selected style. */
static void vis_style_visibility(void) {
    bool spec = vis_style == VIS_STYLE_SPECTRUM;
    bool wf   = vis_style == VIS_STYLE_WATERFALL;
    bool wav  = vis_style == VIS_STYLE_WAVE;
    bool ring = vis_style == VIS_STYLE_RING;
    bool met  = vis_style == VIS_STYLE_METER;
    for (int b = 0; b < VIS_BANDS; b++) {
        vis_hide(vis_bars[b], !spec);
        vis_hide(vis_peak[b], !spec);
        vis_hide(vis_ring[b], !ring);
    }
    for (int r = 0; r < VIS_HIST_ROWS; r++)
        for (int c = 0; c < VIS_HIST_COLS; c++)
            vis_hide(vis_grid[r][c], !wf);
    for (int w = 0; w < VIS_WAVE_N; w++)
        vis_hide(vis_wave[w], !wav);
    for (int i = 0; i < 24; i++)
        vis_hide(vis_meter_seg[i], !met);
    vis_hide(vis_ring_core, !ring);
}

/* helper: set a small gauge fill (creates its child once) */
static void vis_gauge_fill(lv_obj_t *bar, int w, int h, lv_color_t c) {
    lv_obj_t *fill = lv_obj_get_child(bar, 0);
    if (!fill) {
        fill = lv_obj_create(bar);
        lv_obj_remove_style_all(fill);
        lv_obj_clear_flag(fill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_set_size(fill, w, h);
    lv_obj_set_style_radius(fill, h / 2, 0);
    lv_obj_set_style_bg_color(fill, c, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
}

static void vis_timer_cb(lv_timer_t *t) {
    (void)t;
    if (!vis_on || !vis_scr) return;
    /* Analyse on the GUI thread (never the player), then redraw. */
    bool fresh = atomic_exchange(&vis_raw_ready, false);
    atomic_store(&vis_updated, false);
    if (!fresh) return;
    vis_analyze();

    static float peaks[VIS_BANDS];
    int maxh = VIS_H - 34;
    int mid  = (VIS_BASE - VIS_Y) / 2;

    switch (vis_style) {
        /* ---- 0: rising spectrum bars + falling peak markers ---- */
        case VIS_STYLE_SPECTRUM: {
            for (int b = 0; b < VIS_BANDS; b++) {
                float v = vis_frame.bands[b];
                int h = (int)(v * maxh); if (h < 2) h = 2;
                lv_obj_set_height(vis_bars[b], h);
                lv_obj_set_y(vis_bars[b], (VIS_BASE - VIS_Y) - h);
                lv_obj_set_style_bg_color(vis_bars[b], vis_bar_color(b, v), 0);
                if (v >= peaks[b]) peaks[b] = v; else peaks[b] -= 0.02f;
                if (peaks[b] < v) peaks[b] = v; if (peaks[b] < 0) peaks[b] = 0;
                lv_obj_set_y(vis_peak[b], (VIS_BASE - VIS_Y) - (int)(peaks[b] * maxh) - 3);
                lv_obj_set_style_bg_opa(vis_peak[b], peaks[b] > 0.02f ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            }
            break;
        }
        /* ---- 1: waterfall: newest spectrum at row 0, older rows scroll down ---- */
        case VIS_STYLE_WATERFALL: {
            static float hist[VIS_HIST_ROWS][VIS_HIST_COLS];
            for (int r = VIS_HIST_ROWS - 1; r > 0; r--)
                memmove(hist[r], hist[r - 1], sizeof(hist[r]));
            for (int c = 0; c < VIS_HIST_COLS; c++) {
                int b = c * VIS_BANDS / VIS_HIST_COLS;
                hist[0][c] = vis_frame.bands[b];
            }
            for (int r = 0; r < VIS_HIST_ROWS; r++) {
                for (int c = 0; c < VIS_HIST_COLS; c++) {
                    float v = hist[r][c];
                    /* newest bright, older dimmed; hue blue->cyan->green->yellow->red */
                    float fade = 1.0f - (float)r / (VIS_HIST_ROWS + 2);
                    uint16_t hue = (uint16_t)((1.0f - v) * 240.0f) % 360;
                    lv_color_t col = lv_color_hsv_to_rgb(hue, 90, (uint8_t)(100 * fade * (0.35f + 0.65f * v)));
                    lv_obj_set_style_bg_color(vis_grid[r][c], col, 0);
                }
            }
            break;
        }
        /* ---- 2: real audio waveform as a linked dot curve ---- */
        case VIS_STYLE_WAVE: {
            int amp = VIS_H / 2 - 6;
            for (int w = 0; w < VIS_WAVE_N; w++) {
                float s = vis_frame.wave[w];
                int y = mid - (int)(s * amp) - 2;
                if (y < 2) y = 2; else if (y > VIS_H - 6) y = VIS_H - 6;
                lv_obj_set_y(vis_wave[w], y);
                uint16_t hue = s >= 0 ? 175 : 210;             /* cyan up, blue down */
                lv_obj_set_style_bg_color(vis_wave[w], lv_color_hsv_to_rgb(hue, 85, 100), 0);
                int hh = 3 + (int)(fabsf(s) * 5);
                lv_obj_set_height(vis_wave[w], hh);
            }
            break;
        }
        /* ---- 3: circular radial spectrum, spokes around a pulsing core ---- */
        case VIS_STYLE_RING: {
            const float PI = 3.14159265f;
            int cx = VIS_W / 2, cy = VIS_H / 2;
            int r0 = 22, span = VIS_H / 2 - r0 - 6;
            for (int b = 0; b < VIS_BANDS; b++) {
                float v = vis_frame.bands[b];
                float a = (float)b * 2.0f * PI / VIS_BANDS - PI / 2;
                int rad = r0 + (int)(v * span);
                int x = cx + (int)(cosf(a) * rad) - 3;
                int y = cy + (int)(sinf(a) * rad) - 3;
                lv_obj_set_pos(vis_ring[b], x, y);
                lv_obj_set_style_bg_color(vis_ring[b], vis_bar_color(b, v), 0);
            }
            int cr = 12 + (int)(vis_frame.level * 14);
            lv_obj_set_size(vis_ring_core, cr, cr);
            lv_obj_set_pos(vis_ring_core, cx - cr / 2, cy - cr / 2);
            lv_obj_set_style_bg_color(vis_ring_core, lv_color_hsv_to_rgb(190, 70, 100), 0);
            break;
        }
        /* ---- 4: segmented LED level meter, green->amber->red ---- */
        case VIS_STYLE_METER: {
            int lit = (int)(vis_frame.level * 24);
            if (lit > 24) lit = 24;
            for (int i = 0; i < 24; i++) {
                if (i < lit) {
                    lv_color_t col = i >= 20 ? lv_color_hsv_to_rgb(0, 90, 100) :
                                     i >= 15 ? lv_color_hsv_to_rgb(45, 90, 100) :
                                              lv_color_hsv_to_rgb(130, 85, 100);
                    lv_obj_set_style_bg_color(vis_meter_seg[i], col, 0);
                    lv_obj_set_style_bg_opa(vis_meter_seg[i], LV_OPA_COVER, 0);
                } else {
                    lv_obj_set_style_bg_opa(vis_meter_seg[i], LV_OPA_20, 0);
                }
            }
            break;
        }
    }

    /* level bar */
    int lv_w = (int)(vis_frame.level * VIS_W);
    if (lv_w < 4) lv_w = 4;
    vis_gauge_fill(vis_level, lv_w, 10, vis_bar_color(0, vis_frame.level));

    const char *state = pstate == P_PLAYING ? _("Playing") : pstate == P_CONNECTING ? _("Connecting") : _("Stopped");
    lv_label_set_text_fmt(vis_lvl_lbl, "%s   %d%%", state, (int)(vis_frame.level * 100));

    int q = (int)(vis_frame.quality * 100);
    if (q > 100) q = 100;
    const char *qtxt = q >= 85 ? _("Excellent") : q >= 65 ? _("Good") : q >= 40 ? _("Fair") : _("Poor");
    lv_label_set_text_fmt(vis_q_lbl, "%s: %s", _("Quality"), qtxt);

    /* L1 gauge: speaker queue, 0..2000 ms */
    int l1 = vis_frame.delay_ms;
    if (l1 < 0) l1 = 0; if (l1 > 2000) l1 = 2000;
    int l1w = (int)((long)l1 * VIS_W / 2000);
    if (l1w < 2) l1w = 2;
    vis_gauge_fill(vis_l1_bar, l1w, 8, lv_color_hsv_to_rgb(200, 80, 100));
    lv_label_set_text_fmt(vis_l1_lbl, "L1 %s: %d / 2000 ms", _("Buffer"), l1);

    /* L2 gauge: 10 s application ring */
    int l2 = vis_frame.l2_ms;
    if (l2 < 0) l2 = 0; if (l2 > RING_SEC * 1000) l2 = RING_SEC * 1000;
    int l2w = (int)((long)l2 * VIS_W / (RING_SEC * 1000));
    if (l2w < 2) l2w = 2;
    vis_gauge_fill(vis_l2_bar, l2w, 8, lv_color_hsv_to_rgb(130, 85, 100));
    lv_label_set_text_fmt(vis_l2_lbl, "L2 %s: %d / %d s", _("Buffer"), l2 / 1000, RING_SEC);

    /* bitrate from the status detail, e.g. "MP3 128 kbps" (GUI thread owns pdetail) */
    static int last_kbps;
    if (pdetail[0]) {
        const char *p = strstr(pdetail, "kbps");
        if (p) {
            const char *qq = p;
            while (qq > pdetail && qq[-1] >= '0' && qq[-1] <= '9') qq--;
            if (qq < p) { int v = atoi(qq); if (v > 0 && v < 10000) last_kbps = v; }
        }
    }
    char meta[160];
    if (last_kbps > 0)
        snprintf(meta, sizeof(meta), "%s  |  %d kbps  |  %s", playing.name, last_kbps, pdetail);
    else
        snprintf(meta, sizeof(meta), "%s  |  %s", playing.name, pdetail);
    if (strcmp(lv_label_get_text(vis_meta_lbl), meta)) lv_label_set_text(vis_meta_lbl, meta);
}

static void vis_show(bool on) {
    if (!vis_scr) return;
    if (on == vis_on) return;
    vis_on = on;
    if (on) {
        memset(&vis_frame, 0, sizeof(vis_frame));
        for (int b = 0; b < VIS_BANDS; b++) {
            lv_obj_set_height(vis_bars[b], 2);
            lv_obj_set_y(vis_bars[b], VIS_BASE - VIS_Y - 2);
        }
        lv_label_set_text(vis_title, playing.name[0] ? playing.name : _("Now playing"));
        lv_label_set_text(vis_sub, ptitle[0] ? ptitle : _("Internet stream"));
        lv_obj_clear_flag(vis_scr, LV_OBJ_FLAG_HIDDEN);
        if (!vis_timer) vis_timer = lv_timer_create(vis_timer_cb, 60, NULL);
        backlight_viewers(true);   /* keep the panel lit, no screensaver over the visualiser */
    } else {
        lv_obj_add_flag(vis_scr, LV_OBJ_FLAG_HIDDEN);
        if (vis_timer) { lv_timer_del(vis_timer); vis_timer = NULL; }
        atomic_store(&vis_updated, false);
        backlight_viewers(false);  /* restore the normal idle/screensaver behaviour */
    }
}

static void vis_update(void) {
    if (!vis_on || !vis_scr) return;
    if (playing.name[0]) lv_label_set_text(vis_title, playing.name);
    if (ptitle[0]) lv_label_set_text(vis_sub, ptitle);
}

/* Refresh the style caption, switch visible objects, redraw on next frame. */
static void vis_style_apply(void) {
    if (vis_style_lbl)
        lv_label_set_text_fmt(vis_style_lbl, "%s %d/%d: %s   < >", _("Style"), vis_style + 1,
                              VIS_STYLE_COUNT, vis_style_name(vis_style));
    vis_style_visibility();
    atomic_store(&vis_updated, true);
}

/* ---------- lifecycle ---------- */

static void construct_cb(lv_obj_t *parent) {
    dialog.obj = dialog_init(parent);
    app_frame_create(&frame, dialog.obj);
    lv_label_set_recolor(frame.head_left, false);
    lv_label_set_recolor(frame.head_right, false);
    lv_label_set_long_mode(frame.head_left, LV_LABEL_LONG_DOT);
    lv_label_set_recolor(frame.status, false);
    every = ffmpeg_here();
    load_favs();
    lv_label_set_text(frame.status, "1150 stations - Fav+ saves, Favs browses favourites");

    body = lv_obj_create(dialog.obj);
    lv_obj_remove_style_all(body);
    app_frame_body(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    now_lbl = lv_label_create(body);
    lv_obj_set_style_text_font(now_lbl, VF(24), 0);
    lv_obj_set_style_text_color(now_lbl, TC(text), 0);
    lv_label_set_long_mode(now_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(now_lbl, 12, 4);
    lv_obj_set_width(now_lbl, APP_FRAME_W - 24);
    lv_obj_add_flag(now_lbl, LV_OBJ_FLAG_CLICKABLE);

    info_lbl = lv_label_create(body);
    lv_obj_set_style_text_font(info_lbl, VF(20), 0);
    lv_obj_set_style_text_color(info_lbl, TC(text_dim), 0);
    lv_label_set_long_mode(info_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_pos(info_lbl, 12, 34);
    lv_obj_set_width(info_lbl, APP_FRAME_W - 24);

    table = lv_table_create(body);
    lv_obj_remove_style(table, NULL, LV_STATE_ANY | LV_PART_MAIN);
    lv_obj_set_pos(table, 0, NOW_H);
    lv_obj_set_size(table, APP_FRAME_W - 2, TABLE_H);
    lv_obj_set_style_bg_opa(table, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_side(table, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
    lv_obj_set_style_border_width(table, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(table, TC(dialog_border), LV_PART_MAIN);
    lv_obj_set_style_border_opa(table, 96, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(table, 2, LV_PART_MAIN);
    lv_obj_set_style_border_width(table, 0, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(table, LV_OPA_TRANSP, LV_PART_ITEMS);
    lv_obj_set_style_text_font(table, VF(22), LV_PART_ITEMS);
    lv_obj_set_style_text_color(table, TC(text), LV_PART_ITEMS);
    lv_obj_set_style_pad_ver(table, 3, LV_PART_ITEMS);
    lv_obj_set_style_pad_hor(table, 8, LV_PART_ITEMS);
    lv_obj_set_scroll_dir(table, LV_DIR_VER);
    lv_table_set_col_cnt(table, 2);
    lv_table_set_col_width(table, 0, APP_FRAME_W - 4 - INFO_W);
    lv_table_set_col_width(table, 1, INFO_W);
    lv_obj_add_event_cb(table, table_draw_cb, LV_EVENT_DRAW_PART_BEGIN, NULL);
    lv_obj_add_event_cb(table, table_click_cb, LV_EVENT_CLICKED, NULL);

    lv_group_add_obj(keyboard_group, dialog.obj);
    lv_obj_add_event_cb(dialog.obj, key_cb, LV_EVENT_KEY, NULL);
    lv_obj_add_event_cb(dialog.obj, click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(dialog.obj, radio_tx_cb, EVENT_RADIO_TX, NULL);
    voice_focus_quiet(dialog.obj);
    lv_group_focus_obj(dialog.obj);
    lv_group_set_editing(keyboard_group, true);

    kbd_open = false;
    pstate   = P_IDLE;
    pdetail[0] = ptitle[0] = 0;
    memset(&playing, 0, sizeof(playing));

    vis_init_freqs();
    atomic_store(&vis_updated, false);
    vis_on = false;
    vis_style_load();
    vis_build(dialog.obj);
    vis_style_apply();
    lv_obj_add_event_cb(now_lbl, now_click_cb, LV_EVENT_CLICKED, NULL);

    open_regions();
    status_timer = lv_timer_create(status_timer_cb, 500, NULL);
}

static void destruct_cb(void) {
    stop_play();
    if (status_timer) {
        lv_timer_del(status_timer);
        status_timer = NULL;
    }
    if (vis_timer) { lv_timer_del(vis_timer); vis_timer = NULL; }
    if (vis_on) backlight_viewers(false);   /* restore screensaver if closed while full-screen */
    vis_on = false;
    vis_scr = NULL;
    play_gen++;
    body = now_lbl = info_lbl = table = NULL;
}
