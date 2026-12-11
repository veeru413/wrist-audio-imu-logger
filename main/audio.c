// ES7210 microphone -> 16 kHz, 16-bit mono PCM.
//
// Audio and IMU use the same watch clock. Every 1 s an ANCHOR event records
// (t_us, audio samples so far) so the offline script can map audio sample index to watch
// time exactly. If the writer ever falls behind and the PSRAM buffer is full, the lost
// chunk is replaced by zeros (and logged), so the WAV timeline never shifts.
#include <string.h>
#include <stdlib.h>
#include "app.h"
#include "bsp/esp-bsp.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"

static const char *TAG = "AUDIO";
static esp_codec_dev_handle_t s_mic;
#define AUDIO_DMA_FRAMES 480   // frames per DMA buffer (30 ms)
static bool on_rx_overflow(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx);
static i2s_chan_handle_t s_rx;

#define PIN_MCLK 16
#define PIN_BCLK 41
#define PIN_WS   45
#define PIN_DIN  42

esp_err_t audio_init(float gain_db)
{
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.dma_desc_num = 32;
    cc.dma_frame_num = AUDIO_DMA_FRAMES;          // 32 x 30 ms = 960 ms of DMA buffering (rides out storage stalls)
    ESP_ERROR_CHECK(i2s_new_channel(&cc, NULL, &s_rx));
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {.mclk = PIN_MCLK, .bclk = PIN_BCLK, .ws = PIN_WS, .dout = I2S_GPIO_UNUSED, .din = PIN_DIN},
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_rx, &std));
    i2s_event_callbacks_t cbs = {.on_recv_q_ovf = on_rx_overflow};
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(s_rx, &cbs, NULL));
    ESP_ERROR_CHECK(i2s_channel_enable(s_rx));

    audio_codec_i2s_cfg_t i2s_cfg = {.port = I2S_NUM_0, .rx_handle = s_rx, .tx_handle = NULL};
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t i2c_cfg = {.port = CONFIG_BSP_I2C_NUM, .addr = ES7210_CODEC_DEFAULT_ADDR,
                                     .bus_handle = bsp_i2c_get_handle()};
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    es7210_codec_cfg_t es_cfg = {.ctrl_if = ctrl_if};
    const audio_codec_if_t *codec_if = es7210_codec_new(&es_cfg);
    if (!data_if || !ctrl_if || !codec_if) {
        ESP_LOGE(TAG, "codec interface creation failed");
        return ESP_FAIL;
    }
    esp_codec_dev_cfg_t dev_cfg = {.dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = codec_if, .data_if = data_if};
    s_mic = esp_codec_dev_new(&dev_cfg);
    esp_codec_dev_sample_info_t fs = {.bits_per_sample = 16, .channel = 1, .sample_rate = AUDIO_HZ};
    if (!s_mic || esp_codec_dev_open(s_mic, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "ES7210 open failed");
        return ESP_FAIL;
    }
    audio_set_gain(gain_db);
    g.audio_ok = true;
    ESP_LOGI(TAG, "ES7210 ready: %d Hz, 16-bit mono, gain %.1f dB", AUDIO_HZ, gain_db);
    return ESP_OK;
}

esp_err_t audio_set_gain(float gain_db)
{
    if (!s_mic) return ESP_ERR_INVALID_STATE;
    return esp_codec_dev_set_in_gain(s_mic, gain_db) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

static volatile uint32_t s_ovf_count;   // DMA buffers the I2S driver had to drop

static IRAM_ATTR bool on_rx_overflow(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    s_ovf_count++;
    return false;
}

// Push `frames` zero samples (silence) to keep the WAV timeline intact. Returns frames not yet sent.
static uint32_t push_zeros(const int16_t *zeros, uint32_t frames)
{
    while (frames > 0) {
        uint32_t n = frames > AUDIO_CHUNK_FRAMES ? AUDIO_CHUNK_FRAMES : frames;
        if (xRingbufferSend(g.audio_rb, zeros, n * sizeof(int16_t), 0) != pdTRUE) break;
        frames -= n;
        g.audio_samples += n;
    }
    return frames;
}

static void audio_task(void *arg)
{
    const size_t bytes = AUDIO_CHUNK_FRAMES * sizeof(int16_t);
    int16_t *buf = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    int16_t *zeros = heap_caps_calloc(1, bytes, MALLOC_CAP_INTERNAL);
    uint32_t pending_zero = 0, chunk_count = 0, ovf_seen = s_ovf_count;
    bool was_recording = false;

    for (;;) {
        esp_err_t rr = esp_codec_dev_read(s_mic, buf, bytes);
        bool rec = g.recording;
        if (rec && !was_recording) { pending_zero = 0; chunk_count = 0; ovf_seen = s_ovf_count; }
        was_recording = rec;

        // DMA buffers lost while the CPU was stalled -> the same number of zero samples
        uint32_t ovf = s_ovf_count;
        if (ovf != ovf_seen) {
            uint32_t lost = (ovf - ovf_seen) * AUDIO_DMA_FRAMES;
            ovf_seen = ovf;
            if (rec) {
                pending_zero += lost;
                g.audio_dropped += lost;
                app_event(EV_AUDIO_DROP, "i2s dma overflow; zero-filled");
            }
        }
        if (rr != ESP_CODEC_DEV_OK) {
            g.audio_ok = false;
            if (rec) {           // keep the timeline: a failed read becomes silence
                pending_zero += AUDIO_CHUNK_FRAMES;
                g.audio_dropped += AUDIO_CHUNK_FRAMES;
                app_event(EV_AUDIO_DROP, "i2s read error; zero-filled");
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        g.audio_ok = true;

        int peak = 0;
        for (int i = 0; i < AUDIO_CHUNK_FRAMES; i++) {
            int a = abs(buf[i]);
            if (a > peak) peak = a;
        }
        float p = peak / 32768.0f, prev = g.audio_peak * 0.85f;
        g.audio_peak = p > prev ? p : prev;
        if (!rec) continue;

        if (peak >= 32700) g.audio_clip_chunks++;
        if (pending_zero) pending_zero = push_zeros(zeros, pending_zero);
        if (pending_zero == 0 && xRingbufferSend(g.audio_rb, buf, bytes, 0) == pdTRUE) {
            g.audio_samples += AUDIO_CHUNK_FRAMES;
        } else {
            if (pending_zero == 0) app_event(EV_AUDIO_DROP, "buffer full; zero-filled");
            pending_zero += AUDIO_CHUNK_FRAMES;
            g.audio_dropped += AUDIO_CHUNK_FRAMES;
        }
        if (++chunk_count % ANCHOR_EVERY_CHUNKS == 0) app_event(EV_ANCHOR, "");
    }
}

void audio_start_task(void)
{
    xTaskCreatePinnedToCore(audio_task, "audio", 4096, NULL, 19, NULL, 0);
}
