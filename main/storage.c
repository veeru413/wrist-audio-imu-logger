// Storage: microSD card only (FAT32 or exFAT, any size). Without a readable card the watch
// refuses to record and says why on screen; a card inserted later is picked up automatically.
// (Internal flash can still be mounted for bench tests through the USB console "devstore".)
//
// Layout:
//   <root>/BIWATCH/P003/P003_S02_L/P003_S02_L_imu.csv
//                                 /P003_S02_L_audio.wav
//                                 /P003_S02_L_events.csv
//                                 /P003_S02_L_meta.json
// A new participant just gets a new P### folder; nothing is ever overwritten or deleted.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include "app.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "diskio_sdmmc.h"
#include "diskio_wl.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"

static const char *TAG = "STORAGE";

#define PIN_SD_MOSI 1
#define PIN_SD_SCK  2
#define PIN_SD_MISO 3
#define PIN_SD_CS   17

#define FSYNC_EVERY_US   (5 * 1000000LL)
#define FREECHECK_EVERY_US (30 * 1000000LL)
#define LINEBUF_BYTES    (16 * 1024)
#define AUDIO_IO_BYTES   (32 * 1024)

static bool s_sd;
static const char *volatile s_root = NULL;
static volatile sd_state_t s_state = SD_STATE_CHECKING;
static char s_fs_type[8] = "-";
static uint32_t s_mount_khz;
static sdmmc_card_t *s_card;
static wl_handle_t s_wl = WL_INVALID_HANDLE;
static volatile uint32_t s_free_mb, s_total_mb;

static FILE *f_imu, *f_wav, *f_ev;
static TaskHandle_t s_writer;
static SemaphoreHandle_t s_writer_done;
static volatile bool s_stop_req;
static int s_session_no;
static char s_start_rtc[32];

// writer statistics (written into meta.json)
static uint64_t st_audio_bytes;
static uint32_t st_imu_rows_written, st_last_n, st_events;
static int64_t st_last_imu_t, st_anchor_t;
static int64_t st_dev_min, st_dev_max;   // audio samples written minus 16 kHz x watch time
bool g_bench;                              // console "bench": record to /dev/null (timing test)
static uint64_t st_anchor_samples;

// ------------------------------------------------------------------------------------
static void refresh_free(void)
{
    uint64_t total = 0, freeb = 0;
    if (s_root && esp_vfs_fat_info(s_root, &total, &freeb) == ESP_OK) {
        s_free_mb = (uint32_t)(freeb >> 20);
        s_total_mb = (uint32_t)(total >> 20);
    }
}

void storage_refresh_free(void) { refresh_free(); }

bool storage_free_mb(uint32_t *free_mb, uint32_t *total_mb)
{
    if (!s_root) return false;
    if (free_mb) *free_mb = s_free_mb;
    if (total_mb) *total_mb = s_total_mb;
    return true;
}

bool storage_is_sd(void) { return s_sd; }
const char *storage_root(void) { return s_root; }

sd_state_t storage_state(void) { return s_state; }
const char *storage_fs_type(void) { return s_fs_type; }

static esp_err_t mount_sd_at(int khz)
{
    spi_bus_config_t bus = {.mosi_io_num = PIN_SD_MOSI, .miso_io_num = PIN_SD_MISO, .sclk_io_num = PIN_SD_SCK,
                            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 32 * 1024};
    esp_err_t e = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return e;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    host.max_freq_khz = khz;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = PIN_SD_CS;
    slot.host_id = SPI3_HOST;
    // never format: a card that does not mount must not be wiped
    esp_vfs_fat_sdmmc_mount_config_t mc = {.format_if_mount_failed = false, .max_files = 8,
                                           .allocation_unit_size = 32 * 1024};
    e = esp_vfs_fat_sdspi_mount("/sdcard", &host, &slot, &mc, &s_card);
    if (e != ESP_OK) spi_bus_free(SPI3_HOST);
    return e;
}

// Try the card at 20, 10 and 4 MHz (recording needs only ~45 kB/s). ESP_FAIL from the mount means
// the card answered but has no FAT32/exFAT file system; a slower clock will not help then.
static esp_err_t mount_sd(bool quiet)
{
    static const int khz[] = {20000, 10000, 4000};
    static const char *tags[] = {"vfs_fat_sdmmc", "sdmmc_common", "sdmmc_sd", "sdmmc_init", "sdspi_host", "gpio"};
    esp_log_level_t lv[6];
    for (int i = 0; i < 6; i++) {
        lv[i] = esp_log_level_get(tags[i]);
        if (quiet) esp_log_level_set(tags[i], ESP_LOG_NONE);   // background retry: keep the console clean
    }
    esp_err_t e = ESP_FAIL;
    static unsigned rot;   // background retries: one attempt each, rotating 20 -> 10 -> 4 MHz
    for (int i = 0; i < 3; i++) {
        int k = quiet ? (int)(rot++ % 3) : i;
        e = mount_sd_at(khz[k]);
        if (e == ESP_OK) { s_mount_khz = khz[k]; break; }
        if (e == ESP_FAIL || quiet) break;
    }
    if (quiet)
        for (int i = 0; i < 6; i++) esp_log_level_set(tags[i], lv[i]);
    return e;
}

static void detect_fs_type(void)
{
    FATFS *fs = NULL;
    DWORD fre = 0;
    char drv[3] = {(char)('0' + ff_diskio_get_pdrv_card(s_card)), ':', 0};
    strcpy(s_fs_type, "?");
    if (f_getfree(drv, &fre, &fs) == FR_OK && fs) {
        const char *t = fs->fs_type == FS_EXFAT ? "exFAT" : fs->fs_type == FS_FAT32 ? "FAT32"
                      : fs->fs_type == FS_FAT16 ? "FAT16" : "FAT12";
        strcpy(s_fs_type, t);
    }
}

static void on_mounted(const char *root, bool sd, sd_state_t st)
{
    char p[64];
    snprintf(p, sizeof(p), "%s/BIWATCH", root);
    mkdir(p, 0775);
    s_sd = sd;
    s_root = root;
    refresh_free();
    s_state = st;
    char spd[24] = "";
    if (sd) snprintf(spd, sizeof(spd), ", SPI %lu kHz", (unsigned long)s_mount_khz);
    ESP_LOGI(TAG, "%s mounted at %s (%s%s): %lu MB free of %lu MB", sd ? "SD card" : "Internal DEV storage", root,
             s_fs_type, spd, (unsigned long)s_free_mb, (unsigned long)s_total_mb);
}

static bool try_sd(bool quiet)
{
    esp_err_t e = mount_sd(quiet);
    if (e == ESP_OK) {
        if (!quiet) sdmmc_card_print_info(stdout, s_card);
        detect_fs_type();
        on_mounted("/sdcard", true, SD_STATE_OK);
        return true;
    }
    s_state = (e == ESP_FAIL) ? SD_STATE_UNREADABLE : SD_STATE_NONE;
    return false;
}

// Card was removed or failed: forget it; the background task mounts it again when it is back.
void storage_sd_lost(void)
{
    if (!s_sd || !s_root || g.recording) return;
    s_root = NULL;
    esp_vfs_fat_sdcard_unmount("/sdcard", s_card);
    spi_bus_free(SPI3_HOST);
    s_card = NULL;
    s_sd = false;
    s_free_mb = s_total_mb = 0;
    s_state = SD_STATE_NONE;
    ESP_LOGW(TAG, "SD card lost -> unmounted, waiting for a card");
}

static void sd_watch_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        if (!s_root && !g.recording) {
            int64_t t0 = esp_timer_get_time();
            bool ok = try_sd(true);
            ESP_LOGD(TAG, "SD retry %s (%lld ms)", ok ? "OK" : "no card", (esp_timer_get_time() - t0) / 1000);
        }
    }
}

esp_err_t storage_init(void)
{
    s_writer_done = xSemaphoreCreateBinary();
    int64_t t0 = esp_timer_get_time();
    if (!try_sd(false)) {
        vTaskDelay(pdMS_TO_TICKS(300));   // some cards need a moment after power-up
        try_sd(false);
    }
    if (!s_root)
        ESP_LOGW(TAG, "%s (%lld ms) - recording disabled until a card is inserted",
                 s_state == SD_STATE_UNREADABLE ? "SD card found but it has no FAT32/exFAT file system" : "No SD card",
                 (esp_timer_get_time() - t0) / 1000);
    xTaskCreatePinnedToCore(sd_watch_task, "sdwatch", 4096, NULL, 1, NULL, 1);
    return s_root ? ESP_OK : ESP_ERR_NOT_FOUND;
}

// Developer use only (USB console "devstore"): record to the 27 MB internal flash partition.
esp_err_t storage_use_internal(void)
{
    if (s_root || g.recording) return ESP_ERR_INVALID_STATE;
    esp_vfs_fat_mount_config_t mc = {.format_if_mount_failed = true, .max_files = 8,
                                     .allocation_unit_size = CONFIG_WL_SECTOR_SIZE};
    esp_err_t e = esp_vfs_fat_spiflash_mount_rw_wl("/data", "storage", &mc, &s_wl);
    if (e != ESP_OK) return e;
    FATFS *fs = NULL;
    DWORD fre = 0;
    char drv[3] = {(char)('0' + ff_diskio_get_pdrv_wl(s_wl)), ':', 0};
    if (f_getfree(drv, &fre, &fs) == FR_OK && fs) strcpy(s_fs_type, fs->fs_type == FS_EXFAT ? "exFAT" : "FAT");
    on_mounted("/data", false, SD_STATE_DEV);
    return ESP_OK;
}

// Developer test of the exFAT code path: re-format the internal DEV storage as exFAT.
esp_err_t storage_dev_format_exfat(void)
{
    if (s_state != SD_STATE_DEV || g.recording) return ESP_ERR_INVALID_STATE;
    char drv[3] = {(char)('0' + ff_diskio_get_pdrv_wl(s_wl)), ':', 0};
    FATFS *fs = NULL;
    DWORD fre = 0;
    if (f_getfree(drv, &fre, &fs) != FR_OK || !fs) return ESP_FAIL;
    const size_t wsz = 4096 * 4;
    void *work = malloc(wsz);
    if (!work) return ESP_ERR_NO_MEM;
    MKFS_PARM opt = {.fmt = FM_EXFAT, .n_fat = 1, .align = 0, .n_root = 0, .au_size = 0};
    FRESULT r = f_mkfs(drv, &opt, work, wsz);
    free(work);
    if (r != FR_OK) { ESP_LOGE(TAG, "f_mkfs exFAT failed (%d)", r); return ESP_FAIL; }
    f_mount(NULL, drv, 0);
    if (f_mount(fs, drv, 1) != FR_OK) return ESP_FAIL;
    strcpy(s_fs_type, fs->fs_type == FS_EXFAT ? "exFAT" : "FAT");
    on_mounted("/data", false, SD_STATE_DEV);
    return ESP_OK;
}

int storage_next_session(int participant)
{
    char pdir[64], prefix[16];
    snprintf(pdir, sizeof(pdir), "%s/BIWATCH/P%03d", s_root, participant);
    snprintf(prefix, sizeof(prefix), "P%03d_S", participant);
    int maxs = 0;
    DIR *d = opendir(pdir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            int s = 0;
            if (strncmp(de->d_name, prefix, strlen(prefix)) == 0 && sscanf(de->d_name + strlen(prefix), "%d", &s) == 1 &&
                s > maxs)
                maxs = s;
        }
        closedir(d);
    }
    return maxs + 1;
}

// ------------------------------------------------------------------------------------
typedef struct __attribute__((packed)) {
    char riff[4]; uint32_t riff_size; char wave[4];
    char fmt[4]; uint32_t fmt_size; uint16_t format, channels; uint32_t rate, byte_rate; uint16_t align, bits;
    char data[4]; uint32_t data_size;
} wav_hdr_t;

static void wav_header(FILE *f, uint64_t data_bytes)
{
    uint32_t ds = data_bytes > 0xFFFFFF00ULL ? 0xFFFFFF00U : (uint32_t)data_bytes;
    wav_hdr_t h = {{'R', 'I', 'F', 'F'}, 36 + ds, {'W', 'A', 'V', 'E'}, {'f', 'm', 't', ' '}, 16, 1, 1,
                   AUDIO_HZ, AUDIO_HZ * 2, 2, 16, {'d', 'a', 't', 'a'}, ds};
    long pos = ftell(f);
    fseek(f, 0, SEEK_SET);
    fwrite(&h, 1, sizeof(h), f);
    if (pos > (long)sizeof(h)) fseek(f, pos, SEEK_SET);
}

static const char *ev_name(uint8_t t)
{
    switch (t) {
    case EV_START: return "start";
    case EV_STOP: return "stop";
    case EV_MARK: return "mark";
    case EV_ANCHOR: return "anchor";
    case EV_AUDIO_DROP: return "audio_drop";
    case EV_IMU_FAIL: return "imu_fail";
    default: return "note";
    }
}

static void write_meta(bool complete, const char *stop_reason)
{
    char path[256], mac[16], stop_rtc[32];
    snprintf(path, sizeof(path), "%s/%s_meta.json", g.session_dir, g.session_name);
    FILE *f = fopen(path, "w");
    if (!f) return;
    board_mac_str(mac, sizeof(mac));
    board_time_str(stop_rtc, sizeof(stop_rtc), "%Y-%m-%dT%H:%M:%S");
    double dur = st_last_imu_t / 1e6;
    double audio_rate = st_anchor_t > 0 ? st_anchor_samples * 1e6 / (double)st_anchor_t : 0;
    double imu_rate = st_last_imu_t > 0 ? (st_imu_rows_written - 1) * 1e6 / (double)st_last_imu_t : 0;
    batt_t b = {0};
    board_battery(&b);
    fprintf(f,
            "{\n"
            "  \"firmware\": \"%s %s\",\n  \"build\": \"%s %s\",\n  \"device_mac\": \"%s\",\n"
            "  \"session\": \"%s\",\n  \"participant\": \"P%03d\",\n  \"session_no\": %d,\n  \"wrist\": \"%s\",\n"
            "  \"storage\": \"%s\",\n  \"filesystem\": \"%s\",\n  \"complete\": %s,\n  \"stop_reason\": \"%s\",\n"
            "  \"rtc_valid\": %s,\n  \"start_rtc\": \"%s\",\n  \"stop_rtc\": \"%s\",\n"
            "  \"clock\": \"t_us = microseconds since start on this watch's clock (imu.csv, events.csv)\",\n"
            "  \"imu\": {\"sensor\": \"QMI8658\", \"file\": \"%s_imu.csv\", \"grid_hz\": %d, \"sensor_odr_hz\": %.1f,\n"
            "          \"lpf\": \"13.37%% of ODR (~30 Hz)\", \"accel_range_g\": %d, \"gyro_range_dps\": %d,\n"
            "          \"units\": \"accel g, gyro deg/s, raw sensor axes\", \"rows\": %lu, \"slots\": %lu,\n"
            "          \"read_failures\": %lu, \"late_wakeups\": %lu, \"measured_hz\": %.3f},\n"
            "  \"audio\": {\"file\": \"%s_audio.wav\", \"sample_rate_hz\": %d, \"bits\": 16, \"channels\": 1,\n"
            "            \"mic\": \"ES7210 MIC1\", \"gain_db\": %.1f, \"samples\": %llu, \"zero_filled_samples\": %llu,\n"
            "            \"clipped_chunks\": %lu, \"measured_rate_hz\": %.3f,\n"
            "            \"clock_dev_samples\": [%lld, %lld]},\n"
            "  \"events\": %lu,\n  \"events_dropped\": %lu,\n  \"duration_s\": %.3f,\n"
            "  \"battery_end\": {\"percent\": %d, \"mv\": %d}\n"
            "}\n",
            FW_NAME, FW_VERSION, __DATE__, __TIME__, mac, g.session_name, g_set.participant, s_session_no,
            g_set.side == 'L' ? "left" : "right", s_sd ? "sd" : "internal_dev", s_fs_type, complete ? "true" : "false",
            stop_reason, board_rtc_valid() ? "true" : "false", s_start_rtc, complete ? stop_rtc : "",
            g.session_name, IMU_HZ, IMU_ODR_HZ, IMU_ACC_RANGE_G, IMU_GYR_RANGE_DPS,
            (unsigned long)st_imu_rows_written, (unsigned long)(st_imu_rows_written ? st_last_n + 1 : 0),
            (unsigned long)g.imu_fail, (unsigned long)g.imu_late, imu_rate,
            g.session_name, AUDIO_HZ, g_set.gain_db, (unsigned long long)(st_audio_bytes / 2),
            (unsigned long long)g.audio_dropped, (unsigned long)g.audio_clip_chunks, audio_rate,
            (long long)(st_dev_min == INT64_MAX ? 0 : st_dev_min), (long long)(st_dev_max == INT64_MIN ? 0 : st_dev_max),
            (unsigned long)st_events, (unsigned long)g.ev_dropped, dur, b.percent, b.mv);
    fclose(f);
}

static bool fw(const void *p, size_t n, FILE *f)
{
    if (n == 0) return true;
    if (fwrite(p, 1, n, f) != n) {
        if (!g.storage_error) ESP_LOGE(TAG, "write failed (errno %d)", errno);
        g.storage_error = true;
        return false;
    }
    return true;
}

static void writer_task(void *arg)
{
    char *lb = heap_caps_malloc(LINEBUF_BYTES, MALLOC_CAP_INTERNAL);
    size_t lb_len = 0;
    int64_t last_sync = esp_timer_get_time(), last_free = last_sync;

    for (;;) {
        bool work = false;
        // 1) audio (byte ring buffer; may return in two pieces around the wrap)
        size_t n = 0;
        void *a = xRingbufferReceiveUpTo(g.audio_rb, &n, pdMS_TO_TICKS(20), AUDIO_IO_BYTES);
        if (a) {
            if (fw(a, n, f_wav)) st_audio_bytes += n;
            vRingbufferReturnItem(g.audio_rb, a);
            work = true;
        }
        // 2) IMU rows -> CSV text
        size_t sz;
        imu_row_t *r;
        while ((r = xRingbufferReceive(g.imu_rb, &sz, 0)) != NULL) {
            if (LINEBUF_BYTES - lb_len < 128) {
                fw(lb, lb_len, f_imu);
                lb_len = 0;
            }
            lb_len += snprintf(lb + lb_len, LINEBUF_BYTES - lb_len, "%lu,%lld,%.4f,%.4f,%.4f,%.3f,%.3f,%.3f\n",
                               (unsigned long)r->n, (long long)r->t_us,
                               r->raw[0] / IMU_ACC_LSB_PER_G, r->raw[1] / IMU_ACC_LSB_PER_G,
                               r->raw[2] / IMU_ACC_LSB_PER_G, r->raw[3] / IMU_GYR_LSB_PER_DPS,
                               r->raw[4] / IMU_GYR_LSB_PER_DPS, r->raw[5] / IMU_GYR_LSB_PER_DPS);
            st_last_n = r->n;
            st_last_imu_t = r->t_us;
            st_imu_rows_written++;
            vRingbufferReturnItem(g.imu_rb, r);
            work = true;
        }
        // 3) events
        event_t ev;
        while (xQueueReceive(g.ev_q, &ev, 0) == pdTRUE) {
            fprintf(f_ev, "%lld,%llu,%s,%s\n", (long long)ev.t_us, (unsigned long long)ev.audio_sample,
                    ev_name(ev.type), ev.detail);
            if (ev.type == EV_ANCHOR) {
                st_anchor_t = ev.t_us;
                st_anchor_samples = ev.audio_sample;
                int64_t dev = (int64_t)ev.audio_sample - ev.t_us * AUDIO_HZ / 1000000;
                if (dev < st_dev_min) st_dev_min = dev;
                if (dev > st_dev_max) st_dev_max = dev;
            }
            st_events++;
            work = true;
        }
        int64_t now = esp_timer_get_time();
        if (now - last_sync >= FSYNC_EVERY_US) {
            fw(lb, lb_len, f_imu);
            lb_len = 0;
            wav_header(f_wav, st_audio_bytes);
            fflush(f_wav); fsync(fileno(f_wav));
            fflush(f_imu); fsync(fileno(f_imu));
            fflush(f_ev);  fsync(fileno(f_ev));
            last_sync = now;
        }
        if (now - last_free >= FREECHECK_EVERY_US) {
            refresh_free();
            last_free = now;
        }
        if (s_stop_req && !work) break;   // everything drained
    }
    fw(lb, lb_len, f_imu);
    free(lb);
    wav_header(f_wav, st_audio_bytes);
    fclose(f_wav);
    fclose(f_imu);
    fclose(f_ev);
    f_wav = f_imu = f_ev = NULL;
    xSemaphoreGive(s_writer_done);
    vTaskDelete(NULL);
}

static void drain_rings(void)
{
    size_t n;
    void *p;
    while ((p = xRingbufferReceiveUpTo(g.audio_rb, &n, 0, AUDIO_RB_BYTES)) != NULL) vRingbufferReturnItem(g.audio_rb, p);
    while ((p = xRingbufferReceive(g.imu_rb, &n, 0)) != NULL) vRingbufferReturnItem(g.imu_rb, p);
    event_t ev;
    while (xQueueReceive(g.ev_q, &ev, 0) == pdTRUE) {}
}

esp_err_t storage_session_start(void)
{
    if (g.recording || s_writer) return ESP_ERR_INVALID_STATE;
    if (!g_bench) {
        if (!s_root) return ESP_ERR_NOT_FOUND;
        refresh_free();
        if (s_free_mb < (s_sd ? MIN_FREE_MB_START : 10)) return ESP_ERR_NO_MEM;
    }

    char pdir[64];
    if (g_bench) {
        strcpy(g.session_name, "BENCH");
        strcpy(g.session_dir, "/dev/null");
        f_imu = fopen("/dev/null", "w");
        f_wav = fopen("/dev/null", "w");
        f_ev = fopen("/dev/null", "w");
        goto files_open;
    }
    snprintf(pdir, sizeof(pdir), "%s/BIWATCH/P%03d", s_root, g_set.participant);
    mkdir(pdir, 0775);
    s_session_no = storage_next_session(g_set.participant);
    for (int tries = 0; tries < 50; tries++, s_session_no++) {
        snprintf(g.session_name, sizeof(g.session_name), "P%03d_S%02d_%c", g_set.participant, s_session_no, g_set.side);
        snprintf(g.session_dir, sizeof(g.session_dir), "%s/%s", pdir, g.session_name);
        if (mkdir(g.session_dir, 0775) == 0) break;
        if (errno != EEXIST) {
            ESP_LOGE(TAG, "mkdir %s failed (errno %d)", g.session_dir, errno);
            storage_sd_lost();
            return ESP_FAIL;
        }
    }
    char p[256];
    snprintf(p, sizeof(p), "%s/%s_imu.csv", g.session_dir, g.session_name);
    f_imu = fopen(p, "w");
    snprintf(p, sizeof(p), "%s/%s_audio.wav", g.session_dir, g.session_name);
    f_wav = fopen(p, "wb");
    snprintf(p, sizeof(p), "%s/%s_events.csv", g.session_dir, g.session_name);
    f_ev = fopen(p, "w");
files_open:
    if (!f_imu || !f_wav || !f_ev) {
        ESP_LOGE(TAG, "cannot create session files in %s", g.session_dir);
        if (f_imu) fclose(f_imu);
        if (f_wav) fclose(f_wav);
        if (f_ev) fclose(f_ev);
        f_imu = f_wav = f_ev = NULL;
        if (!g_bench) storage_sd_lost();
        return ESP_FAIL;
    }
    setvbuf(f_wav, NULL, _IOFBF, 8192);
    setvbuf(f_imu, NULL, _IOFBF, 8192);
    fprintf(f_imu, "n,t_us,ax_g,ay_g,az_g,gx_dps,gy_dps,gz_dps\n");
    fprintf(f_ev, "t_us,audio_sample,event,detail\n");
    wav_header(f_wav, 0);

    drain_rings();
    st_audio_bytes = 0; st_imu_rows_written = 0; st_last_n = 0; st_events = 0;
    st_last_imu_t = 0; st_anchor_t = 0; st_anchor_samples = 0; st_dev_min = INT64_MAX; st_dev_max = INT64_MIN;
    g.imu_rows = g.imu_fail = g.imu_late = 0;
    g.audio_samples = g.audio_dropped = 0;
    g.audio_clip_chunks = 0;
    g.ev_dropped = 0;
    g.storage_error = false;
    g.last_saved[0] = 0;
    board_time_str(s_start_rtc, sizeof(s_start_rtc), "%Y-%m-%dT%H:%M:%S");
    if (!g_bench) write_meta(false, "");

    s_stop_req = false;
    xTaskCreatePinnedToCore(writer_task, "writer", 6144, NULL, 6, &s_writer, 1);
    g.start_us = esp_timer_get_time();
    g.recording = true;
    char d[48];
    snprintf(d, sizeof(d), "%s fw %s", g.session_name, FW_VERSION);
    app_event(EV_START, d);
    ESP_LOGI(TAG, "RECORDING -> %s", g.session_dir);
    return ESP_OK;
}

void storage_session_stop(stop_reason_t why)
{
    if (!g.recording) return;
    g.recording = false;
    app_event(EV_STOP, stop_reason_str(why));
    vTaskDelay(pdMS_TO_TICKS(60));            // let the sensor tasks finish their current item
    s_stop_req = true;
    xSemaphoreTake(s_writer_done, pdMS_TO_TICKS(15000));
    s_writer = NULL;
    if (!g_bench) write_meta(true, stop_reason_str(why));
    if (g.storage_error) storage_sd_lost();   // card pulled or failing: remount when it is back
    else refresh_free();
    double dur = st_last_imu_t / 1e6;
    snprintf(g.last_saved, sizeof(g.last_saved), "Saved %s  %d:%02d  %s", g.session_name, (int)dur / 60,
             (int)dur % 60, (g.audio_dropped || g.imu_fail) ? "(with gaps)" : "OK");
    ESP_LOGI(TAG, "STOPPED (%s): %s, imu rows %lu, audio %.1f s, zero-filled %llu, imu fails %lu",
             stop_reason_str(why), g.session_name, (unsigned long)st_imu_rows_written, st_audio_bytes / 2.0 / AUDIO_HZ,
             (unsigned long long)g.audio_dropped, (unsigned long)g.imu_fail);
    printf("SUMMARY %s dur=%.2fs imu_rows=%lu slots=%lu late=%lu fails=%lu audio_s=%.3f audio_rate=%.2f "
           "audio_dev_samples=[%lld..%lld] zero_filled=%llu events=%lu\n",
           g.session_name, dur, (unsigned long)st_imu_rows_written, (unsigned long)(st_last_n + 1),
           (unsigned long)g.imu_late, (unsigned long)g.imu_fail, st_audio_bytes / 2.0 / AUDIO_HZ,
           st_anchor_t ? st_anchor_samples * 1e6 / (double)st_anchor_t : 0.0,
           (long long)(st_dev_min == INT64_MAX ? 0 : st_dev_min), (long long)(st_dev_max == INT64_MIN ? 0 : st_dev_max),
           (unsigned long long)g.audio_dropped, (unsigned long)st_events);
}
