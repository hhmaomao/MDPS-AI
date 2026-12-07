/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The Fool
 *
 * MDPS 衍生修改：电压 / 电流历史曲线页
 *
 * 设计要点：
 *  - 数据源全部复用现有驱动的"最近一次缓存"：
 *      ina226_get_last()      → 通道 0：可调输出 ACT 电压/电流
 *      sw3538_get_last(0/1)   → 通道 1~4：C1 / A1 / C2 / A2
 *    采样函数里没有任何 I2C 操作，因此可以安全地放在 LVGL 锁内调用。
 *  - 采样与界面解耦：curve_ui_tick() 由 main.c 主循环无条件调用，
 *    无论当前显示哪一屏都往环形缓冲写点；进入曲线页时用缓冲回填历史。
 *  - 只用 LVGL 9 稳定 API：lv_chart_add_series / set_next_value / refresh，
 *    电压挂主 Y 轴(mV)、电流挂次 Y 轴(mA)，避免量纲不同被压成一条直线。
 */

#include <string.h>
#include "lvgl.h"
#include "main_ui.h"      /* extern ui_group、main_ui_show() */
#include "power_ui.h"     /* power_ui_create_charge() / power_ui_create_power() */
#include "ina226.h"
#include "sw3538.h"
#include "curve_ui.h"

/* 采样窗口：CURVE_POINTS × CURVE_SAMPLE_MS。
   120 × 100ms = 12s；想看更长的趋势改成 200ms → 24s，
   但同步把 ina226_task / sw3538_task 的轮询周期也提上去才有意义。 */
#define CURVE_POINTS      120
#define CURVE_SAMPLE_MS   100
#define CURVE_CH_NUM      5      /* 0=OUT(ACT) 1=C1 2=A1 3=C2 4=A2 */

typedef struct {
    int32_t v[CURVE_CH_NUM];     /* mV */
    int32_t i[CURVE_CH_NUM];     /* mA */
} curve_sample_t;

static curve_sample_t s_hist[CURVE_POINTS];
static uint32_t s_head  = 0;     /* 下一个写入位置 */
static uint32_t s_count = 0;     /* 已积累样本数（<= CURVE_POINTS） */
static uint32_t s_last_sample = 0;

static const char *s_ch_name[CURVE_CH_NUM] = {"OUT", "C1", "A1", "C2", "A2"};
static int s_channel = 0;

static lv_obj_t *s_scr   = NULL;
static lv_obj_t *s_chart = NULL;
static lv_obj_t *s_title = NULL;
static lv_obj_t *s_val   = NULL;
static lv_chart_series_t *s_ser_v = NULL;
static lv_chart_series_t *s_ser_i = NULL;

/* ---------------- 环形缓冲 ---------------- */

static uint32_t hist_start(void)
{
    return (s_head + CURVE_POINTS - s_count) % CURVE_POINTS;
}

static void hist_push(const curve_sample_t *s)
{
    s_hist[s_head] = *s;
    s_head = (s_head + 1) % CURVE_POINTS;
    if (s_count < CURVE_POINTS) {
        s_count++;
    }
}

static const curve_sample_t *hist_newest(void)
{
    return &s_hist[(s_head + CURVE_POINTS - 1) % CURVE_POINTS];
}

/* ---------------- 采样（只读缓存，无 I2C） ---------------- */

static void sample_once(void)
{
    curve_sample_t s;
    memset(&s, 0, sizeof(s));   /* 取不到数据的通道画 0，可按需改成隐藏断点 */

    /* 通道 0：INA226 实测的可调输出电压 / 电流 */
    int av = 0, ai = 0;
    if (ina226_get_last(&av, &ai)) {
        s.v[0] = av;
        s.i[0] = ai;
    }

    /* 通道 1~4：两片 SW3538 的四个口 */
    sw3538_data_t d0, d1;
    if (sw3538_get_last(0, &d0)) {
        s.v[1] = d0.path1Online ? (int32_t)d0.outputVoltagemV : 0;
        s.i[1] = d0.path1Online ? (int32_t)d0.currentPath1mA   : 0;
        s.v[2] = d0.path2Online ? (int32_t)d0.outputVoltagemV : 0;
        s.i[2] = d0.path2Online ? (int32_t)d0.currentPath2mA   : 0;
    }
    if (sw3538_get_last(1, &d1)) {
        s.v[3] = d1.path1Online ? (int32_t)d1.outputVoltagemV : 0;
        s.i[3] = d1.path1Online ? (int32_t)d1.currentPath1mA   : 0;
        s.v[4] = d1.path2Online ? (int32_t)d1.outputVoltagemV : 0;
        s.i[4] = d1.path2Online ? (int32_t)d1.currentPath2mA   : 0;
    }
    hist_push(&s);
}

/* ---------------- 底部导航按钮 ---------------- */

static void curve_rebuild_chart(void);

static void go_home_cb(lv_event_t *e)   { (void)e; main_ui_show(); }
static void go_charge_cb(lv_event_t *e) { (void)e; power_ui_create_charge(); }
static void go_power_cb(lv_event_t *e)  { (void)e; power_ui_create_power(); }
static void next_ch_cb(lv_event_t *e)
{
    (void)e;
    s_channel = (s_channel + 1) % CURVE_CH_NUM;
    curve_rebuild_chart();      /* 只重建 chart，不删当前活动屏，最安全 */
}

static lv_obj_t *nav_btn(lv_obj_t *parent, const char *txt, lv_event_cb_t cb,
                         lv_align_t align, int x, int y)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, 40, 40);
    lv_obj_align(b, align, x, y);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x1A2230), 0);
    lv_obj_set_style_radius(b, 6, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x0E4A5A), LV_STATE_FOCUS_KEY);
    lv_obj_set_style_border_color(b, lv_color_hex(0x00E5FF), LV_STATE_FOCUS_KEY);
    lv_obj_set_style_border_width(b, 3, LV_STATE_FOCUS_KEY);
    lv_obj_set_ext_click_area(b, 10);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(0x81D4FA), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_group_add_obj(ui_group, b);
    return b;
}

/* ---------------- 图表 ---------------- */

static void curve_rebuild_chart(void)
{
    if (s_chart) {
        lv_obj_delete(s_chart);      /* series 随 chart 一起销毁，指针一并清空 */
        s_chart = NULL;
        s_ser_v = NULL;
        s_ser_i = NULL;
    }

    s_chart = lv_chart_create(s_scr);
    lv_obj_set_size(s_chart, 300, 88);
    lv_obj_align(s_chart, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_set_style_bg_color(s_chart, lv_color_hex(0x0B1420), 0);
    lv_obj_set_style_border_width(s_chart, 0, 0);
    lv_obj_set_style_pad_all(s_chart, 2, 0);

    lv_chart_set_type(s_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(s_chart, CURVE_POINTS);
    lv_chart_set_update_mode(s_chart, LV_CHART_UPDATE_MODE_SHIFT);
    lv_chart_set_div_line_count(s_chart, 3, 5);

    /* 电压(mV) 走主 Y 轴，电流(mA) 走次 Y 轴；两条 series 各自独立推进，
       所以后面每次采样都要对两条分别调用 set_next_value 才能对齐。 */
    s_ser_v = lv_chart_add_series(s_chart, lv_color_hex(0x00E5FF), LV_CHART_AXIS_PRIMARY_Y);
    s_ser_i = lv_chart_add_series(s_chart, lv_color_hex(0xFFD54F), LV_CHART_AXIS_SECONDARY_Y);

    const int32_t vmax = (s_channel == 0) ? 30000 : 21000;  /* 可调 28V / USB 20V */
    const int32_t imax = (s_channel == 0) ? 5000  : 7000;   /* 可调 5A  / USB 7A  */
    lv_chart_set_axis_range(s_chart, LV_CHART_AXIS_PRIMARY_Y,   0, vmax);
    lv_chart_set_axis_range(s_chart, LV_CHART_AXIS_SECONDARY_Y, 0, imax);

    /* 未填充的点先隐藏，再按时间顺序回填历史 */
    lv_chart_set_all_value(s_chart, s_ser_v, LV_CHART_POINT_NONE);
    lv_chart_set_all_value(s_chart, s_ser_i, LV_CHART_POINT_NONE);
    uint32_t start = hist_start();
    for (uint32_t k = 0; k < s_count; k++) {
        const curve_sample_t *p = &s_hist[(start + k) % CURVE_POINTS];
        lv_chart_set_next_value(s_chart, s_ser_v, p->v[s_channel]);
        lv_chart_set_next_value(s_chart, s_ser_i, p->i[s_channel]);
    }
    lv_chart_refresh(s_chart);

    if (s_title) {
        lv_label_set_text_fmt(s_title, "%s  V/I  %ds",
                              s_ch_name[s_channel],
                              CURVE_POINTS * CURVE_SAMPLE_MS / 1000);
    }
}

/* ---------------- 对外接口 ---------------- */

void curve_ui_create(void)
{
    /* 注意：再次进入时 s_scr 是"上一次的曲线页"，不是当前活动屏，可安全删除。
       不要在曲线页自己活动时再次调用本函数。 */
    if (s_scr) {
        /* 删除父对象会连带销毁所有子对象，静态指针必须全部清空，
           否则下次进入会二次释放 / 访问野指针。 */
        lv_obj_delete(s_scr);
        s_scr   = NULL;
        s_chart = NULL;
        s_title = NULL;
        s_val   = NULL;
        s_ser_v = NULL;
        s_ser_i = NULL;
    }
    lv_group_remove_all_objs(ui_group);
    lv_group_set_editing(ui_group, false);

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_set_scrollbar_mode(s_scr, LV_SCROLLBAR_MODE_OFF);

    s_title = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_title, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_title, lv_color_hex(0xB0BEC5), 0);
    lv_obj_align(s_title, LV_ALIGN_TOP_MID, 0, 4);

    curve_rebuild_chart();

    s_val = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_val, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(s_val, lv_color_hex(0xB0BEC5), 0);
    lv_obj_align(s_val, LV_ALIGN_TOP_MID, 0, 114);
    lv_label_set_text(s_val, "--");

    nav_btn(s_scr, LV_SYMBOL_HOME,   go_home_cb,   LV_ALIGN_BOTTOM_LEFT, 10,  -6);
    nav_btn(s_scr, LV_SYMBOL_CHARGE, go_charge_cb, LV_ALIGN_BOTTOM_LEFT, 75,  -6);
    nav_btn(s_scr, LV_SYMBOL_POWER,  go_power_cb,  LV_ALIGN_BOTTOM_LEFT, 140, -6);
    nav_btn(s_scr, "CH",             next_ch_cb,   LV_ALIGN_BOTTOM_LEFT, 205, -6);

    if (lv_group_get_obj_count(ui_group) > 0) {
        lv_group_focus_obj(lv_group_get_obj_by_index(ui_group, 0));
    }
    lv_scr_load(s_scr);
}

void curve_ui_tick(void)
{
    uint32_t now = lv_tick_get();
    if (s_last_sample != 0 && lv_tick_elaps(s_last_sample) < CURVE_SAMPLE_MS) {
        return;
    }
    s_last_sample = now;

    sample_once();      /* 与当前屏无关：始终记录历史 */

    if (!s_scr || lv_screen_active() != s_scr || !s_chart || !s_ser_v || !s_ser_i) {
        return;         /* 曲线页不在前台：只存点，不碰 LVGL 对象 */
    }

    const curve_sample_t *p = hist_newest();
    lv_chart_set_next_value(s_chart, s_ser_v, p->v[s_channel]);
    lv_chart_set_next_value(s_chart, s_ser_i, p->i[s_channel]);

    if (s_val) {
        lv_label_set_text_fmt(s_val, "%d.%02dV   %d.%02dA",
                              p->v[s_channel] / 1000, (p->v[s_channel] / 10) % 100,
                              p->i[s_channel] / 1000, (p->i[s_channel] / 10) % 100);
    }
}

bool curve_ui_is_active(void)
{
    return s_scr && (lv_screen_active() == s_scr);
}
