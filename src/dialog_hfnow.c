/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * OpenX6X00 - HF Now (APP > HF Now): the shortwave broadcast frequencies on air at the
 * current UTC time, read from the EiBi schedule (broadcast_db.c). Each row is one 5 kHz
 * frequency with the station(s), language, target area and transmitter country. Select a
 * row and press Enter to tune (AM) and listen. The window keeps each band's settings as
 * band_keep does for the Scanner; closing restores the radio where it was.
 *
 * On entry it tests each frequency in turn: tune, let the receiver settle, read the S-meter,
 * mark the ones with a signal. The list scrolls to the frequency under test and tested
 * frequencies are coloured by signal strength. Manual key/stick input stops the test.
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
#include "lvgl/lvgl.h"
#include "meter.h"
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
#include <strings.h>
#include <time.h>

#define MAX_ROWS   (BROADCAST_ON_AIR_MAX)
#define ROW_STATION 200
#define ROW_LANG    120
#define ROW_TARGET  160
#define ROW_TX       96

#define TEST_TICK_MS    20      /* the LVGL timer period, also the reading interval */
#define TEST_SETTLE_MS  140     /* receiver settle after a retune */
#define TEST_READ_MS    220     /* peak-hold window on each frequency */

/* EiBi uses short codes in the Lng, Target and ITU columns. Show them in Chinese; anything
 * not in these tables is shown exactly as the schedule has it. */
typedef struct { const char *code, *zh; } zh_pair_t;

static const zh_pair_t LANG_ZH[] = {
    {"M", "普通话"}, {"E", "英语"}, {"S", "西班牙语"}, {"K", "韩语"}, {"F", "法语"},
    {"R", "俄语"}, {"J", "日语"}, {"VN", "越南语"}, {"A", "阿拉伯语"}, {"TB", "藏语"},
    {"D", "德语"}, {"FS", "波斯语"}, {"P", "葡萄牙语"}, {"NO", "挪威语"}, {"UI", "维吾尔语"},
    {"DR", "达里语"}, {"PS", "普什图语"}, {"CA", "加泰罗尼亚语"}, {"HA", "豪萨语"},
    {"MO", "蒙古语"}, {"HI", "印地语"}, {"I", "意大利语"}, {"BR", "缅甸语"},
    {"RO", "罗马尼亚语"}, {"KZ", "哈萨克语"}, {"HK", "客家话"}, {"TU", "土耳其语"},
    {"IN", "印尼语"}, {"SO", "索马里语"}, {"UR", "乌尔都语"}, {"BE", "白俄罗斯语"},
    {"UK", "乌克兰语"}, {"NL", "荷兰语"}, {"KH", "高棉语"}, {"AH", "阿姆哈拉语"},
    {"OO", "奥罗莫语"}, {"T", "泰语"}, {"FI", "芬兰语"}, {"SWA", "斯瓦希里语"},
    {"BSL", "波斯尼亚语"}, {"TIG", "提格利尼亚语"}, {"TAM", "泰米尔语"}, {"GR", "希腊语"},
    {"LAO", "老挝语"}, {"NE", "尼泊尔语"}, {"EO", "世界语"}, {"TAG", "他加禄语"},
    {"BU", "保加利亚语"}, {"AR", "亚美尼亚语"}, {"CR", "克罗地亚语"}, {"SR", "塞尔维亚语"},
    {"TJ", "塔吉克语"}, {"HR", "希伯来语"}, {"PO", "波兰语"}, {"SUD", "苏丹语"},
    {"SEF", "塞索托语"}, {"KG", "吉尔吉斯语"}, {"AF", "南非荷兰语"}, {"SW", "瑞典语"},
    {"CZ", "捷克语"}, {"SK", "斯洛伐克语"}, {"AM", "阿姆哈拉语"}, {"-CW", "摩尔斯"},
    {"-HF", "短波"}, {"-TS", "测试"}, {"-TY", "测试音"}, {"-MX", "混合"},
};

static const zh_pair_t TARGET_ZH[] = {
    {"FE", "远东"}, {"CHN", "中国"}, {"SEA", "东南亚"}, {"Eu", "欧洲"}, {"SAs", "南亚"},
    {"NAm", "北美"}, {"Oc", "大洋洲"}, {"RUS", "俄罗斯"}, {"ME", "中东"}, {"KRE", "韩国"},
    {"WEu", "西欧"}, {"WAf", "西非"}, {"NEu", "北欧"}, {"EAf", "东非"}, {"EEu", "东欧"},
    {"ENA", "北美东部"}, {"SEu", "南欧"}, {"AFG", "阿富汗"}, {"SAm", "南美"},
    {"INS", "印度洋地区"}, {"NAf", "北非"}, {"IRN", "伊朗"}, {"WNA", "北美西部"},
    {"CAs", "中亚"}, {"TWN", "中国台湾"}, {"WOc", "西大洋洲"}, {"B", "孟加拉国"},
    {"Car", "加勒比地区"}, {"SAf", "南非"}, {"SEE", "东南欧"}, {"CAf", "中非"},
    {"HNG", "匈牙利"}, {"Af", "非洲"}, {"LAm", "拉丁美洲"}, {"Sib", "西伯利亚"},
    {"CEu", "中欧"}, {"CAm", "中美洲"}, {"NOc", "北大洋洲"}, {"AUS", "澳大利亚"},
    {"CUB", "古巴"}, {"J", "日本"}, {"PAK", "巴基斯坦"}, {"NIG", "尼日利亚"},
    {"VUT", "瓦努阿图"}, {"PHL", "菲律宾"}, {"NIn", "印度北部"}, {"Am", "美洲"},
    {"Cau", "高加索"}, {"KOR", "朝鲜"}, {"IND", "印度"}, {"THA", "泰国"},
    {"NZ", "新西兰"},
};

static const zh_pair_t ITU_ZH[] = {
    {"CHN", "中国"}, {"TWN", "中国台湾"}, {"HKG", "中国香港"}, {"MAC", "中国澳门"},
    {"USA", "美国"}, {"RUS", "俄罗斯"}, {"G", "英国"}, {"GBR", "英国"}, {"J", "日本"},
    {"CAN", "加拿大"}, {"VTN", "越南"}, {"KRE", "韩国"}, {"KOR", "朝鲜"}, {"E", "西班牙"},
    {"ESP", "西班牙"}, {"POL", "波兰"}, {"AUS", "澳大利亚"}, {"F", "法国"}, {"FRA", "法国"},
    {"ROU", "罗马尼亚"}, {"NOR", "挪威"}, {"CVA", "梵蒂冈"}, {"IRN", "伊朗"},
    {"NZL", "新西兰"}, {"IND", "印度"}, {"SWZ", "斯威士兰"}, {"IRL", "爱尔兰"},
    {"TUR", "土耳其"}, {"D", "德国"}, {"DEU", "德国"}, {"CUB", "古巴"}, {"PHL", "菲律宾"},
    {"ALG", "阿尔及利亚"}, {"ISL", "冰岛"}, {"B", "比利时"}, {"BEL", "比利时"},
    {"THA", "泰国"}, {"GRC", "希腊"}, {"HOL", "荷兰"}, {"NED", "荷兰"}, {"HNG", "匈牙利"},
    {"INS", "印度尼西亚"}, {"I", "意大利"}, {"ITA", "意大利"}, {"EQA", "厄瓜多尔"},
    {"S", "瑞典"}, {"SWE", "瑞典"}, {"DNK", "丹麦"}, {"FIN", "芬兰"}, {"CHL", "智利"},
    {"CZE", "捷克"}, {"GUM", "关岛"}, {"VUT", "瓦努阿图"}, {"SVK", "斯洛伐克"},
    {"MYA", "缅甸"}, {"MDG", "马达加斯加"}, {"PNG", "巴布亚新几内亚"}, {"MNG", "蒙古"},
    {"KAZ", "哈萨克斯坦"}, {"BTN", "不丹"}, {"LKA", "斯里兰卡"}, {"BGD", "孟加拉国"},
};

#define NZ(a) (sizeof(a) / sizeof((a)[0]))

/* One merged row: all schedules on air at this frequency joined together. */
typedef struct {
    int32_t freq;                       /* Hz, 5 kHz grid */
    char    station[ROW_STATION];
    char    lang[ROW_LANG];
    char    target[ROW_TARGET];
    char    tx[ROW_TX];
    float   db;                         /* S-meter peak of the signal test, NAN = not tested */
} hf_row_t;

static hf_row_t     *rows;
static int           rows_n;
static int           sel;
static lv_obj_t     *body, *table, *head_lbl, *info_lbl;
static lv_timer_t   *timer;
static time_t        built_min;          /* the UTC minute the list was built */
static app_frame_t   frame;

/* Automatic signal test: one frequency at a time, tuned from the LVGL timer. */
static bool  test_active;
static int   test_i;                    /* row under test */
static int   test_phase;                /* 0 tune, 1 settle, 2 peak-hold reading */
static uint32_t test_t0;
static float test_peak;
static int   test_found;

static void construct_cb(lv_obj_t *parent);
static void destruct_cb(void);
static void key_cb(lv_event_t *e);
static void show(void);
static void show_row(int r);

static void refresh_cb(button_data_t *b);
static void tune_cb(button_data_t *b);
static void scan_cb(button_data_t *b);

static button_data_t btn_tune    = {.type = BTN_TEXT, .label = "Tune", .press = tune_cb};
static button_data_t btn_scan    = {.type = BTN_TEXT, .label = "Scan", .press = scan_cb};
static button_data_t btn_refresh = {.type = BTN_TEXT, .label = "Refresh", .press = refresh_cb};

static buttons_page_t btn_page = {
    .items = {&btn_tune, &btn_scan, &btn_refresh},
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

/* Append a token separated by " / " (used by the station field). */
static void join_unique(char *dst, size_t cap, const char *v) {
    if (!v || !v[0]) return;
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

/* Append a translated code separated by "、". */
static void join_zh(char *dst, size_t cap, const char *v) {
    if (!v || !v[0]) return;
    if (strstr(dst, v)) return;
    size_t used = strlen(dst);
    if (used + strlen(v) + 2 >= cap) return;
    if (used) strcat(dst, "、");
    strcat(dst, v);
}

/* EiBi columns can hold several codes ("F,E"): translate each one, keep unknown codes. */
static void zh_field(char *dst, size_t cap, const char *src, const zh_pair_t *map, size_t nmap) {
    char work[256];
    char *save = NULL;

    dst[0] = 0;
    snprintf(work, sizeof(work), "%s", src ? src : "");
    for (char *tok = strtok_r(work, ",/ ", &save); tok; tok = strtok_r(NULL, ",/ ", &save)) {
        const char *zh = NULL;
        for (size_t i = 0; i < nmap; i++)
            if (!strcasecmp(tok, map[i].code)) { zh = map[i].zh; break; }
        join_zh(dst, cap, zh ? zh : tok);
    }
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
    char buf[256];
    for (size_t i = 0; i < n && rows_n < MAX_ROWS; i++) {
        broadcast_match_t *m = &det[i];
        int32_t hz = (int32_t)llround(m->freq_khz * 1000.0);
        if (hz != cur_freq) {
            hf_row_t *r = &rows[rows_n++];
            memset(r, 0, sizeof(*r));
            r->freq = hz;
            r->db   = NAN;
            cur_freq = hz;
        }
        hf_row_t *r = &rows[rows_n - 1];
        join_unique(r->station, sizeof(r->station), m->station);
        zh_field(buf, sizeof(buf), m->language, LANG_ZH, NZ(LANG_ZH));
        join_unique(r->lang, sizeof(r->lang), buf);
        zh_field(buf, sizeof(buf), m->target, TARGET_ZH, NZ(TARGET_ZH));
        join_unique(r->target, sizeof(r->target), buf);
        zh_field(buf, sizeof(buf), m->itu, ITU_ZH, NZ(ITU_ZH));
        join_unique(r->tx, sizeof(r->tx), buf);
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
        lv_label_set_text(info_lbl, "此时刻没有在播的短波频率");
        return;
    }
    hf_row_t *r = &rows[sel];
    char f[32];
    freq_text(r->freq, f, sizeof(f));
    char line[640];
    snprintf(line, sizeof(line), "%s | %s | 语言: %s | 面向: %s | 发射地: %s",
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

/* Keep a row visible as the knob moves or the signal test walks down the list. */
static void show_row(int r) {
    lv_table_t *t = (lv_table_t *)table;

    if (!t || r < 0 || r >= rows_n) return;
    lv_coord_t y = 0;
    lv_coord_t pad = lv_obj_get_style_pad_top(table, LV_PART_MAIN);
    for (int i = 0; i < r; i++) y += t->row_h[i];
    lv_coord_t top = pad + y - lv_obj_get_scroll_y(table);
    if (top < 0) lv_obj_scroll_to_y(table, y, LV_ANIM_OFF);
    else if (top + t->row_h[r] > lv_obj_get_height(table))
        lv_obj_scroll_to_y(table, y + t->row_h[r] + 2 * pad - lv_obj_get_height(table), LV_ANIM_OFF);
}

static void show(void) {
    if (!dialog.run || !table) return;
    table_fill();
    update_header();
    update_info();
    show_row(test_active && test_i >= 0 ? test_i : sel);
    lv_obj_invalidate(table);
}

static void draw_cb(lv_event_t *e) {
    lv_obj_draw_part_dsc_t *dsc = lv_event_get_draw_part_dsc(e);
    lv_color_t bg, border, text;

    if (dsc->part != LV_PART_ITEMS || !rows_n) return;
    int row = dsc->id / 5;
    if (row < 0 || row >= rows_n) return;

    bool testing = test_active && row == test_i;
    bool tested  = !isnan(rows[row].db);
    bool hit     = tested && rows[row].db >= S3;
    bool strong  = tested && rows[row].db >= S5;

    bg = TC(panel); border = TC(panel_border); text = TC(text);
    if (strong)      { bg = TC(ok_bg);    border = TC(ok);    text = TC(ok); }
    else if (hit)    { bg = TC(sel_bg);   border = TC(warn);  text = TC(warn); }
    if (testing)     { bg = TC(focus_bg); border = TC(focus); text = TC(text_head); }
    if (row == sel)  { bg = TC(sel_bg);   border = TC(sel_border); text = TC(sel_text); }

    dsc->rect_dsc->bg_opa       = LV_OPA_COVER;
    dsc->rect_dsc->bg_color     = bg;
    dsc->rect_dsc->border_color = border;
    dsc->rect_dsc->border_width = 1;
    dsc->label_dsc->color       = text;
}

static void test_stop(const char *msg) {
    test_active = false;
    test_i = -1;
    if (msg && frame.status) lv_label_set_text(frame.status, msg);
    lv_obj_invalidate(table);
}

static void test_start(void) {
    if (!rows_n) {
        if (frame.status) lv_label_set_text(frame.status, "没有可测试的在播频率");
        return;
    }
    test_active = true;
    test_i = 0;
    test_phase = 0;
    test_found = 0;
    show_row(0);
    lv_obj_invalidate(table);
}

/* One 20 ms tick of the signal test. No blocking: the receiver gets a settle window and a
 * peak-hold window, then the next frequency is tuned on the following tick. */
static void test_tick(void) {
    char f[32], s[128];

    if (!test_active || !rows_n) return;
    if (radio_get_state() != RADIO_RX) {
        if (frame.status) lv_label_set_text(frame.status, "测试暂停：正在发射");
        return;
    }

    uint32_t now = lv_tick_get();
    if (test_phase == 0) {
        int32_t freq = rows[test_i].freq;
        band_keep_tune(freq);
        cparam_i_set(cfg_fg_freq, freq);
        if (cparam_i_get(cfg_cur_mode) != radio_mode_am) cparam_i_set(cfg_cur_mode, radio_mode_am);
        test_t0 = now;
        test_phase = 1;
        freq_text(freq, f, sizeof(f));
        snprintf(s, sizeof(s), "测试中 %s (%d/%d)", f, test_i + 1, rows_n);
        if (frame.status) lv_label_set_text(frame.status, s);
        show_row(test_i);
        lv_obj_invalidate(table);
    } else if (test_phase == 1) {
        if ((uint32_t)(now - test_t0) >= TEST_SETTLE_MS) {
            test_phase = 2;
            test_t0 = now;
            test_peak = -INFINITY;
        }
    } else {
        float db = meter_get_db();
        if (db > test_peak) test_peak = db;
        if ((uint32_t)(now - test_t0) >= TEST_READ_MS) {
            rows[test_i].db = test_peak;
            if (test_peak >= S3) test_found++;
            test_i++;
            if (test_i >= rows_n) {
                snprintf(s, sizeof(s), "测试完成：发现 %d 个有信号频率", test_found);
                test_stop(s);
                return;
            }
            test_phase = 0;
            lv_obj_invalidate(table);
        }
    }
}

static void move_sel(int d) {
    if (!rows_n) return;
    if (test_active) test_stop("已停止测试（手动操作）");
    sel = (sel + d + rows_n) % rows_n;
    show_row(sel);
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
    if (test_active) test_stop("已停止测试（手动调谐）");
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
        if (test_active) { test_i = 0; test_phase = 0; test_found = 0; }
        show();
    }
    test_tick();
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

static void scan_cb(button_data_t *b) {
    (void)b;
    if (test_active) test_stop("已停止测试");
    else test_start();
}

static void refresh_cb(button_data_t *b) {
    (void)b;
    int old = sel;
    test_stop("已刷新：按 Scan 重新测试");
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
    lv_table_set_col_width(table, 0, 100);   /* frequency */
    lv_table_set_col_width(table, 1, 280);   /* station */
    lv_table_set_col_width(table, 2, 100);   /* language */
    lv_table_set_col_width(table, 3, 140);   /* target area */
    lv_table_set_col_width(table, 4, 100);   /* transmitter country */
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
    lv_label_set_text(frame.status, "正在测试信号... 旋钮选择或按 Scan 重新测试");
    show();
    timer = lv_timer_create(tick_cb, TEST_TICK_MS, NULL);
    test_start();
}

static void destruct_cb(void) {
    if (timer) {
        lv_timer_del(timer);
        timer = NULL;
    }
    test_active = false;
    test_i = -1;
    band_keep_end();
    body = head_lbl = info_lbl = table = NULL;
}
