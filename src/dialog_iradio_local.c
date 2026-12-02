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
#include "smeter.h"
#include "styles.h"
#include "theme.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

static void play_done_cb(void *arg);

static void *play_thread(void *arg) {
    play_job_t  job = *(play_job_t *)arg;
    play_done_t done = {.gen = job.gen, .why = END_HELPER};
    char       *argv[] = {(char *)HELPER, (char *)"play", job.url, job.uuid[0] ? job.uuid : NULL, NULL};
    int         fd;
    bool        started = false;

    free(arg);
    audio_listen_begin(AUDIO_USER_STATION);

    pid_t pid = spawn_helper(argv, &fd);

    if (pid <= 0) {
        done.why = END_SPAWN;
    } else {
        union {
            int16_t s[2048];
            uint8_t b[4096];
        } buf;
        size_t have = 0;

        while (true) {
            if (!keep_playing()) {
                done.why = atomic_load(&play_on) ? END_TX : END_USER;
                break;
            }
            struct pollfd p = {.fd = fd, .events = POLLIN};
            int           r = poll(&p, 1, POLL_MS);
            if (r <= 0) continue;
            ssize_t n = read(fd, buf.b + have, sizeof(buf.b) - have);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (n <= 0) break;
            have += n;
            if (have < 2) continue;
            if (!started) {
                audio_listen_open(AUDIO_USER_STATION);
                if (keep_playing()) meter_audio_begin();
                started = true;
            }
            int res = audio_listen_play(AUDIO_USER_STATION, buf.s, have / 2, keep_playing, STALL_MS);
            if (res == 0) meter_audio_feed(buf.s, have / 2, audio_listen_delay_ms(AUDIO_USER_STATION));
            if (res == -1) {
                done.why = atomic_load(&play_on) ? END_TX : END_USER;
                break;
            }
            if (res == -2 || res == -3) {
                done.why = res == -2 ? END_STALL : END_WRITE;
                break;
            }
            if (have & 1) buf.b[0] = buf.b[have - 1];
            have &= 1;
        }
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
        pstate = P_PLAYING;
        snprintf(pdetail, sizeof(pdetail), "%s", line[1]);
        snprintf(ptitle, sizeof(ptitle), "%s", line[2]);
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
    show_state();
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
        case LV_KEY_LEFT: case LV_KEY_UP:    move_sel(-1); break;
        case LV_KEY_RIGHT: case LV_KEY_DOWN: move_sel(1); break;
        case LV_KEY_ENTER: press(); break;
        case LV_KEY_ESC:
            if (local_phase == LP_STATIONS || local_phase == LP_FAV) open_types();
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
    open_regions();
    status_timer = lv_timer_create(status_timer_cb, 500, NULL);
}

static void destruct_cb(void) {
    stop_play();
    if (status_timer) {
        lv_timer_del(status_timer);
        status_timer = NULL;
    }
    play_gen++;
    body = now_lbl = info_lbl = table = NULL;
}
