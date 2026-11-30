/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * OpenX6X00 - HF Now (APP > HF Now): the shortwave broadcast frequencies on air at the
 * current UTC time, read from the EiBi schedule (broadcast_db.c). Each row is one 5 kHz
 * frequency with the station(s), language, target area and transmitter country. Select a
 * row and press Enter to tune (AM) and listen. The window keeps each band's settings as
 * band_keep does for the Scanner; closing restores the radio where it was.
 *
 * Copyright (c) 2026
 */

#include "dialog_hfnow.h"

#include "app_frame.h"
#include "band_keep.h"
#include "broadcast_db.h"
#include "button_bar.h"
#include "cfg/cfg_api.h"
#include "fonts/font_select.h"
#include "gui_events.h"
#include "key_input.h"
#include "keyboard.h"
#include "msg_box.h"
#include "radio.h"
#include "styles.h"
#include "theme.h"
#include "voice.h"
#include "voice_focus.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_ROWS   (BROADCAST_ON_AIR_MAX)
#define ROW_STATION 200
#define ROW_LANG    60
#define ROW_TARGET  80
#define ROW_TX      40

/* One merged row: all schedules on air at this frequency joined together. */
typedef struct {
    int32_t freq;                       /* Hz, 5 kHz grid */
    char    station[ROW_STATION];
    char    lang[ROW_LANG];
    char    target[ROW_TARGET];
    char    tx[ROW_TX];
} hf_row_t;

static hf_row_t     *rows;
static int           rows_n;
static int           sel;
static lv_obj_t     *body, *table, *head_lbl, *info_lbl;
static lv_timer_t   *timer;
static time_t        built_min;          /* the UTC minute the list was built */
static app_frame_t   frame;

static void construct_cb(lv_obj_t *parent);
static void destruct_cb(void);
static void key_cb(lv_event_t *e);
static void show(void);

static void refresh_cb(button_data_t *b);
static void tune_cb(button_data_t *b);

static button_data_t btn_tune    = {.type = BTN_TEXT, .label = "Tune", .press = tune_cb};
static button_data_t btn_refresh = {.type = BTN_TEXT, .label = "Refresh", .press = refresh_cb};

static buttons_page_t btn_page = {
    .items = {&btn_tune, &btn_refresh},
};

static dialog_t dialog = {
    .run          = false,
    .construct_cb = construct_cb,
    .destruct_cb  = destruct_cb,
    .key_cb       = key_cb,
    .btn_page     = &btn_page,
    .restore_radio = true,
};

dialog_t *dialog_hfnow = &dialog;

/* Append a unique token to a joined field, separated by " / ". */
static void join_unique(char *dst, size_t cap, const char *v) {
    if (!v || !v[0]) return;
    /* already present as a whole token */
    const char *p = dst;
    while (*p) {
        while (*p == ' ' || *p == '/') p++;
        size_t len = strcspn(p, "/");
        if (len == strlen(v) && !strncmp(p, v, len)) return;
        p += len;
    }
    size_t used = strlen(dst);
    if (used >= cap - 1) return;
    const char *sep = used ? " / " : "";
    size_t room = cap - used - 1;
    snprintf(dst + used, room + 1, "%s%s", sep, v);
}

/* Build the merged list from the on-air EiBi details (already sorted by frequency). */
static void build_list(void) {
    static broadcast_match_t *det;
    if (!det) det = malloc(BROADCAST_ON_AIR_MAX * sizeof(*det));
    if (!det) { rows_n = 0; return; }

    size_t n = broadcast_db_on_air_details(det, BROADCAST_ON_AIR_MAX);
    if (!rows) rows = malloc(MAX_ROWS * sizeof(*rows));
    if (!rows) { rows_n = 0; return; }

    rows_n = 0;
    int32_t cur_freq = -1;
    for (size_t i = 0; i < n && rows_n < MAX_ROWS; i++) {
        broadcast_match_t *m = &det[i];
        int32_t hz = (int32_t)llround(m->freq_khz * 1000.0);
        if (hz != cur_freq) {
            hf_row_t *r = &rows[rows_n++];
            memset(r, 0, sizeof(*r));
            r->freq = hz;
            cur_freq = hz;
        }
        hf_row_t *r = &rows[rows_n - 1];
        join_unique(r->station, sizeof(r->station), m->station);
        join_unique(r->lang,    sizeof(r->lang),    m->language);
        join_unique(r->target,  sizeof(r->target),  m->target);
        join_unique(r->tx,      sizeof(r->tx),      m->itu);
    }
    if (sel >= rows_n) sel = rows_n ? 0 : 0;
}

static void freq_text(int32_t hz, char *buf, size_t cap) {
    if (hz % 1000000 == 0)
        snprintf(buf, cap, "%u MHz", (unsigned)(hz / 1000000));
    else
        snprintf(buf, cap, "%.3f MHz", hz / 1000000.0);
}

static void update_header(void) {
    char t[32];
    time_t now = time(NULL);
    struct tm utc;
    gmtime_r(&now, &utc);
    strftime(t, sizeof(t), "%Y-%m-%d %H:%M", &utc);
    char line[160];
    snprintf(line, sizeof(line), "HF Now - %s UTC - %d frequencies", t, rows_n);
    lv_label_set_text(head_lbl, line);
}

static void update_info(void) {
    if (!info_lbl) return;
    if (!rows_n || sel < 0 || sel >= rows_n) {
        lv_label_set_text(info_lbl, "No stations on air at this UTC time");
        return;
    }
    hf_row_t *r = &rows[sel];
    char f[32];
    freq_text(r->freq, f, sizeof(f));
    char line[512];
    snprintf(line, sizeof(line), "%s | %s | Lang: %s | To: %s | TX: %s",
             f, r->station, r->lang[0] ? r->lang : "-",
             r->target[0] ? r->target : "-", r->tx[0] ? r->tx : "-");
    lv_label_set_text(info_lbl, line);
}

static void table_fill(void) {
    if (!table) return;
    int n = rows_n;
    lv_table_set_row_cnt(table, n ? n : 1);
    if (!n) {
        lv_table_set_cell_value(table, 0, 0, "-");
        for (int c = 1; c < 5; c++) lv_table_set_cell_value(table, 0, c, "");
        return;
    }
    char f[32];
    for (int i = 0; i < n; i++) {
        hf_row_t *r = &rows[i];
        freq_text(r->freq, f, sizeof(f));
        lv_table_set_cell_value_fmt(table, i, 0, "%s", f);
        lv_table_set_cell_value_fmt(table, i, 1, "%s", r->station);
        lv_table_set_cell_value_fmt(table, i, 2, "%s", r->lang);
        lv_table_set_cell_value_fmt(table, i, 3, "%s", r->target);
        lv_table_set_cell_value_fmt(table, i, 4, "%s", r->tx);
        for (int c = 0; c < 5; c++) lv_table_add_cell_ctrl(table, i, c, LV_TABLE_CELL_CTRL_TEXT_CROP);
    }
}

static void show(void) {
    if (!dialog.run || !table) return;
    table_fill();
    update_header();
    update_info();
    lv_obj_invalidate(table);
}

static void draw_cb(lv_event_t *e) {
    lv_obj_draw_part_dsc_t *dsc = lv_event_get_draw_part_dsc(e);
    if (dsc->part != LV_PART_ITEMS || !rows_n) return;
    int row = dsc->id / 5;
    if (row != sel) return;
    dsc->rect_dsc->bg_opa       = LV_OPA_COVER;
    dsc->rect_dsc->bg_color     = TC(sel_bg);
    dsc->rect_dsc->border_color = TC(sel_border);
    dsc->rect_dsc->border_width = 1;
    dsc->label_dsc->color       = TC(sel_text);
}

static void move_sel(int d) {
    if (!rows_n) return;
    sel = (sel + d + rows_n) % rows_n;
    lv_obj_invalidate(table);
    update_info();
    char f[32], text[96];
    freq_text(rows[sel].freq, f, sizeof(f));
    snprintf(text, sizeof(text), "%s, %s, %d of %d", f, rows[sel].station, sel + 1, rows_n);
    voice_say_clean(text, true);
}

static void tune_freq(void) {
    if (!rows_n || sel < 0 || sel >= rows_n) return;
    if (radio_get_state() != RADIO_RX) {
        msg_update_text_fmt("%s", "HF Now: not while transmitting");
        return;
    }
    int32_t freq = rows[sel].freq;
    band_keep_tune(freq);
    cparam_i_set(cfg_fg_freq, freq);
    if (cparam_i_get(cfg_cur_mode) != radio_mode_am) cparam_i_set(cfg_cur_mode, radio_mode_am);
    char f[32], text[64];
    freq_text(freq, f, sizeof(f));
    snprintf(text, sizeof(text), "Tuned %s", f);
    voice_say_clean(text, true);
    lv_label_set_text(frame.status, text);
}

static void tick_cb(lv_timer_t *t) {
    (void)t;
    /* Rebuild automatically when the UTC minute changes so the "on air now" list stays current. */
    time_t now = time(NULL) / 60;
    if (now != built_min) {
        int old = sel;
        build_list();
        if (old < rows_n) sel = old;
        built_min = now;
        show();
    }
}

static void key_cb(lv_event_t *e) {
    uint32_t key = *((uint32_t *)lv_event_get_param(e));
    switch (key) {
        case LV_KEY_LEFT: case LV_KEY_UP:    move_sel(-1); break;
        case LV_KEY_RIGHT: case LV_KEY_DOWN: move_sel(1); break;
        case LV_KEY_ENTER:                   tune_freq(); break;
        case LV_KEY_ESC:                     dialog_destruct(); break;
        case KEY_VOL_LEFT_EDIT: case KEY_VOL_LEFT_SELECT:  radio_change_vol(-1); break;
        case KEY_VOL_RIGHT_EDIT: case KEY_VOL_RIGHT_SELECT: radio_change_vol(1); break;
        default: break;
    }
}

static void click_cb(lv_event_t *e) {
    (void)e;
    lv_indev_t *indev = lv_indev_get_act();
    if (indev && lv_indev_get_type(indev) == LV_INDEV_TYPE_ENCODER) tune_freq();
}

static void table_click_cb(lv_event_t *e) {
    uint16_t r, c;
    (void)e;
    lv_table_get_selected_cell(table, &r, &c);
    if (r == LV_TABLE_CELL_NONE || r >= rows_n) return;
    sel = r;
    tune_freq();
    lv_obj_invalidate(table);
}

static void tune_cb(button_data_t *b) {
    (void)b;
    tune_freq();
}

static void refresh_cb(button_data_t *b) {
    (void)b;
    int old = sel;
    build_list();
    if (old < rows_n) sel = old;
    built_min = time(NULL) / 60;
    show();
}

static void construct_cb(lv_obj_t *parent) {
    dialog.obj = dialog_init(parent);
    app_frame_create(&frame, dialog.obj);
    lv_label_set_recolor(frame.head_left, false);
    lv_label_set_recolor(frame.head_right, false);
    lv_label_set_long_mode(frame.head_left, LV_LABEL_LONG_DOT);
    lv_label_set_recolor(frame.status, false);

    body = lv_obj_create(dialog.obj);
    lv_obj_remove_style_all(body);
    app_frame_body(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    head_lbl = lv_label_create(body);
    lv_obj_set_style_text_font(head_lbl, &sony_22, 0);
    lv_obj_set_style_text_color(head_lbl, TC(text_head), 0);
    lv_obj_set_width(head_lbl, APP_FRAME_W - 24);
    lv_obj_set_pos(head_lbl, 12, 4);

    info_lbl = lv_label_create(body);
    lv_obj_set_style_text_font(info_lbl, &sony_18, 0);
    lv_obj_set_style_text_color(info_lbl, TC(text_dim), 0);
    lv_label_set_long_mode(info_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(info_lbl, APP_FRAME_W - 24);
    lv_obj_set_pos(info_lbl, 12, 34);

    table = lv_table_create(body);
    lv_obj_remove_style(table, NULL, LV_STATE_ANY | LV_PART_MAIN);
    lv_obj_set_pos(table, 0, 64);
    lv_obj_set_size(table, APP_FRAME_W - 2, APP_FRAME_BODY_H - 64);
    lv_obj_set_style_bg_opa(table, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_side(table, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
    lv_obj_set_style_border_width(table, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(table, TC(dialog_border), LV_PART_MAIN);
    lv_obj_set_style_border_opa(table, 96, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(table, 2, LV_PART_MAIN);
    lv_obj_set_style_border_width(table, 0, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(table, LV_OPA_TRANSP, LV_PART_ITEMS);
    lv_obj_set_style_text_font(table, &sony_18, LV_PART_ITEMS);
    lv_obj_set_style_text_color(table, TC(text), LV_PART_ITEMS);
    lv_obj_set_style_pad_ver(table, 3, LV_PART_ITEMS);
    lv_obj_set_style_pad_hor(table, 6, LV_PART_ITEMS);
    lv_obj_set_scroll_dir(table, LV_DIR_VER);
    lv_table_set_col_cnt(table, 5);
    lv_table_set_col_width(table, 0, 108);   /* frequency */
    lv_table_set_col_width(table, 1, 320);   /* station */
    lv_table_set_col_width(table, 2, 96);    /* language */
    lv_table_set_col_width(table, 3, 150);   /* target area */
    lv_table_set_col_width(table, 4, 80);    /* transmitter country */
    lv_obj_add_event_cb(table, draw_cb, LV_EVENT_DRAW_PART_BEGIN, NULL);
    lv_obj_add_event_cb(table, table_click_cb, LV_EVENT_CLICKED, NULL);

    lv_group_add_obj(keyboard_group, dialog.obj);
    lv_obj_add_event_cb(dialog.obj, key_cb, LV_EVENT_KEY, NULL);
    lv_obj_add_event_cb(dialog.obj, click_cb, LV_EVENT_CLICKED, NULL);
    voice_focus_quiet(dialog.obj);
    lv_group_focus_obj(dialog.obj);
    lv_group_set_editing(keyboard_group, true);

    band_keep_begin();
    sel = 0;
    build_list();
    built_min = time(NULL) / 60;
    lv_label_set_text(frame.status, "Enter to tune - Refresh for current UTC");
    show();
    timer = lv_timer_create(tick_cb, 1000, NULL);
}

static void destruct_cb(void) {
    if (timer) {
        lv_timer_del(timer);
        timer = NULL;
    }
    band_keep_end();
    body = head_lbl = info_lbl = table = NULL;
}
