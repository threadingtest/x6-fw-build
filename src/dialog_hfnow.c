/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * OpenX6X00 - HF Now (APP > HF Now). Shows the shortwave broadcasts that are on air at the
 * current UTC time, read from the firmware's EiBi schedule (broadcast_db.c), on a graphical
 * frequency axis. Only one 1 MHz window is shown at a time; the knob steps through the dots in
 * the window and automatically pages forward/back to the next 1 MHz band at the edges.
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

#define MAX_ROWS    (BROADCAST_ON_AIR_MAX)
#define ROW_STATION 200
#define ROW_LANG    120
#define ROW_TARGET  160
#define ROW_TX       96

/* Plot geometry, inside app_frame_body() */
#define PLOT_X      6
#define PLOT_Y      66
#define PLOT_W      (APP_FRAME_W - 12)
#define PLOT_H      (APP_FRAME_BODY_H - PLOT_Y - 6)
#define X_LEFT      52
#define X_RIGHT     (PLOT_W - 12)
#define AXIS_Y      (PLOT_H - 24)
#define LANES       6
#define MIN_GAP     58
#define MAX_MARKS   48

/* One screen = 300 kHz. Integers (Hz) used everywhere to avoid float drift. */
#define VIEW_SPAN   300000L           /* 300 kHz window */
#define F_MIN_HZ    3000000L          /* 3 MHz */
#define F_MAX_HZ   30000000L          /* 30 MHz */
#define TICKS       6                 /* 50 kHz per grid -> 7 positions, labels every 100 kHz */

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
} hf_row_t;

static hf_row_t   *rows;
static int         rows_n;
static int         sel;                 /* selected row index, -1 = empty window */
static int32_t     view_lo;             /* current 1 MHz window lower edge, Hz */

static lv_obj_t   *body, *plot, *head_lbl, *info_lbl;
static lv_obj_t   *axis, *cursor;
static lv_obj_t   *tick_lbl[TICKS + 1], *tick_grid[TICKS + 1], *tick_major[TICKS + 1];
static lv_obj_t   *dots[MAX_MARKS], *halos[MAX_MARKS], *names[MAX_MARKS];
static int         mark_row[MAX_MARKS];
static int         marks_n;
static lv_timer_t *timer;
static time_t      built_min;
static app_frame_t frame;

static void construct_cb(lv_obj_t *parent);
static void destruct_cb(void);
static void key_cb(lv_event_t *e);
static void show(void);
static void relayout(void);
static void tune_current(bool announce);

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
}

static void freq_text(int32_t hz, char *buf, size_t cap) {
    if (hz % 1000000 == 0)
        snprintf(buf, cap, "%u MHz", (unsigned)(hz / 1000000));
    else
        snprintf(buf, cap, "%.3f MHz", hz / 1000000.0);
}

/* Is a frequency inside the current 1 MHz view? */
static bool in_view(int32_t hz) {
    return hz >= view_lo && hz < view_lo + VIEW_SPAN;
}

static void set_view_for(int32_t hz) {
    if (hz < F_MIN_HZ) hz = F_MIN_HZ;
    if (hz >= F_MAX_HZ) hz = F_MAX_HZ - 1;
    view_lo = (hz / VIEW_SPAN) * VIEW_SPAN;
    if (view_lo < F_MIN_HZ) view_lo = F_MIN_HZ;
    if (view_lo > F_MAX_HZ - VIEW_SPAN) view_lo = F_MAX_HZ - VIEW_SPAN;
}

static int count_in_view(void) {
    int c = 0;
    for (int i = 0; i < rows_n; i++) if (in_view(rows[i].freq)) c++;
    return c;
}

static void update_header(void) {
    char t[32];
    time_t now = time(NULL);
    struct tm utc;
    gmtime_r(&now, &utc);
    strftime(t, sizeof(t), "%H:%M", &utc);
    char line[160];
    snprintf(line, sizeof(line), "HF Now  %.3f-%.3f MHz  %s UTC  本屏 %d 台",
             view_lo / 1000000.0, (view_lo + VIEW_SPAN) / 1000000.0, t, count_in_view());
    lv_label_set_text(head_lbl, line);
}

static void update_info(void) {
    if (!info_lbl) return;
    if (!rows_n || sel < 0 || sel >= rows_n) {
        lv_label_set_text(info_lbl, "此 300 kHz 频段此刻没有在播频率 - 转动旋钮翻页");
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

/* Horizontal position of a frequency on the current 300 kHz axis. */
static lv_coord_t freq_x(int32_t hz) {
    long off = hz - view_lo;
    if (off < 0) off = 0;
    if (off > VIEW_SPAN) off = VIEW_SPAN;
    return X_LEFT + (lv_coord_t)llroundf((float)off * (X_RIGHT - X_LEFT) / (float)VIEW_SPAN);
}

/* Place a mark in a free lane; keep label from running off the plot. */
static void put_mark(int row, int lane, bool label) {
    if (marks_n >= MAX_MARKS) return;
    int k = marks_n++;
    mark_row[k] = row;
    lv_coord_t x = freq_x(rows[row].freq);
    lv_coord_t lane_h = (AXIS_Y - 10) / LANES;
    lv_coord_t y = 4 + lane * lane_h;

    lv_obj_set_pos(halos[k], x - 9, y - 9);
    lv_obj_set_pos(dots[k], x - 4, y - 4);

    const char *name = rows[row].station;
    char short_name[40];
    snprintf(short_name, sizeof(short_name), "%s", name ? name : "");
    if (strlen(short_name) > 30) {
        short_name[28] = '.'; short_name[29] = '.'; short_name[30] = 0;
    }
    lv_label_set_text(names[k], short_name);
    lv_coord_t tw = lv_txt_get_width(short_name, strlen(short_name), &sony_16, 0, LV_TEXT_FLAG_NONE);
    lv_coord_t nx = x + 9;
    if (nx + tw + 6 > PLOT_W - 2) nx = x - 9 - tw - 6;
    if (nx < 2) nx = 2;
    lv_obj_set_pos(names[k], nx, y - 10);

    if (!label) {
        lv_obj_add_flag(halos[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(dots[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(names[k], LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(halos[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(dots[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(names[k], LV_OBJ_FLAG_HIDDEN);
    }
}

/* Rebuild the staggered dot layout for the current 300 kHz window only. */
static void relayout(void) {
    int last[LANES];
    for (int l = 0; l < LANES; l++) last[l] = -1000;
    marks_n = 0;
    for (int k = 0; k < MAX_MARKS; k++) {
        lv_obj_add_flag(halos[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(dots[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(names[k], LV_OBJ_FLAG_HIDDEN);
    }
    if (!rows_n || sel < 0 || sel >= rows_n) {
        if (cursor) lv_obj_add_flag(cursor, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    put_mark(sel, LANES / 2, true);
    last[LANES / 2] = freq_x(rows[sel].freq);

    /* Walk forward then backward within this window, no wrap-around. */
    for (int pass = 0; pass < 2; pass++) {
        int d = pass == 0 ? 1 : -1;
        for (int step = 1; step < rows_n && marks_n < MAX_MARKS; step++) {
            int i = sel + d * step;
            if (i < 0 || i >= rows_n) break;
            if (!in_view(rows[i].freq)) break;
            lv_coord_t x = freq_x(rows[i].freq);
            int lane = -1;
            for (int dd = 1; dd <= LANES && lane < 0; dd++) {
                for (int s = -1; s <= 1 && lane < 0; s += 2) {
                    int l = (LANES / 2 + s * dd + LANES * 2) % LANES;
                    if (abs((int)x - last[l]) >= MIN_GAP) lane = l;
                }
            }
            if (lane < 0) continue;
            put_mark(i, lane, true);
            last[lane] = x;
        }
    }

    if (cursor) {
        lv_obj_clear_flag(cursor, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(cursor, freq_x(rows[sel].freq), 4);
    }
    for (int k = 0; k < marks_n; k++) {
        bool on = mark_row[k] == sel;
        lv_obj_set_style_bg_color(dots[k], on ? TC(sel_border) : TC(accent), 0);
        lv_obj_set_style_bg_opa(dots[k], on ? LV_OPA_COVER : LV_OPA_80, 0);
        lv_obj_set_style_radius(dots[k], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(names[k], on ? TC(sel_bg) : TC(panel), 0);
        lv_obj_set_style_text_color(names[k], on ? TC(sel_text) : TC(text_dim), 0);
        lv_obj_set_style_bg_opa(names[k], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        if (on) {
            lv_obj_move_foreground(halos[k]);
            lv_obj_move_foreground(dots[k]);
            lv_obj_move_foreground(names[k]);
        } else {
            lv_obj_add_flag(halos[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void update_axes(void) {
    for (int i = 0; i <= TICKS; i++) {
        bool major = (i % 2 == 0);              /* every other grid = 100 kHz */
        lv_coord_t x = X_LEFT + (lv_coord_t)llroundf((float)i * (X_RIGHT - X_LEFT) / TICKS);
        int32_t hz = view_lo + i * (VIEW_SPAN / TICKS);
        if (tick_grid[i]) lv_obj_set_pos(tick_grid[i], x, 4);
        if (tick_major[i]) {
            lv_obj_set_pos(tick_major[i], x - 1, AXIS_Y - 5);
        }
        if (major && tick_lbl[i]) {
            char label[16];
            snprintf(label, sizeof(label), "%u.%03u", (unsigned)(hz / 1000000),
                     (unsigned)(hz % 1000000 / 1000));
            lv_label_set_text(tick_lbl[i], label);
            lv_coord_t w = lv_txt_get_width(label, strlen(label), &sony_14, 0, LV_TEXT_FLAG_NONE);
            lv_obj_set_pos(tick_lbl[i], x - w / 2, AXIS_Y + 8);
        }
    }
}

static void show(void) {
    if (!dialog.run || !plot) return;
    update_header();
    update_info();
    update_axes();
    relayout();
}

/* Move the selection. Inside a window we step dot by dot; at the edges we page to the
 * adjacent 300 kHz window and select the first (or last) station there. */
static void move_sel(int d) {
    if (!rows_n) return;
    int found = -1;

    if (sel >= 0 && sel < rows_n && in_view(rows[sel].freq)) {
        for (int i = sel + d; i >= 0 && i < rows_n; i += d) {
            if (in_view(rows[i].freq)) { found = i; break; }
        }
    }

    if (found < 0) {
        int32_t new_lo = view_lo + d * VIEW_SPAN;
        if (new_lo >= F_MIN_HZ && new_lo <= F_MAX_HZ - VIEW_SPAN) {
            view_lo = new_lo;
            if (d > 0) {
                for (int i = 0; i < rows_n; i++) if (in_view(rows[i].freq)) { found = i; break; }
            } else {
                for (int i = rows_n - 1; i >= 0; i--) if (in_view(rows[i].freq)) { found = i; break; }
            }
            sel = found;                 /* -1 = this window has no stations */
        }
    } else {
        sel = found;
    }

    update_header();
    update_info();
    show();

    /* Selecting a station tunes it immediately - no extra Enter press needed. */
    tune_current(false);
    if (sel >= 0) {
        char f[32], text[96];
        freq_text(rows[sel].freq, f, sizeof(f));
        snprintf(text, sizeof(text), "%s, %s, %d of %d", f, rows[sel].station, sel + 1, rows_n);
        voice_say_clean(text, true);
    }
}

/* Tune the currently selected frequency into AM. announce=false is used when the knob
 * changed the selection (the station-name voice above already speaks the frequency); in that
 * case a transmit state is skipped silently so we don't nag on every step. */
static void tune_current(bool announce) {
    if (!rows_n || sel < 0 || sel >= rows_n) return;
    if (radio_get_state() != RADIO_RX) {
        if (announce) msg_update_text_fmt("%s", "HF Now: 发射时不能调谐");
        return;
    }
    int32_t freq = rows[sel].freq;
    band_keep_tune(freq);
    cparam_i_set(cfg_fg_freq, freq);
    if (cparam_i_get(cfg_cur_mode) != radio_mode_am) cparam_i_set(cfg_cur_mode, radio_mode_am);
    if (announce) {
        char f[32], text[64];
        freq_text(freq, f, sizeof(f));
        snprintf(text, sizeof(text), "已调谐 %s", f);
        voice_say_clean(text, true);
        lv_label_set_text(frame.status, text);
    }
}

static void tune_freq(void) {
    tune_current(true);
}

static void tick_cb(lv_timer_t *t) {
    (void)t;
    /* Rebuild when the UTC minute changes so the "on air now" list stays current. */
    time_t now = time(NULL) / 60;
    if (now != built_min) {
        int old = sel;
        int32_t keep_lo = view_lo;
        build_list();
        if (old >= 0 && old < rows_n && in_view(rows[old].freq)) sel = old;
        else if (rows_n) { view_lo = keep_lo; sel = -1; for (int i=0;i<rows_n;i++) if (in_view(rows[i].freq)) { sel=i; break; } }
        else sel = -1;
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

static void tune_cb(button_data_t *b) {
    (void)b;
    tune_freq();
}

static void refresh_cb(button_data_t *b) {
    (void)b;
    int old = sel;
    int32_t keep_lo = view_lo;
    build_list();
    if (old >= 0 && old < rows_n && in_view(rows[old].freq)) sel = old;
    else if (rows_n) { view_lo = keep_lo; sel = -1; for (int i=0;i<rows_n;i++) if (in_view(rows[i].freq)) { sel=i; break; } }
    else sel = -1;
    built_min = time(NULL) / 60;
    lv_label_set_text(frame.status, "已按当前 UTC 刷新频率表");
    show();
}

/* A thin, faint vertical line for the frequency grid. */
static lv_obj_t *grid_line(lv_obj_t *parent, lv_coord_t x, lv_color_t color, lv_opa_t opa,
                           lv_coord_t w, lv_coord_t y, lv_coord_t h) {
    lv_obj_t *l = lv_obj_create(parent);
    lv_obj_remove_style_all(l);
    lv_obj_set_size(l, w, h);
    lv_obj_set_pos(l, x - w / 2, y);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(l, color, 0);
    lv_obj_set_style_bg_opa(l, opa, 0);
    return l;
}

static void build_axes(void) {
    /* axis baseline: a slightly brighter, thicker rule */
    axis = lv_obj_create(plot);
    lv_obj_remove_style_all(axis);
    lv_obj_set_size(axis, X_RIGHT - X_LEFT + 2, 3);
    lv_obj_set_pos(axis, X_LEFT - 1, AXIS_Y);
    lv_obj_clear_flag(axis, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(axis, TC(text_dim), 0);
    lv_obj_set_style_bg_opa(axis, LV_OPA_80, 0);

    for (int i = 0; i <= TICKS; i++) {
        bool major = (i % 2 == 0);
        tick_lbl[i] = NULL;
        tick_grid[i] = NULL;
        tick_major[i] = NULL;
        if (major) {
            /* faint full-height grid line + bright block on the axis + label */
            tick_grid[i] = grid_line(plot, X_LEFT, TC(text_dim), LV_OPA_20, 1, 4, AXIS_Y - 4);
            tick_major[i] = grid_line(plot, X_LEFT, TC(text_dim), LV_OPA_COVER, 2, AXIS_Y - 5, 10);
            lv_obj_t *t = lv_label_create(plot);
            lv_obj_set_style_text_font(t, &sony_14, 0);
            lv_obj_set_style_text_color(t, TC(text_head), 0);
            tick_lbl[i] = t;
        } else {
            /* minor (50 kHz): short dim tick on the axis only */
            tick_major[i] = grid_line(plot, X_LEFT, TC(text_dim), LV_OPA_40, 1, AXIS_Y - 2, 5);
        }
    }

    lv_obj_t *unit = lv_label_create(plot);
    lv_label_set_text(unit, "MHz");
    lv_obj_set_style_text_font(unit, &sony_14, 0);
    lv_obj_set_style_text_color(unit, TC(text_dim), 0);
    lv_obj_set_pos(unit, X_RIGHT - 26, AXIS_Y + 8);

    /* highlighted cursor showing the selected frequency */
    cursor = grid_line(plot, X_LEFT, TC(sel_border), LV_OPA_80, 3, 4, AXIS_Y - 4);
    lv_obj_add_flag(cursor, LV_OBJ_FLAG_HIDDEN);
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

    plot = lv_obj_create(body);
    lv_obj_remove_style_all(plot);
    lv_obj_set_size(plot, PLOT_W, PLOT_H);
    lv_obj_set_pos(plot, PLOT_X, PLOT_Y);
    lv_obj_clear_flag(plot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(plot, TC(panel), 0);
    lv_obj_set_style_bg_opa(plot, LV_OPA_30, 0);
    lv_obj_set_style_border_color(plot, TC(dialog_border), 0);
    lv_obj_set_style_border_width(plot, 1, 0);
    lv_obj_set_style_border_opa(plot, LV_OPA_60, 0);
    lv_obj_set_style_radius(plot, 6, 0);

    build_axes();

    for (int k = 0; k < MAX_MARKS; k++) {
        halos[k] = lv_obj_create(plot);
        lv_obj_remove_style_all(halos[k]);
        lv_obj_set_size(halos[k], 18, 18);
        lv_obj_set_style_radius(halos[k], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(halos[k], TC(sel_border), 0);
        lv_obj_set_style_bg_opa(halos[k], LV_OPA_30, 0);
        lv_obj_clear_flag(halos[k], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(halos[k], LV_OBJ_FLAG_HIDDEN);

        dots[k] = lv_obj_create(plot);
        lv_obj_remove_style_all(dots[k]);
        lv_obj_set_size(dots[k], 8, 8);
        lv_obj_set_style_radius(dots[k], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dots[k], TC(accent), 0);
        lv_obj_clear_flag(dots[k], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(dots[k], LV_OBJ_FLAG_HIDDEN);

        names[k] = lv_label_create(plot);
        lv_obj_set_style_text_font(names[k], &sony_16, 0);
        lv_obj_set_style_text_color(names[k], TC(text_dim), 0);
        lv_obj_set_style_bg_color(names[k], TC(sel_bg), 0);
        lv_obj_set_style_radius(names[k], 3, 0);
        lv_obj_set_style_pad_left(names[k], 3, 0);
        lv_obj_set_style_pad_right(names[k], 3, 0);
        lv_obj_set_width(names[k], 160);
        lv_label_set_long_mode(names[k], LV_LABEL_LONG_DOT);
        lv_obj_clear_flag(names[k], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(names[k], LV_OBJ_FLAG_HIDDEN);
    }

    lv_group_add_obj(keyboard_group, dialog.obj);
    lv_obj_add_event_cb(dialog.obj, key_cb, LV_EVENT_KEY, NULL);
    lv_obj_add_event_cb(dialog.obj, click_cb, LV_EVENT_CLICKED, NULL);
    voice_focus_quiet(dialog.obj);
    lv_group_focus_obj(dialog.obj);
    lv_group_set_editing(keyboard_group, true);

    band_keep_begin();
    sel = 0;
    build_list();
    if (rows_n) { set_view_for(rows[0].freq); sel = 0; }
    else { view_lo = F_MIN_HZ; sel = -1; }
    built_min = time(NULL) / 60;
    lv_label_set_text(frame.status, "旋钮选台即播放，到边缘翻页，确认键重听");
    show();
    timer = lv_timer_create(tick_cb, 1000, NULL);
}

static void destruct_cb(void) {
    if (timer) {
        lv_timer_del(timer);
        timer = NULL;
    }
    band_keep_end();
    body = plot = head_lbl = info_lbl = axis = cursor = NULL;
    for (int i = 0; i <= TICKS; i++) tick_lbl[i] = tick_grid[i] = tick_major[i] = NULL;
    for (int k = 0; k < MAX_MARKS; k++) halos[k] = dots[k] = names[k] = NULL;
}
