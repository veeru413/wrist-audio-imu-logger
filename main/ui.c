// Watch UI (LVGL 9, 410 x 502 AMOLED).
//
// IDLE     : participant number, wrist, next session, START, NEW PARTICIPANT, SETTINGS
// RECORDING: REC timer, live IMU rate, mic level, counters, HOLD-2-s-TO-STOP
// Screen: AUTO-DIM (default) lowers brightness to 35 % after 60 s untouched while recording and
// after 5 min on the home screen; any touch restores it. ALWAYS ON (SETTINGS) never dims.
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "esp_lvgl_port.h"
#include "esp_lcd_touch.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

static const char *TAG = "UI";

#define C_BG     0x000000
#define C_TEXT   0xF1F5F9
#define C_DIM    0x94A3B8
#define C_GREEN  0x16A34A
#define C_RED    0xDC2626
#define C_AMBER  0xF59E0B
#define C_LEFT   0x2563EB
#define C_RIGHT  0xC2410C
#define C_UNSET  0x7F1D1D
#define C_PANEL  0x1E293B

static lv_obj_t *p_idle, *p_rec, *p_set, *p_confirm, *p_alert;
// idle
static lv_obj_t *l_status, *l_warn, *l_pid, *o_side, *l_side, *l_next, *l_saved, *b_start;
// rec
static lv_obj_t *o_dot, *l_rec, *l_id, *l_imu, *bar_mic, *l_audio, *l_store, *l_mark, *b_stop, *l_stop;
// settings
static lv_obj_t *b_left, *b_right, *l_set_pid, *l_set_gain, *l_info, *l_set_screen;
// confirm / alert
static lv_obj_t *l_confirm, *l_alert;

static int64_t s_mark_until, s_stop_press_t;
static bool s_stop_fired, s_stop_holding;
static int s_brightness = -1;

// ------------------------------------------------------------------------------------
static void sh8601_rounder_cb(lv_area_t *a)
{
    a->x1 = (a->x1 >> 1) << 1;
    a->y1 = (a->y1 >> 1) << 1;
    a->x2 = ((a->x2 >> 1) << 1) + 1;
    a->y2 = ((a->y2 >> 1) << 1) + 1;
    if (a->x2 >= BSP_LCD_H_RES) a->x2 = BSP_LCD_H_RES - 1;
    if (a->y2 >= BSP_LCD_V_RES) a->y2 = BSP_LCD_V_RES - 1;
}

static void display_init(void)
{
    lvgl_port_cfg_t cfg = ESP_LVGL_PORT_INIT_CONFIG();
    cfg.task_affinity = 1;
    cfg.task_priority = 3;
    ESP_ERROR_CHECK(lvgl_port_init(&cfg));
    const uint32_t buf_px = BSP_LCD_H_RES * 30;
    const bsp_display_config_t dcfg = {.max_transfer_sz = buf_px * (BSP_LCD_BITS_PER_PIXEL / 8)};
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_ERROR_CHECK(bsp_display_new(&dcfg, &panel, &io));
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io, .panel_handle = panel, .buffer_size = buf_px, .double_buffer = false,
        .hres = BSP_LCD_H_RES, .vres = BSP_LCD_V_RES, .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565, .rounder_cb = sh8601_rounder_cb,
        .flags = {.buff_dma = true, .buff_spiram = false, .sw_rotate = false, .swap_bytes = true},
    };
    lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);
    assert(disp);
    esp_lcd_touch_handle_t tp = NULL;
    if (bsp_touch_new(NULL, &tp) == ESP_OK) {
        const lvgl_port_touch_cfg_t tcfg = {.disp = disp, .handle = tp};
        lvgl_port_add_touch(&tcfg);
    } else {
        ESP_LOGE(TAG, "touch init failed");
    }
    ESP_ERROR_CHECK(bsp_display_brightness_init());
    bsp_display_brightness_set(80);
    s_brightness = 80;
}

// ------------------------------------------------------------------------------------
static lv_obj_t *panel(lv_obj_t *parent)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(p, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    return p;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int y, const char *txt)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, txt);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    return l;
}

static lv_obj_t *button(lv_obj_t *parent, const char *txt, const lv_font_t *font, int w, int h, uint32_t color,
                        lv_align_t align, int x, int y, lv_event_cb_t cb, void *ud, lv_obj_t **out_label)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_radius(b, 18, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_align(b, align, x, y);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_ALL, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (out_label) *out_label = l;
    return b;
}

static void show(lv_obj_t *o, bool on)
{
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void alert(const char *msg)
{
    lv_label_set_text(l_alert, msg);
    show(p_alert, true);
}

static void refresh_settings_view(void)
{
    char b[32];
    lv_obj_set_style_bg_color(b_left, lv_color_hex(g_set.side == 'L' ? C_LEFT : C_PANEL), 0);
    lv_obj_set_style_bg_color(b_right, lv_color_hex(g_set.side == 'R' ? C_RIGHT : C_PANEL), 0);
    snprintf(b, sizeof(b), "P%03d", g_set.participant);
    lv_label_set_text(l_set_pid, b);
    snprintf(b, sizeof(b), "%.0f dB", g_set.gain_db);
    lv_label_set_text(l_set_gain, b);
    lv_label_set_text(l_set_screen, g_set.always_on ? "SCREEN\nALWAYS ON" : "SCREEN\nAUTO-DIM");
    char mac[16], t[32], info[160], card[48];
    uint32_t fr = 0, tot = 0;
    storage_free_mb(&fr, &tot);
    switch (storage_state()) {
    case SD_STATE_OK:
        snprintf(card, sizeof(card), "SD %s %.1f GB, %.1f GB free", storage_fs_type(), tot / 1024.0, fr / 1024.0);
        break;
    case SD_STATE_DEV: snprintf(card, sizeof(card), "DEV internal storage"); break;
    case SD_STATE_CHECKING: snprintf(card, sizeof(card), "SD card: checking..."); break;
    case SD_STATE_UNREADABLE: snprintf(card, sizeof(card), "SD card: no FAT32/exFAT"); break;
    default:   // codes for the developer: SD mode / SPI mode (0x107 = card did not answer)
        snprintf(card, sizeof(card), "no SD card (code %x/%x)", (unsigned)storage_sdmode_err(), (unsigned)storage_sd_err());
        break;
    }
    board_mac_str(mac, sizeof(mac));
    board_time_str(t, sizeof(t), "%Y-%m-%d %H:%M");
    snprintf(info, sizeof(info), "fw %s  |  id %s\nclock %s\n%s", FW_VERSION, mac + 6, t, card);
    lv_label_set_text(l_info, info);
}

// ---- callbacks (run inside the LVGL task; never block here) ------------------------
static void on_start(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (g_set.side == '?') {
        alert("Set the wrist first:\nSETTINGS -> LEFT or RIGHT");
        return;
    }
    uint32_t fr = 0;
    switch (storage_state()) {
    case SD_STATE_CHECKING:
        alert("Checking the SD card...\n\nTry again in\na few seconds.");
        return;
    case SD_STATE_NONE:
        alert("NO SD CARD\n\nInsert a microSD card.\nIt is detected\nautomatically.");
        return;
    case SD_STATE_UNREADABLE:
        alert("SD CARD NOT READABLE\n\nOn a laptop, copy its\nfiles off, then format\nit as FAT32 or exFAT.");
        return;
    case SD_STATE_OK:
        storage_free_mb(&fr, NULL);
        if (fr < MIN_FREE_MB_START) {
            alert("SD CARD IS FULL\n\nCopy BIWATCH to a\nlaptop, then delete\nold files from the card.");
            return;
        }
        break;
    default:
        break;
    }
    app_command(CMD_START);
}

static void on_new(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    char b[160];
    snprintf(b, sizeof(b), "Start a NEW participant?\n\nP%03d  ->  P%03d\n\nDo the same on the\nother watch.",
             g_set.participant, g_set.participant + 1);
    lv_label_set_text(l_confirm, b);
    show(p_confirm, true);
}

static void on_confirm(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if ((intptr_t)lv_event_get_user_data(e) == 1) app_command(CMD_NEW_PARTICIPANT);
    show(p_confirm, false);
}

static void on_alert_ok(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) show(p_alert, false);
}

static void on_settings(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    refresh_settings_view();
    show(p_set, true);
}

static void on_set(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || g.recording) return;
    switch ((intptr_t)lv_event_get_user_data(e)) {
    case 1: g_set.side = 'L'; break;
    case 2: g_set.side = 'R'; break;
    case 3: if (g_set.participant > 1) g_set.participant--; break;
    case 4: if (g_set.participant < 999) g_set.participant++; break;
    case 5: if (g_set.gain_db > 0) { g_set.gain_db -= 3; audio_set_gain(g_set.gain_db); } break;
    case 6: if (g_set.gain_db < 36) { g_set.gain_db += 3; audio_set_gain(g_set.gain_db); } break;
    case 7: g_set.always_on = !g_set.always_on; break;
    case 9: show(p_set, false); break;
    }
    settings_save();
    refresh_settings_view();
}

static void on_stop(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    int64_t now = esp_timer_get_time();
    if (c == LV_EVENT_PRESSED) {
        s_stop_press_t = now;
        s_stop_fired = false;
        s_stop_holding = true;
    } else if (c == LV_EVENT_PRESSING && !s_stop_fired) {
        int64_t held = now - s_stop_press_t;
        if (held >= 2000000) {
            s_stop_fired = true;
            lv_label_set_text(l_stop, "STOPPING...");
            app_command(CMD_STOP);
        } else {
            char b[32];
            snprintf(b, sizeof(b), "KEEP HOLDING %.1f", (2000000 - held) / 1e6);
            lv_label_set_text(l_stop, b);
        }
    } else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) {
        s_stop_holding = false;
        if (!s_stop_fired) lv_label_set_text(l_stop, "HOLD 2 s TO STOP");
    }
}

// ------------------------------------------------------------------------------------
static void build_idle(lv_obj_t *scr)
{
    p_idle = panel(scr);
    l_status = label(p_idle, &lv_font_montserrat_20, C_DIM, 22, "");
    l_warn = label(p_idle, &lv_font_montserrat_20, C_AMBER, 52, "Checking SD card...");
    label(p_idle, &lv_font_montserrat_14, C_DIM, 92, "PARTICIPANT");
    l_pid = label(p_idle, &lv_font_montserrat_48, C_TEXT, 110, "P001");
    o_side = lv_obj_create(p_idle);
    lv_obj_remove_style_all(o_side);
    lv_obj_set_size(o_side, 280, 52);
    lv_obj_set_style_radius(o_side, 26, 0);
    lv_obj_set_style_bg_opa(o_side, LV_OPA_COVER, 0);
    lv_obj_align(o_side, LV_ALIGN_TOP_MID, 0, 176);
    l_side = lv_label_create(o_side);
    lv_obj_set_style_text_font(l_side, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(l_side, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(l_side);
    l_next = label(p_idle, &lv_font_montserrat_20, C_DIM, 240, "");
    b_start = button(p_idle, "START", &lv_font_montserrat_40, 340, 92, C_GREEN, LV_ALIGN_TOP_MID, 0, 276, on_start,
                     NULL, NULL);
    button(p_idle, "NEW\nPARTICIPANT", &lv_font_montserrat_20, 168, 72, C_PANEL, LV_ALIGN_TOP_MID, -88, 384, on_new,
           NULL, NULL);
    button(p_idle, "SETTINGS", &lv_font_montserrat_20, 168, 72, C_PANEL, LV_ALIGN_TOP_MID, 88, 384, on_settings, NULL,
           NULL);
    l_saved = label(p_idle, &lv_font_montserrat_14, C_GREEN, 470, "");
}

static void build_rec(lv_obj_t *scr)
{
    p_rec = panel(scr);
    o_dot = lv_obj_create(p_rec);
    lv_obj_remove_style_all(o_dot);
    lv_obj_set_size(o_dot, 30, 30);
    lv_obj_set_style_radius(o_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o_dot, lv_color_hex(C_RED), 0);
    lv_obj_set_style_bg_opa(o_dot, LV_OPA_COVER, 0);
    lv_obj_align(o_dot, LV_ALIGN_TOP_LEFT, 40, 40);
    l_rec = lv_label_create(p_rec);
    lv_obj_set_style_text_font(l_rec, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(l_rec, lv_color_hex(C_RED), 0);
    lv_obj_align(l_rec, LV_ALIGN_TOP_LEFT, 86, 28);
    l_id = label(p_rec, &lv_font_montserrat_28, C_TEXT, 100, "");
    l_imu = label(p_rec, &lv_font_montserrat_20, C_DIM, 152, "");
    label(p_rec, &lv_font_montserrat_14, C_DIM, 188, "MIC LEVEL");
    bar_mic = lv_bar_create(p_rec);
    lv_obj_set_size(bar_mic, 320, 22);
    lv_obj_align(bar_mic, LV_ALIGN_TOP_MID, 0, 210);
    lv_bar_set_range(bar_mic, 0, 100);
    lv_obj_set_style_bg_color(bar_mic, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar_mic, lv_color_hex(C_GREEN), LV_PART_INDICATOR);
    l_audio = label(p_rec, &lv_font_montserrat_20, C_DIM, 244, "");
    l_store = label(p_rec, &lv_font_montserrat_20, C_DIM, 278, "");
    l_mark = label(p_rec, &lv_font_montserrat_40, C_AMBER, 318, "MARK");
    show(l_mark, false);
    b_stop = button(p_rec, "HOLD 2 s TO STOP", &lv_font_montserrat_28, 340, 90, 0x450A0A, LV_ALIGN_TOP_MID, 0, 384,
                    on_stop, NULL, &l_stop);
}

static void build_settings(lv_obj_t *scr)
{
    p_set = panel(scr);
    label(p_set, &lv_font_montserrat_28, C_TEXT, 20, "SETTINGS");
    label(p_set, &lv_font_montserrat_20, C_DIM, 70, "This watch is worn on the");
    b_left = button(p_set, "LEFT", &lv_font_montserrat_28, 160, 64, C_PANEL, LV_ALIGN_TOP_MID, -86, 100, on_set,
                    (void *)1, NULL);
    b_right = button(p_set, "RIGHT", &lv_font_montserrat_28, 160, 64, C_PANEL, LV_ALIGN_TOP_MID, 86, 100, on_set,
                     (void *)2, NULL);
    label(p_set, &lv_font_montserrat_20, C_DIM, 180, "Participant");
    button(p_set, "-", &lv_font_montserrat_40, 80, 60, C_PANEL, LV_ALIGN_TOP_MID, -130, 206, on_set, (void *)3, NULL);
    l_set_pid = label(p_set, &lv_font_montserrat_40, C_TEXT, 214, "P001");
    button(p_set, "+", &lv_font_montserrat_40, 80, 60, C_PANEL, LV_ALIGN_TOP_MID, 130, 206, on_set, (void *)4, NULL);
    label(p_set, &lv_font_montserrat_20, C_DIM, 280, "Mic gain");
    button(p_set, "-", &lv_font_montserrat_40, 80, 56, C_PANEL, LV_ALIGN_TOP_MID, -130, 304, on_set, (void *)5, NULL);
    l_set_gain = label(p_set, &lv_font_montserrat_28, C_TEXT, 316, "36 dB");
    button(p_set, "+", &lv_font_montserrat_40, 80, 56, C_PANEL, LV_ALIGN_TOP_MID, 130, 304, on_set, (void *)6, NULL);
    l_info = label(p_set, &lv_font_montserrat_14, C_DIM, 366, "");
    button(p_set, "", &lv_font_montserrat_20, 168, 66, C_PANEL, LV_ALIGN_TOP_MID, -88, 424, on_set, (void *)7,
           &l_set_screen);
    button(p_set, "DONE", &lv_font_montserrat_28, 168, 66, C_GREEN, LV_ALIGN_TOP_MID, 88, 424, on_set, (void *)9, NULL);
}

static void build_dialogs(lv_obj_t *scr)
{
    p_confirm = panel(scr);
    l_confirm = label(p_confirm, &lv_font_montserrat_28, C_TEXT, 70, "");
    button(p_confirm, "CANCEL", &lv_font_montserrat_28, 168, 80, C_PANEL, LV_ALIGN_TOP_MID, -88, 380, on_confirm,
           (void *)0, NULL);
    button(p_confirm, "YES", &lv_font_montserrat_28, 168, 80, C_GREEN, LV_ALIGN_TOP_MID, 88, 380, on_confirm, (void *)1,
           NULL);
    p_alert = panel(scr);
    l_alert = label(p_alert, &lv_font_montserrat_28, C_AMBER, 120, "");
    button(p_alert, "OK", &lv_font_montserrat_28, 240, 80, C_PANEL, LV_ALIGN_TOP_MID, 0, 380, on_alert_ok, NULL, NULL);
}

esp_err_t ui_init(void)
{
    display_init();
    if (!bsp_display_lock(1000)) return ESP_ERR_TIMEOUT;
    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    build_idle(scr);
    build_rec(scr);
    build_settings(scr);
    build_dialogs(scr);
    show(p_rec, false);
    show(p_set, false);
    show(p_confirm, false);
    show(p_alert, false);
    bsp_display_unlock();
    return ESP_OK;
}

void ui_flash_mark(void) { s_mark_until = esp_timer_get_time() + 1000000; }

static void fmt_hms(char *b, size_t n, int64_t s)
{
    snprintf(b, n, "%d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60), (int)(s % 60));
}

static void fmt_space(char *b, size_t n)
{
    uint32_t fr = 0, tot = 0;
    storage_free_mb(&fr, &tot);
    switch (storage_state()) {
    case SD_STATE_OK:  snprintf(b, n, "SD %.1f/%.1f GB free", fr / 1024.0, tot / 1024.0); break;
    case SD_STATE_DEV: snprintf(b, n, "DEV %lu MB free", (unsigned long)fr); break;
    case SD_STATE_CHECKING: snprintf(b, n, "SD ..."); break;
    default: snprintf(b, n, "NO SD"); break;
    }
}

void ui_update(void)
{
    static batt_t bat = {.percent = -1};
    static int64_t last_bat = -10000000;   // read at the first call
    int64_t now = esp_timer_get_time();
    if (now - last_bat > 5000000) {
        board_battery(&bat);
        last_bat = now;
    }
    char b[128], sp[40], bt[24];
    fmt_space(sp, sizeof(sp));
    if (bat.percent >= 0) snprintf(bt, sizeof(bt), "Bat %d%%%s", bat.percent, bat.charging ? "+" : "");
    else snprintf(bt, sizeof(bt), "Bat --");

    if (!bsp_display_lock(100)) return;
    bool rec = g.recording;
    show(p_idle, !rec);
    show(p_rec, rec);
    if (rec) {
        show(p_set, false);
        show(p_confirm, false);
        show(p_alert, false);
    }

    if (!rec) {
        if (g.notice_pending) {            // START refused or recording stopped by the watch: say why
            g.notice_pending = false;
            show(p_set, false);
            show(p_confirm, false);
            alert(g.notice);
            lv_display_trigger_activity(NULL);   // wake a dimmed screen
        }
        snprintf(b, sizeof(b), "%s   %s", bt, sp);
        lv_label_set_text(l_status, b);
        uint32_t fr = 0;
        storage_free_mb(&fr, NULL);
        sd_state_t st = storage_state();
        const char *warn = NULL;
        uint32_t wcol = C_RED;
        bool can_start = false;
        bool on_batt = bat.percent >= 0 && !bat.usb && bat.mv > 0;
        if (on_batt && bat.mv < LOW_BATT_START_MV) warn = "BATTERY LOW - charge the watch";
        else if (st == SD_STATE_CHECKING) { warn = "Checking SD card..."; wcol = C_DIM; }
        else if (st == SD_STATE_NONE) warn = "NO SD CARD - insert a card";
        else if (st == SD_STATE_UNREADABLE) warn = "SD CARD NOT READABLE";
        else if (st == SD_STATE_DEV) { warn = "DEV STORAGE - not for data"; wcol = C_AMBER; can_start = true; }
        else if (fr < MIN_FREE_MB_START) warn = "SD CARD FULL - copy data off";
        else {
            can_start = true;
            if (fr < 2048) { warn = "SD card almost full"; wcol = C_AMBER; }
            else if (on_batt && bat.mv < BATT_WARN_MV) { warn = "Battery low - charge soon"; wcol = C_AMBER; }
        }
        show(l_warn, warn != NULL);
        if (warn) {
            lv_label_set_text(l_warn, warn);
            lv_obj_set_style_text_color(l_warn, lv_color_hex(wcol), 0);
        }
        lv_obj_set_style_bg_color(b_start, lv_color_hex(can_start ? C_GREEN : C_PANEL), 0);
        snprintf(b, sizeof(b), "P%03d", g_set.participant);
        lv_label_set_text(l_pid, b);
        lv_obj_set_style_bg_color(o_side, lv_color_hex(g_set.side == 'L' ? C_LEFT : g_set.side == 'R' ? C_RIGHT : C_UNSET), 0);
        lv_label_set_text(l_side, g_set.side == 'L' ? "LEFT WRIST" : g_set.side == 'R' ? "RIGHT WRIST" : "WRIST NOT SET");
        static int64_t last_scan = -100000000;
        static int next_s = 1, scanned_pid = -1;
        if (storage_root() && (scanned_pid != g_set.participant || now - last_scan > 10000000)) {
            next_s = storage_next_session(g_set.participant);
            scanned_pid = g_set.participant;
            last_scan = now;
        }
        if (storage_root()) snprintf(b, sizeof(b), "Next recording: session S%02d", next_s);
        else snprintf(b, sizeof(b), "Recording needs an SD card");
        lv_label_set_text(l_next, b);
        if (g.last_saved[0]) {
            lv_label_set_text(l_saved, g.last_saved);
            bool ok = !strncmp(g.last_saved, "Saved", 5) && !strstr(g.last_saved, "STOPPED") && !strstr(g.last_saved, "gaps");
            lv_obj_set_style_text_color(l_saved, lv_color_hex(ok ? C_GREEN : C_AMBER), 0);
        } else {
            char mac[16];
            board_mac_str(mac, sizeof(mac));
            snprintf(b, sizeof(b), "%s %s  |  id %s", FW_NAME, FW_VERSION, mac + 6);
            lv_label_set_text(l_saved, b);
        }
    } else {
        int64_t el = (now - g.start_us) / 1000000;
        char t[16];
        fmt_hms(t, sizeof(t), el);
        lv_label_set_text(l_rec, t);
        lv_obj_set_style_bg_opa(o_dot, (el % 2) ? LV_OPA_30 : LV_OPA_COVER, 0);
        snprintf(b, sizeof(b), "%s  -  %s", g.session_name, g_set.side == 'L' ? "LEFT" : "RIGHT");
        lv_label_set_text(l_id, b);
        snprintf(b, sizeof(b), "IMU %.1f Hz   rows %lu%s", g.imu_hz, (unsigned long)g.imu_rows,
                 g.imu_fail ? "   FAILS!" : "");
        lv_label_set_text(l_imu, b);
        lv_obj_set_style_text_color(l_imu, lv_color_hex(g.imu_fail ? C_AMBER : C_DIM), 0);
        int lvl = (int)(g.audio_peak * 100);
        lv_bar_set_value(bar_mic, lvl > 100 ? 100 : lvl, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(bar_mic, lv_color_hex(g.audio_peak > 0.97f ? C_RED : C_GREEN), LV_PART_INDICATOR);
        fmt_hms(t, sizeof(t), (int64_t)(g.audio_samples / AUDIO_HZ));
        snprintf(b, sizeof(b), "Audio %s   gaps %llu", t, (unsigned long long)(g.audio_dropped / AUDIO_CHUNK_FRAMES));
        lv_label_set_text(l_audio, b);
        lv_obj_set_style_text_color(l_audio, lv_color_hex(g.audio_dropped ? C_AMBER : C_DIM), 0);
        snprintf(b, sizeof(b), "%s   %s", sp, bt);
        lv_label_set_text(l_store, b);
        show(l_mark, now < s_mark_until);
        if (!s_stop_fired && !s_stop_holding) lv_label_set_text(l_stop, "HOLD 2 s TO STOP");
    }
    if (!rec) s_stop_fired = false;

    // brightness: AUTO-DIM lowers it when untouched (60 s recording, 5 min idle); ALWAYS ON never dims
    uint32_t inactive = lv_display_get_inactive_time(NULL);
    int want = rec ? 70 : 80;
    if (!g_set.always_on && inactive > (rec ? 60000u : 300000u)) want = 35;
    if (want != s_brightness) {
        bsp_display_brightness_set(want);
        s_brightness = want;
    }
    bsp_display_unlock();
}
