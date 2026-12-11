// Persistent settings in NVS: wrist side, participant number, mic gain, screen mode.
#include <string.h>
#include "app.h"
#include "nvs.h"
#include "esp_log.h"

settings_t g_set = {.side = '?', .participant = 1, .gain_db = AUDIO_DEFAULT_GAIN};

void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open("logger", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t side = '?', aon = 0;
    int32_t pid = 1, gain10 = (int32_t)(AUDIO_DEFAULT_GAIN * 10);
    nvs_get_u8(h, "side", &side);
    nvs_get_i32(h, "pid", &pid);
    nvs_get_i32(h, "gain10", &gain10);
    nvs_get_u8(h, "aon", &aon);
    nvs_close(h);
    g_set.always_on = aon != 0;
    g_set.side = (side == 'L' || side == 'R') ? (char)side : '?';
    g_set.participant = (pid >= 1 && pid <= 999) ? pid : 1;
    g_set.gain_db = (gain10 >= 0 && gain10 <= 370) ? gain10 / 10.0f : AUDIO_DEFAULT_GAIN;
    ESP_LOGI("SETTINGS", "side=%c participant=P%03d gain=%.1f dB screen=%s", g_set.side, g_set.participant,
             g_set.gain_db, g_set.always_on ? "always-on" : "auto-dim");
}

void settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open("logger", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "side", (uint8_t)g_set.side);
    nvs_set_i32(h, "pid", g_set.participant);
    nvs_set_i32(h, "gain10", (int32_t)(g_set.gain_db * 10 + 0.5f));
    nvs_set_u8(h, "aon", g_set.always_on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}
