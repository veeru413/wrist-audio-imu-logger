// QMI8658 IMU at a fixed 100 Hz grid on the watch clock.
//
// The sensor runs at 224.2 Hz with its low-pass filter at ~30 Hz (13.37 % of ODR), and a
// task wakes every 10 ms (vTaskDelayUntil on the 1 kHz tick) to read the newest sample.
// So the file is a true 100 Hz series: row n is slot n, and t_us is the exact read time.
// A failed read leaves a gap in n; nothing is duplicated or invented.
#include <string.h>
#include <math.h>
#include "app.h"
#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

static const char *TAG = "IMU";
static i2c_master_dev_handle_t s_dev;

#define REG_WHO_AM_I 0x00
#define REG_CTRL1    0x02
#define REG_CTRL2    0x03
#define REG_CTRL3    0x04
#define REG_CTRL5    0x06
#define REG_CTRL7    0x08
#define REG_AX_L     0x35
#define REG_RESET    0x60

static esp_err_t wr(uint8_t reg, uint8_t v)
{
    uint8_t b[2] = {reg, v};
    return i2c_master_transmit(s_dev, b, 2, 20);
}
static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t n)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, n, 20);
}

esp_err_t imu_init(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    const uint8_t addrs[2] = {0x6B, 0x6A};
    uint8_t who = 0;
    for (int i = 0; i < 2; i++) {
        if (i2c_master_probe(bus, addrs[i], 50) != ESP_OK) continue;
        i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addrs[i],
                                   .scl_speed_hz = 400000};
        ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &cfg, &s_dev));
        if (rd(REG_WHO_AM_I, &who, 1) == ESP_OK && who == 0x05) {
            ESP_LOGI(TAG, "QMI8658 at 0x%02X", addrs[i]);
            break;
        }
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    if (!s_dev) {
        ESP_LOGE(TAG, "QMI8658 not found");
        return ESP_ERR_NOT_FOUND;
    }
    wr(REG_RESET, 0xB0);
    vTaskDelay(pdMS_TO_TICKS(30));
    esp_err_t e = wr(REG_CTRL1, 0x40);   // register auto-increment, little endian
    e |= wr(REG_CTRL2, 0x25);            // accel +-8 g, ODR 224.2 Hz (6-DOF mode)
    e |= wr(REG_CTRL3, 0x65);            // gyro +-1024 dps, ODR 224.2 Hz
    e |= wr(REG_CTRL5, 0x77);            // LPF on, 13.37 % of ODR (~30 Hz) for accel and gyro
    e |= wr(REG_CTRL7, 0x03);            // accel + gyro enabled
    vTaskDelay(pdMS_TO_TICKS(60));       // gyro start-up
    uint8_t c[6] = {0};
    rd(REG_CTRL1, c, 1); rd(REG_CTRL2, c + 1, 1); rd(REG_CTRL3, c + 2, 1); rd(REG_CTRL5, c + 3, 1); rd(REG_CTRL7, c + 4, 1);
    ESP_LOGI(TAG, "CTRL1..7 = %02X %02X %02X %02X %02X", c[0], c[1], c[2], c[3], c[4]);
    g.imu_ok = (e == ESP_OK);
    return e;
}

static void imu_task(void *arg)
{
    uint8_t raw[12];
    uint32_t n = 0;                // slot index within the session
    bool was_recording = false;
    uint32_t reads_in_window = 0;
    int64_t window_start = esp_timer_get_time();
    uint32_t fail_streak = 0;
    TickType_t last = xTaskGetTickCount();

    for (;;) {
        BaseType_t on_time = xTaskDelayUntil(&last, pdMS_TO_TICKS(IMU_PERIOD_MS));
        bool rec = g.recording;
        if (rec && !was_recording) n = 0;
        was_recording = rec;

        int64_t t = esp_timer_get_time();
        esp_err_t e = rd(REG_AX_L, raw, sizeof(raw));
        if (e == ESP_OK) {
            fail_streak = 0;
            int16_t v[6];
            for (int i = 0; i < 6; i++) v[i] = (int16_t)(raw[2 * i] | (raw[2 * i + 1] << 8));
            for (int i = 0; i < 3; i++) g.acc_g[i] = v[i] / IMU_ACC_LSB_PER_G;
            reads_in_window++;
            if (rec) {
                imu_row_t row = {.n = n, .t_us = t - g.start_us};
                memcpy(row.raw, v, sizeof(v));
                if (xRingbufferSend(g.imu_rb, &row, sizeof(row), 0) == pdTRUE) g.imu_rows++;
                else g.imu_fail++;   // writer could not keep up (should never happen)
            }
        } else if (rec) {
            g.imu_fail++;
            if (++fail_streak == 1) app_event(EV_IMU_FAIL, "i2c read failed");
        }
        if (rec) {
            if (on_time == pdFALSE) g.imu_late++;
            n++;
        }
        if (t - window_start >= 2000000) {
            g.imu_hz = reads_in_window * 1e6f / (float)(t - window_start);
            reads_in_window = 0;
            window_start = t;
        }
    }
}

void imu_start_task(void)
{
    xTaskCreatePinnedToCore(imu_task, "imu", 4096, NULL, 20, NULL, 0);
}
