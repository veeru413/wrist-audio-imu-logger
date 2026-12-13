// AudioIMU_Logger -- main: init, control loop, events and commands.
//
// Tasks:  imu (core 0, prio 20)  audio (core 0, prio 19)  writer (core 1, prio 6)
//         control loop = this task (core 1)  LVGL (core 1, prio 3)  console (core 1, prio 2)
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "freertos/task.h"

static const char *TAG = "MAIN";
app_t g;
extern bool g_bench;   // storage.c: console "bench" records to /dev/null

#define PIN_BOOT_BTN 0

const char *stop_reason_str(stop_reason_t r)
{
    switch (r) {
    case STOP_BUTTON: return "user";
    case STOP_CONSOLE: return "console";
    case STOP_LOW_BATTERY: return "low_battery";
    case STOP_STORAGE_FULL: return "storage_full";
    default: return "storage_error";
    }
}

void app_event(ev_type_t type, const char *detail)
{
    if (!g.recording && type != EV_STOP) return;
    event_t e = {.t_us = esp_timer_get_time() - g.start_us, .audio_sample = g.audio_samples, .type = type};
    if (detail) strlcpy(e.detail, detail, sizeof(e.detail));
    for (char *c = e.detail; *c; c++) if (*c == ',' || *c == '\n' || *c == '\r') *c = ';';
    if (xQueueSend(g.ev_q, &e, 0) != pdTRUE) g.ev_dropped++;
}

void app_command(cmd_t c) { xQueueSend(g.cmd_q, &c, 0); }

void app_notice(const char *msg)
{
    strlcpy(g.notice, msg, sizeof(g.notice));
    g.notice_pending = true;
}

static bool alloc_buffers(void)
{
    StaticRingbuffer_t *as = heap_caps_malloc(sizeof(StaticRingbuffer_t), MALLOC_CAP_INTERNAL);
    uint8_t *ab = heap_caps_malloc(AUDIO_RB_BYTES, MALLOC_CAP_SPIRAM);
    StaticRingbuffer_t *is = heap_caps_malloc(sizeof(StaticRingbuffer_t), MALLOC_CAP_INTERNAL);
    uint8_t *ib = heap_caps_malloc(IMU_RB_BYTES, MALLOC_CAP_SPIRAM);
    if (!as || !ab || !is || !ib) return false;
    g.audio_rb = xRingbufferCreateStatic(AUDIO_RB_BYTES, RINGBUF_TYPE_BYTEBUF, ab, as);
    g.imu_rb = xRingbufferCreateStatic(IMU_RB_BYTES, RINGBUF_TYPE_NOSPLIT, ib, is);
    g.ev_q = xQueueCreate(64, sizeof(event_t));
    g.cmd_q = xQueueCreate(8, sizeof(cmd_t));
    return g.audio_rb && g.imu_rb && g.ev_q && g.cmd_q;
}

static void handle_command(cmd_t c)
{
    esp_err_t e;
    switch (c) {
    case CMD_START:
        if (g.recording) break;
        if (g_set.side == '?') {
            snprintf(g.last_saved, sizeof(g.last_saved), "Set LEFT/RIGHT in SETTINGS first");
            break;
        }
        {
            batt_t b;   // a flat battery would stop the recording at once: refuse and say why
            if (board_battery_low(LOW_BATT_START_MV, &b)) {
                char m[160];
                snprintf(m, sizeof(m), "BATTERY TOO LOW\n\n%d %%  (%.2f V)\n\nCharge the watch,\nthen press START.",
                         b.percent, b.mv / 1000.0);
                app_notice(m);
                snprintf(g.last_saved, sizeof(g.last_saved), "Not started: battery low - charge the watch");
                ESP_LOGW(TAG, "start refused: battery %d%% %d mV (needs %d mV or USB power)", b.percent, b.mv,
                         LOW_BATT_START_MV);
                break;
            }
        }
        e = storage_session_start();
        if (e != ESP_OK) {
            snprintf(g.last_saved, sizeof(g.last_saved), "START FAILED: %s",
                     e == ESP_ERR_NO_MEM ? "SD card full" : e == ESP_ERR_NOT_FOUND ? "no SD card" : "SD card error");
            ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(e));
        }
        break;
    case CMD_STOP:
        storage_session_stop(STOP_BUTTON);
        break;
    case CMD_NEW_PARTICIPANT:
        if (g.recording) break;
        if (g_set.participant < 999) g_set.participant++;
        settings_save();
        g.last_saved[0] = 0;
        ESP_LOGI(TAG, "new participant P%03d", g_set.participant);
        break;
    default:
        break;
    }
}

void app_main(void)
{
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    settings_load();
    if (!alloc_buffers()) {
        ESP_LOGE(TAG, "PSRAM buffer allocation failed");
        return;
    }
    board_init();
    ui_init();
    if (imu_init() != ESP_OK) ESP_LOGE(TAG, "IMU init failed");
    if (audio_init(g_set.gain_db) != ESP_OK) ESP_LOGE(TAG, "audio init failed");
    if (storage_init() != ESP_OK) ESP_LOGW(TAG, "no SD card yet");

    // If the last restart was not a normal power-on/reset, say so on screen (helps remote debugging).
    esp_reset_reason_t rr = esp_reset_reason();
    const char *rrs = rr == ESP_RST_PANIC ? "crash" : rr == ESP_RST_BROWNOUT ? "low voltage (brownout)"
                    : (rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT) ? "watchdog" : NULL;
    if (rrs) {
        snprintf(g.last_saved, sizeof(g.last_saved), "Restarted after %s - note it", rrs);
        ESP_LOGE(TAG, "last reset reason: %s (%d)", rrs, rr);
    }
    imu_start_task();
    audio_start_task();
    console_start();

    gpio_config_t io = {.pin_bit_mask = 1ULL << PIN_BOOT_BTN, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);

    ESP_LOGI(TAG, "%s %s ready. side=%c P%03d storage=%s", FW_NAME, FW_VERSION, g_set.side, g_set.participant,
             storage_is_sd() ? (storage_root() ? "SD" : "SD (counting free space)") : storage_root() ? "INTERNAL DEV" : "NONE");

    int64_t last_ui = 0, last_check = 0, last_print = 0;
    int low_batt_n = 0;   // low readings in a row (one reading can dip while the card is written)
    bool btn_prev = true;
    for (;;) {
        cmd_t c;
        if (xQueueReceive(g.cmd_q, &c, pdMS_TO_TICKS(50)) == pdTRUE) handle_command(c);

        bool btn = gpio_get_level(PIN_BOOT_BTN);
        if (!btn && btn_prev && g.recording) {
            app_event(EV_MARK, "boot button");
            ui_flash_mark();
        }
        btn_prev = btn;

        int64_t now = esp_timer_get_time();
        if (!g.recording) low_batt_n = 0;
        if (g.recording && now - last_check > 5000000) {
            last_check = now;
            batt_t b;
            uint32_t fr = 0;
            storage_free_mb(&fr, NULL);
            if (g.storage_error) storage_session_stop(STOP_STORAGE_ERROR);
            else if (!g_bench && fr < (storage_is_sd() ? MIN_FREE_MB_STOP : 2)) storage_session_stop(STOP_STORAGE_FULL);
            else if (board_battery_low(LOW_BATT_STOP_MV, &b)) {
                ESP_LOGW(TAG, "battery low: %d%% %d mV (%d/2)", b.percent, b.mv, low_batt_n + 1);
                if (++low_batt_n >= 2) storage_session_stop(STOP_LOW_BATTERY);
            } else {
                low_batt_n = 0;
            }
        }
        if (now - last_ui > 250000) {
            last_ui = now;
            ui_update();
        }
        if (g.recording && !g_console_quiet && now - last_print > 10000000) {
            last_print = now;
            printf("REC %s t=%.0fs imu_rows=%lu imu_hz=%.2f fails=%lu late=%lu audio=%.1fs zero=%llu clip=%lu\n",
                   g.session_name, (now - g.start_us) / 1e6, (unsigned long)g.imu_rows, g.imu_hz,
                   (unsigned long)g.imu_fail, (unsigned long)g.imu_late, g.audio_samples / (double)AUDIO_HZ,
                   (unsigned long long)g.audio_dropped, (unsigned long)g.audio_clip_chunks);
        }
    }
}
