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
#include "diskio.h"
#include "diskio_sdmmc.h"
#include "diskio_wl.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "driver/sdmmc_host.h"
#include "driver/spi_common.h"
#include "driver/gpio.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"

static const char *TAG = "STORAGE";

// The card slot is wired for both bus modes: native SD mode (1-bit) CMD/CLK/D0/D3 = SPI MOSI/SCK/MISO/CS.
#define PIN_SD_MOSI 1    // SD mode: CMD
#define PIN_SD_SCK  2    // SD mode: CLK
#define PIN_SD_MISO 3    // SD mode: D0
#define PIN_SD_CS   17   // SD mode: D3 (must be high when the card is reset, or it enters SPI mode)

#define FSYNC_EVERY_US   (5 * 1000000LL)
#define FREECHECK_EVERY_US (30 * 1000000LL)
#define LINEBUF_BYTES    (16 * 1024)
#define AUDIO_IO_BYTES   (32 * 1024)

static bool s_sd;
static const char *volatile s_root = NULL;
static volatile sd_state_t s_state = SD_STATE_CHECKING;
static char s_fs_type[8] = "-";
static uint32_t s_mount_khz;
static bool s_spi;                             // mounted card runs in SPI mode (fallback) instead of SD mode
static volatile esp_err_t s_sd_err = ESP_OK;   // last mount result
static volatile esp_err_t s_sdmode_err = ESP_OK;   // last native-SD-mode result (shown next to s_sd_err)
static volatile int s_io_busy;                 // USB console is listing / sending files: no presence check
static SemaphoreHandle_t s_mnt_lock;           // mount / unmount / card check vs session start / stop
static volatile bool s_need_scan;              // card mounted, free space not counted yet
static uint32_t s_scan_ms;
static TaskHandle_t s_watch;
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
esp_err_t storage_sd_err(void) { return s_sd_err; }
esp_err_t storage_sdmode_err(void) { return s_sdmode_err; }
const char *storage_sd_bus(void) { return !s_sd ? "-" : s_spi ? "spi" : "sd1bit"; }
void storage_io_busy(bool busy) { if (busy) s_io_busy++; else if (s_io_busy > 0) s_io_busy--; }
uint32_t storage_scan_ms(void) { return s_scan_ms; }

// ---- SD bus flush --------------------------------------------------------------------
// If the watch restarts in the middle of an SD transfer (crash, watchdog, flashing), the card stays
// in that transfer and ignores the start-up commands: the watch shows NO SD CARD until the card loses
// power. Before mounting, end any such transfer by hand on the (still free) SD pins:
//   stop token 0xFD   -> ends a multi-block write (a half-received block fails its CRC: not written)
//   600 idle bytes    -> lets a single-block read run out
//   CMD12             -> ends a multi-block read
// An idle card ignores all of this. Nothing can be written: a write needs a start token + valid CRC.
static uint8_t bb_byte(uint8_t out)
{
    uint8_t in = 0;
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(PIN_SD_MOSI, (out >> i) & 1);
        gpio_set_level(PIN_SD_SCK, 1);
        in = (uint8_t)((in << 1) | gpio_get_level(PIN_SD_MISO));
        gpio_set_level(PIN_SD_SCK, 0);
    }
    return in;
}

static int bb_wait_idle(int max_ms)   // clock until the card releases MISO (busy = low)
{
    int busy = 0, ff = 0;
    int64_t t0 = esp_timer_get_time();
    while (ff < 16 && esp_timer_get_time() - t0 < max_ms * 1000LL) {
        if (bb_byte(0xFF) == 0xFF) ff++;
        else { ff = 0; busy++; }
    }
    return busy;
}

static int sd_flush_bus(void)
{
    gpio_config_t o = {.pin_bit_mask = (1ULL << PIN_SD_CS) | (1ULL << PIN_SD_SCK) | (1ULL << PIN_SD_MOSI),
                       .mode = GPIO_MODE_OUTPUT};
    gpio_config(&o);
    gpio_config_t in = {.pin_bit_mask = 1ULL << PIN_SD_MISO, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&in);
    gpio_set_level(PIN_SD_SCK, 0);
    gpio_set_level(PIN_SD_MOSI, 1);
    gpio_set_level(PIN_SD_CS, 0);
    int active = 0;
    bb_byte(0xFD);
    for (int n = 0; n < 600; n++)
        if (bb_byte(0xFF) != 0xFF) active++;
    bb_byte(0xFD);
    active += bb_wait_idle(300);
    static const uint8_t cmd12[6] = {0x4C, 0, 0, 0, 0, 0x61};
    for (int n = 0; n < 6; n++) bb_byte(cmd12[n]);
    bb_wait_idle(300);            // (an idle card answers "illegal command" here: not counted)
    gpio_set_level(PIN_SD_CS, 1);
    for (int n = 0; n < 10; n++) bb_byte(0xFF);
    gpio_reset_pin(PIN_SD_CS);
    gpio_reset_pin(PIN_SD_SCK);
    gpio_reset_pin(PIN_SD_MOSI);
    gpio_reset_pin(PIN_SD_MISO);
    return active;
}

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

// Native SD mode, 1 data line: the bus every SD card must support, and the one Waveshare's own
// board support package uses for this slot. (SPI mode is optional for cards: some, often large
// SDXC cards, do not work in it.)
static esp_err_t mount_sdmode_at(int khz)
{
    gpio_config_t d3 = {.pin_bit_mask = 1ULL << PIN_SD_CS, .mode = GPIO_MODE_OUTPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&d3);
    gpio_set_level(PIN_SD_CS, 1);   // D3 high while the card is reset: it stays in SD mode
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = khz;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = PIN_SD_SCK;
    slot.cmd = PIN_SD_MOSI;
    slot.d0 = PIN_SD_MISO;
    slot.d1 = slot.d2 = slot.d3 = GPIO_NUM_NC;
    slot.d4 = slot.d5 = slot.d6 = slot.d7 = GPIO_NUM_NC;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;   // in addition to the board's own pull-ups
    esp_vfs_fat_sdmmc_mount_config_t mc = {.format_if_mount_failed = false, .max_files = 8,   // never format
                                           .allocation_unit_size = 32 * 1024};
    esp_err_t e = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mc, &s_card);
    if (e != ESP_OK) gpio_reset_pin(PIN_SD_CS);
    return e;
}

// Mount the card: native SD mode first (20, then 10 MHz), then SPI mode (20, 10, 4 MHz).
// ESP_FAIL from a mount means the card answered but has no FAT32/exFAT file system: another bus
// or a slower clock will not help then. A card that was used in SPI mode stays in SPI mode until
// it loses power, so it does not answer in SD mode (timeout) and is picked up by the SPI fallback.
static esp_err_t mount_sd(bool quiet)
{
    static const int khz[] = {20000, 10000, 4000};
    static const char *tags[] = {"vfs_fat_sdmmc", "sdmmc_common", "sdmmc_sd", "sdmmc_init", "sdspi_host",
                                 "sdmmc_periph", "sdmmc_req", "sdmmc_cmd", "gpio"};
    enum { NT = sizeof(tags) / sizeof(tags[0]) };
    esp_log_level_t lv[NT];
    for (int i = 0; i < NT; i++) {
        lv[i] = esp_log_level_get(tags[i]);
        if (quiet) esp_log_level_set(tags[i], ESP_LOG_NONE);   // background retry: keep the console clean
        else if (!strcmp(tags[i], "gpio")) esp_log_level_set(tags[i], ESP_LOG_WARN);  // pin set-up lines are noise
    }
    esp_err_t e = ESP_FAIL;
    // 1) native SD mode
    for (int i = 0; i < 2; i++) {
        e = mount_sdmode_at(khz[i]);
        if (quiet && e == ESP_ERR_TIMEOUT && i == 0) {
            // no answer: no card, a card still in SPI mode, or a card being pushed in right now.
            // Ask once more before SPI mode is tried, which would lock a fresh card into SPI mode.
            vTaskDelay(pdMS_TO_TICKS(500));
            e = mount_sdmode_at(khz[0]);
        }
        if (e == ESP_OK) { s_spi = false; s_mount_khz = khz[i]; break; }
        if (e == ESP_FAIL || e == ESP_ERR_TIMEOUT) break;   // no file system / no answer: 10 MHz will not help
    }
    s_sdmode_err = e;
    if (e != ESP_OK && e != ESP_FAIL) {
        // 2) SPI mode
        int stuck = sd_flush_bus();
        // an idle card answers the flush bytes with a few status bytes; a stuck transfer gives hundreds
        if (stuck > 8) ESP_LOGW(TAG, "SD card was still in a transfer (%d bytes) - flushed", stuck);
        static unsigned rot;   // background retries: one SPI attempt each, rotating 20 -> 10 -> 4 MHz
        for (int i = 0; i < 3; i++) {
            int k = quiet ? (int)(rot++ % 3) : i;
            e = mount_sd_at(khz[k]);
            if (e == ESP_OK) { s_spi = true; s_mount_khz = khz[k]; break; }
            if (e == ESP_FAIL || quiet) break;
        }
    }
    for (int i = 0; i < NT; i++) esp_log_level_set(tags[i], lv[i]);
    return e;
}

#if FF_MAX_SS != FF_MIN_SS
#define FS_SS(fs) ((fs)->ssize)
#else
#define FS_SS(fs) FF_MAX_SS
#endif

// FatFs counts free FAT32 clusters one sector at a time (~2 ms per sector over SPI: 15-30 s for an
// 8 GB card). Read the FAT 32 sectors at a time instead (read-only) and give FatFs the result.
static bool fast_fat32_count(FATFS *fs)
{
    const UINT ss = FS_SS(fs), chunk = 32;
    uint8_t *buf = heap_caps_malloc(chunk * ss, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) return false;
    DWORD left = fs->n_fatent, nfree = 0;   // entries 0 and 1 are reserved (never 0), as in f_getfree
    LBA_t sect = fs->fatbase;
    bool ok = true;
    while (left) {
        DWORD ents = left < chunk * ss / 4 ? left : chunk * ss / 4;
        UINT nsec = (ents * 4 + ss - 1) / ss;
        if (disk_read(fs->pdrv, buf, sect, nsec) != RES_OK) { ok = false; break; }
        const uint32_t *p = (const uint32_t *)buf;
        for (DWORD i = 0; i < ents; i++)
            if ((p[i] & 0x0FFFFFFF) == 0) nfree++;
        left -= ents;
        sect += nsec;
    }
    free(buf);
    if (!ok) return false;
    fs->free_clst = nfree;
    fs->fsi_flag |= 1;   // FatFs also writes the corrected count to the card's FSINFO at its next sync
    ESP_LOGI(TAG, "FAT32: %lu clusters of %u KB, FAT %lu KB read", (unsigned long)(fs->n_fatent - 2),
             (unsigned)(fs->csize * ss / 1024), (unsigned long)(fs->n_fatent * 4 / 1024));
    return true;
}

// The first f_getfree after mounting counts the free space (FF_FS_NOFSINFO=1 in components/fatfs; the
// FSINFO hint can be stale). Runs in sd_watch_task while the screen says "Checking SD card...".
static bool count_free_and_type(void)
{
    FATFS *fs = NULL;
    DWORD fre = 0;
    char drv[3] = {(char)('0' + ff_diskio_get_pdrv_card(s_card)), ':', 0};
    strcpy(s_fs_type, "?");
    int64_t t0 = esp_timer_get_time();
    FF_DIR d;
    if (f_opendir(&d, drv) == FR_OK) {        // gets the volume without counting
        fs = d.obj.fs;
        f_closedir(&d);
        if (fs && fs->fs_type == FS_FAT32 && !fast_fat32_count(fs))
            ESP_LOGW(TAG, "fast FAT32 count failed - using the slow one");
    }
    fs = NULL;
    FRESULT r = f_getfree(drv, &fre, &fs);
    s_scan_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (r != FR_OK || !fs) {
        ESP_LOGE(TAG, "SD free-space count failed (FatFs error %d)", r);
        return false;
    }
    const char *t = fs->fs_type == FS_EXFAT ? "exFAT" : fs->fs_type == FS_FAT32 ? "FAT32"
                  : fs->fs_type == FS_FAT16 ? "FAT16" : "FAT12";
    strcpy(s_fs_type, t);
    return true;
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
    char spd[96] = "";
    if (sd && s_card)
        snprintf(spd, sizeof(spd), ", %s %lu kHz, card %s %s %llu MB, free space counted in %lu ms",
                 s_spi ? "SPI mode" : "SD mode 1-bit", (unsigned long)s_mount_khz, s_card->cid.name, (s_card->ocr & SD_OCR_SDHC_CAP) ? "SDHC/XC" : "SDSC",
                 (unsigned long long)s_card->csd.capacity * s_card->csd.sector_size >> 20, (unsigned long)s_scan_ms);
    ESP_LOGI(TAG, "%s mounted at %s (%s%s): %lu MB free of %lu MB", sd ? "SD card" : "Internal DEV storage", root,
             s_fs_type, spd, (unsigned long)s_free_mb, (unsigned long)s_total_mb);
}

static void sd_unmount(void)
{
    s_root = NULL;
    esp_vfs_fat_sdcard_unmount("/sdcard", s_card);   // also de-initialises the SD or SPI host
    if (s_spi) spi_bus_free(SPI3_HOST);
    else gpio_reset_pin(PIN_SD_CS);
    s_card = NULL;
    s_sd = false;
    s_need_scan = false;
    s_free_mb = s_total_mb = 0;
}

static bool try_sd(bool quiet)
{
    esp_err_t e = mount_sd(quiet);
    s_sd_err = e;
    if (e == ESP_OK) {
        if (!quiet) sdmmc_card_print_info(stdout, s_card);
        s_sd = true;                 // mounted; ready once sd_watch_task has counted the free space
        s_state = SD_STATE_CHECKING;
        s_need_scan = true;
        if (s_watch) xTaskNotifyGive(s_watch);
        return true;
    }
    s_state = (e == ESP_FAIL) ? SD_STATE_UNREADABLE : SD_STATE_NONE;
    return false;
}

static void finish_sd_mount(void)
{
    if (!count_free_and_type()) {     // card failed during the count: drop it, retry later
        sd_unmount();
        s_sd_err = ESP_ERR_INVALID_RESPONSE;
        s_state = SD_STATE_NONE;
        return;
    }
    s_need_scan = false;
    on_mounted("/sdcard", true, SD_STATE_OK);
}

// Card was removed or failed: forget it; the background task mounts it again when it is back.
void storage_sd_lost(void)
{
    if (!s_sd || !s_root || g.recording) return;
    sd_unmount();
    s_state = SD_STATE_NONE;
    ESP_LOGW(TAG, "SD card lost -> unmounted, waiting for a card");
}

// Is the mounted card still there? CMD13 (status) needs no file system access; both SD drivers
// serialise single commands, so it cannot cut into a transfer of another task.
static bool sd_card_answers(void)
{
    for (int i = 0; i < 3; i++) {
        if (sdmmc_get_status(s_card) == ESP_OK) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

static void sd_watch_task(void *arg)
{
    for (;;) {
        if (s_need_scan && !g.recording) {
            xSemaphoreTake(s_mnt_lock, portMAX_DELAY);
            if (s_need_scan && !g.recording) finish_sd_mount();
            xSemaphoreGive(s_mnt_lock);
            continue;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));
        if (g.recording) continue;
        if (!s_sd && !s_root) {
            xSemaphoreTake(s_mnt_lock, portMAX_DELAY);
            int64_t t0 = esp_timer_get_time();
            bool ok = !g.recording && !s_sd && !s_root && try_sd(true);
            xSemaphoreGive(s_mnt_lock);
            ESP_LOGD(TAG, "SD retry %s (%lld ms)", ok ? "OK" : "no card", (esp_timer_get_time() - t0) / 1000);
        } else if (s_sd && s_root && !s_io_busy && xSemaphoreTake(s_mnt_lock, 0) == pdTRUE) {
            // card pulled out (or swapped) while idle: drop it, so the screen says so and the next
            // card is mounted fresh instead of being written with the old card's file system state
            if (s_sd && s_root && !g.recording && !s_io_busy && !sd_card_answers()) {
                ESP_LOGW(TAG, "SD card does not answer any more (removed?)");
                storage_sd_lost();
            }
            xSemaphoreGive(s_mnt_lock);
        }
    }
}

esp_err_t storage_init(void)
{
    s_writer_done = xSemaphoreCreateBinary();
    s_mnt_lock = xSemaphoreCreateMutex();
    int64_t t0 = esp_timer_get_time();
    if (!try_sd(false)) {
        vTaskDelay(pdMS_TO_TICKS(300));   // some cards need a moment after power-up
        try_sd(false);
    }
    if (!s_sd)
        ESP_LOGW(TAG, "%s (SD mode: %s, SPI mode: %s, %lld ms) - recording disabled until a card is inserted",
                 s_state == SD_STATE_UNREADABLE ? "SD card found but it has no FAT32/exFAT file system" : "No SD card",
                 esp_err_to_name(s_sdmode_err), esp_err_to_name(s_sd_err), (esp_timer_get_time() - t0) / 1000);
    xTaskCreatePinnedToCore(sd_watch_task, "sdwatch", 4096, NULL, 1, &s_watch, 1);
    return s_sd ? ESP_OK : ESP_ERR_NOT_FOUND;
}

// Developer use only (USB console "devstore"): record to the 27 MB internal flash partition.
esp_err_t storage_use_internal(void)
{
    if (s_root || s_sd || g.recording) return ESP_ERR_INVALID_STATE;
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

static batt_t st_bat_start;   // battery when the session started (meta.json)

// "SD64G 60906 MB": card product name (from its CID) and size, for meta.json
static void card_str(char *b, size_t n)
{
    if (!s_sd || !s_card) { snprintf(b, n, "-"); return; }
    char nm[sizeof(s_card->cid.name) + 1];
    strlcpy(nm, s_card->cid.name, sizeof(nm));
    for (char *c = nm; *c; c++) if (!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z'))) *c = '_';
    snprintf(b, n, "%s %llu MB", nm, (unsigned long long)s_card->csd.capacity * s_card->csd.sector_size >> 20);
}

static void write_meta(bool complete, const char *stop_reason)
{
    char path[256], mac[16], stop_rtc[32];
    snprintf(path, sizeof(path), "%s/%s_meta.json", g.session_dir, g.session_name);
    FILE *f = g_bench ? stdout : fopen(path, "w");   // bench: show it on the USB console instead
    if (!f) return;
    board_mac_str(mac, sizeof(mac));
    board_time_str(stop_rtc, sizeof(stop_rtc), "%Y-%m-%dT%H:%M:%S");
    double dur = st_last_imu_t / 1e6;
    double audio_rate = st_anchor_t > 0 ? st_anchor_samples * 1e6 / (double)st_anchor_t : 0;
    double imu_rate = st_last_imu_t > 0 ? (st_imu_rows_written - 1) * 1e6 / (double)st_last_imu_t : 0;
    batt_t b = {0};
    board_battery(&b);
    char card[48];
    card_str(card, sizeof(card));
    fprintf(f,
            "{\n"
            "  \"firmware\": \"%s %s\",\n  \"build\": \"%s %s\",\n  \"device_mac\": \"%s\",\n"
            "  \"session\": \"%s\",\n  \"participant\": \"P%03d\",\n  \"session_no\": %d,\n  \"wrist\": \"%s\",\n"
            "  \"storage\": \"%s\",\n  \"filesystem\": \"%s\",\n  \"sd_bus\": \"%s\",\n  \"sd_card\": \"%s\",\n  \"complete\": %s,\n  \"stop_reason\": \"%s\",\n"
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
            "  \"battery_start\": {\"percent\": %d, \"mv\": %d, \"usb\": %s},\n"
            "  \"battery_end\": {\"percent\": %d, \"mv\": %d, \"usb\": %s}\n"
            "}\n",
            FW_NAME, FW_VERSION, __DATE__, __TIME__, mac, g.session_name, g_set.participant, s_session_no,
            g_set.side == 'L' ? "left" : "right", s_sd ? "sd" : "internal_dev", s_fs_type, storage_sd_bus(), card, complete ? "true" : "false",
            stop_reason, board_rtc_valid() ? "true" : "false", s_start_rtc, complete ? stop_rtc : "",
            g.session_name, IMU_HZ, IMU_ODR_HZ, IMU_ACC_RANGE_G, IMU_GYR_RANGE_DPS,
            (unsigned long)st_imu_rows_written, (unsigned long)(st_imu_rows_written ? st_last_n + 1 : 0),
            (unsigned long)g.imu_fail, (unsigned long)g.imu_late, imu_rate,
            g.session_name, AUDIO_HZ, g_set.gain_db, (unsigned long long)(st_audio_bytes / 2),
            (unsigned long long)g.audio_dropped, (unsigned long)g.audio_clip_chunks, audio_rate,
            (long long)(st_dev_min == INT64_MAX ? 0 : st_dev_min), (long long)(st_dev_max == INT64_MIN ? 0 : st_dev_max),
            (unsigned long)st_events, (unsigned long)g.ev_dropped, dur,
            st_bat_start.percent, st_bat_start.mv, st_bat_start.usb ? "true" : "false",
            b.percent, b.mv, b.usb ? "true" : "false");
    if (f == stdout) fflush(f);
    else fclose(f);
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

static esp_err_t session_start_locked(void)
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
    st_bat_start = (batt_t){0};
    board_battery(&st_bat_start);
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

static void session_stop_locked(stop_reason_t why)
{
    if (!g.recording) return;
    g.recording = false;
    app_event(EV_STOP, stop_reason_str(why));
    vTaskDelay(pdMS_TO_TICKS(60));            // let the sensor tasks finish their current item
    s_stop_req = true;
    xSemaphoreTake(s_writer_done, pdMS_TO_TICKS(15000));
    s_writer = NULL;
    write_meta(true, stop_reason_str(why));   // bench: printed to the console
    if (g.storage_error) storage_sd_lost();   // card pulled or failing: remount when it is back
    else refresh_free();
    double dur = st_last_imu_t / 1e6;
    const char *why_txt = why == STOP_LOW_BATTERY ? "battery low" : why == STOP_STORAGE_FULL ? "SD card full"
                        : why == STOP_STORAGE_ERROR ? "SD card error" : NULL;
    if (why_txt)
        snprintf(g.last_saved, sizeof(g.last_saved), "Saved %s  %d:%02d  STOPPED: %s", g.session_name,
                 (int)dur / 60, (int)dur % 60, why_txt);
    else
        snprintf(g.last_saved, sizeof(g.last_saved), "Saved %s  %d:%02d  %s", g.session_name, (int)dur / 60,
                 (int)dur % 60, (g.audio_dropped || g.imu_fail) ? "(with gaps)" : "OK");
    // A stop the user did not ask for gets a pop-up, so it is not mistaken for START "not working".
    if (why == STOP_LOW_BATTERY)
        app_notice("RECORDING STOPPED\n\nThe battery is low.\nThe files are saved.\n\nCharge the watch.");
    else if (why == STOP_STORAGE_FULL)
        app_notice("RECORDING STOPPED\n\nThe SD card is full.\nThe files are saved.\n\nCopy BIWATCH off.");
    else if (why == STOP_STORAGE_ERROR)
        app_notice("RECORDING STOPPED\n\nSD card error\n(card removed?).\n\nCheck the card, then\npress START again.");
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

// START / STOP hold the mount lock, so the background card check never unmounts the card while a
// session is being opened or closed (STOP clears g.recording before it writes meta.json).
esp_err_t storage_session_start(void)
{
    xSemaphoreTake(s_mnt_lock, portMAX_DELAY);
    esp_err_t e = session_start_locked();
    xSemaphoreGive(s_mnt_lock);
    return e;
}

void storage_session_stop(stop_reason_t why)
{
    xSemaphoreTake(s_mnt_lock, portMAX_DELAY);
    session_stop_locked(why);
    xSemaphoreGive(s_mnt_lock);
}
