// Board helpers: shared I2C bus (from the Waveshare BSP), AXP2101 PMU, PCF85063 RTC.
// The ESP-IDF i2c_master driver serialises transactions on a bus, so no extra mutex.
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_mac.h"

static const char *TAG = "BOARD";

#define ADDR_AXP2101  0x34
#define ADDR_PCF85063 0x51

static i2c_master_dev_handle_t s_pmu, s_rtc;
static volatile int s_sim_mv;   // >0: simulated battery voltage (test only)

static esp_err_t rd(i2c_master_dev_handle_t d, uint8_t reg, uint8_t *buf, size_t n)
{
    return i2c_master_transmit_receive(d, &reg, 1, buf, n, 50);
}
static esp_err_t wr(i2c_master_dev_handle_t d, uint8_t reg, uint8_t v)
{
    uint8_t b[2] = {reg, v};
    return i2c_master_transmit(d, b, 2, 50);
}

esp_err_t board_init(void)
{
    ESP_ERROR_CHECK(bsp_i2c_init());
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .scl_speed_hz = 400000};

    cfg.device_address = ADDR_AXP2101;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &cfg, &s_pmu));
    cfg.device_address = ADDR_PCF85063;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &cfg, &s_rtc));

    uint8_t id = 0, adc = 0;
    if (rd(s_pmu, 0x03, &id, 1) == ESP_OK) {
        if (rd(s_pmu, 0x30, &adc, 1) == ESP_OK) wr(s_pmu, 0x30, adc | 0x01);  // VBAT ADC on
        // Power key: hard power-off only after holding 10 s (bits[3:2] = 11), so a watch is not
        // switched off by an accidental press during a recording. Short presses do nothing.
        uint8_t pk = 0;
        if (rd(s_pmu, 0x27, &pk, 1) == ESP_OK) wr(s_pmu, 0x27, (pk & 0xF3) | (0x03 << 2));
        ESP_LOGI(TAG, "AXP2101 ok (id 0x%02X)", id);
    } else {
        ESP_LOGW(TAG, "AXP2101 not responding");
    }
    struct tm t;
    if (board_rtc_get(&t)) {
        ESP_LOGI(TAG, "RTC %04d-%02d-%02d %02d:%02d:%02d%s", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                 t.tm_hour, t.tm_min, t.tm_sec, board_rtc_valid() ? "" : " (NOT SET)");
    }
    return ESP_OK;
}

esp_err_t board_battery(batt_t *o)
{
    uint8_t st1 = 0, st2 = 0, soc = 0, v[2] = {0};
    esp_err_t e = rd(s_pmu, 0x00, &st1, 1);
    e |= rd(s_pmu, 0x01, &st2, 1);
    e |= rd(s_pmu, 0xA4, &soc, 1);
    e |= rd(s_pmu, 0x34, v, 2);
    if (e != ESP_OK) return ESP_FAIL;
    bool bat = st1 & (1 << 3);
    o->usb = st1 & (1 << 5);
    o->charging = ((st2 >> 5) & 0x03) == 0x01;
    o->percent = bat ? soc : -1;
    o->mv = bat ? ((((int)(v[0] & 0x3F)) << 8) | v[1]) : 0;
    if (s_sim_mv > 0) {           // console "simbatt": pretend to run on a battery at s_sim_mv
        o->mv = s_sim_mv;
        o->usb = o->charging = false;
        if (o->percent < 0) o->percent = 0;
    }
    return ESP_OK;
}

bool board_battery_low(int limit_mv, batt_t *out)
{
    batt_t t;
    if (!out) out = &t;
    return board_battery(out) == ESP_OK && out->percent >= 0 && !out->usb && out->mv > 0 && out->mv < limit_mv;
}

void board_battery_simulate(int mv) { s_sim_mv = mv; }

static uint8_t bcd2dec(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t dec2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

bool board_rtc_get(struct tm *t)
{
    uint8_t d[7] = {0};
    if (rd(s_rtc, 0x04, d, 7) != ESP_OK) return false;
    memset(t, 0, sizeof(*t));
    t->tm_sec = bcd2dec(d[0] & 0x7F);
    t->tm_min = bcd2dec(d[1] & 0x7F);
    t->tm_hour = bcd2dec(d[2] & 0x3F);
    t->tm_mday = bcd2dec(d[3] & 0x3F);
    t->tm_wday = d[4] & 0x07;
    t->tm_mon = bcd2dec(d[5] & 0x1F) - 1;
    t->tm_year = bcd2dec(d[6]) + 100;
    return true;
}

bool board_rtc_valid(void)
{
    struct tm t;
    return board_rtc_get(&t) && (t.tm_year + 1900) >= 2025 && t.tm_mon >= 0 && t.tm_mon < 12;
}

esp_err_t board_rtc_set(const struct tm *t)
{
    uint8_t b[8] = {0x04,
                    dec2bcd(t->tm_sec) & 0x7F, dec2bcd(t->tm_min), dec2bcd(t->tm_hour), dec2bcd(t->tm_mday),
                    (uint8_t)(t->tm_wday & 0x07), dec2bcd(t->tm_mon + 1), dec2bcd(t->tm_year % 100)};
    return i2c_master_transmit(s_rtc, b, sizeof(b), 50);
}

void board_time_str(char *buf, size_t n, const char *fmt)
{
    struct tm t;
    if (board_rtc_get(&t) && board_rtc_valid()) strftime(buf, n, fmt, &t);
    else snprintf(buf, n, "unset");
}

void board_mac_str(char *buf, size_t n)
{
    uint8_t m[6] = {0};
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(buf, n, "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}
