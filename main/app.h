// AudioIMU_Logger -- shared state and interfaces.
//
// One watch = one wrist. Each watch records on its own, to its own SD card:
//   * IMU   : QMI8658, 6 axes, read every 10 ms (100 Hz) on the watch clock
//   * Audio : ES7210 mic, 16 kHz, 16-bit, mono WAV, same watch clock
// Left and right watches are aligned offline (claps + "sync now" at start and end).
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/queue.h"
#include "esp_err.h"

#define FW_NAME     "AudioIMU_Logger"
#define FW_VERSION  "1.1.3"

// ---- stream parameters -------------------------------------------------------------
#define IMU_HZ              100
#define IMU_PERIOD_MS       10
#define IMU_ACC_RANGE_G     8       // CAPTURE-24 uses +-8 g
#define IMU_GYR_RANGE_DPS   1024
#define IMU_ACC_LSB_PER_G   4096.0f // +-8 g
#define IMU_GYR_LSB_PER_DPS 32.0f   // +-1024 dps
#define IMU_ODR_HZ          224.2f  // sensor output rate; we read the newest sample every 10 ms

#define AUDIO_HZ            16000
#define AUDIO_CHUNK_FRAMES  320     // 20 ms
#define AUDIO_DEFAULT_GAIN  36.0f   // dB (ES7210 PGA; speech at ~1 m peaks near -10 dBFS)

#define AUDIO_RB_BYTES      (2 * 1024 * 1024)   // ~65 s of audio in PSRAM
#define IMU_RB_BYTES        (256 * 1024)        // ~60 s of IMU rows in PSRAM
#define ANCHOR_EVERY_CHUNKS 50                  // audio/clock anchor every 1 s

#define MIN_FREE_MB_START   100
#define MIN_FREE_MB_STOP    20
#define LOW_BATT_STOP_MV    3400    // stop cleanly before the battery dies (2 readings in a row)
#define LOW_BATT_START_MV   3450    // refuse START below this (on battery, not USB)
#define BATT_WARN_MV        3600    // home screen: "charge soon" below this

// ---- data records ------------------------------------------------------------------
typedef struct {
    uint32_t n;          // 100 Hz slot index since start (gaps = missed reads)
    int64_t  t_us;       // watch clock, microseconds since session start
    int16_t  raw[6];     // ax ay az gx gy gz, raw sensor counts
} imu_row_t;

typedef enum {
    EV_START = 0, EV_STOP, EV_MARK, EV_ANCHOR, EV_AUDIO_DROP, EV_IMU_FAIL, EV_NOTE,
} ev_type_t;

typedef struct {
    int64_t  t_us;           // since session start
    uint64_t audio_sample;   // audio samples written to the WAV at that moment
    uint8_t  type;
    char     detail[48];
} event_t;

typedef enum { CMD_START = 1, CMD_STOP, CMD_MARK, CMD_NEW_PARTICIPANT } cmd_t;

typedef enum {
    STOP_BUTTON = 0, STOP_CONSOLE, STOP_LOW_BATTERY, STOP_STORAGE_FULL, STOP_STORAGE_ERROR,
} stop_reason_t;

// ---- global state ------------------------------------------------------------------
typedef struct {
    volatile bool recording;
    int64_t       start_us;          // esp_timer value at session start

    RingbufHandle_t audio_rb;
    RingbufHandle_t imu_rb;
    QueueHandle_t   ev_q;
    QueueHandle_t   cmd_q;

    // live counters (reset at session start)
    volatile uint32_t imu_rows, imu_fail, imu_late;
    volatile uint64_t audio_samples;      // samples handed to the writer (incl. zero-fill)
    volatile uint64_t audio_dropped;      // samples replaced by zeros
    volatile uint32_t audio_clip_chunks;  // chunks that hit full scale
    volatile uint32_t ev_dropped;

    // live values (always updated, recording or not)
    volatile float    imu_hz;             // measured read rate
    volatile float    acc_g[3];
    volatile float    audio_peak;         // 0..1, decays
    volatile bool     imu_ok, audio_ok;

    volatile bool     storage_error;
    char              session_name[32];   // e.g. P003_S02_L
    char              session_dir[128];
    char              last_saved[96];     // shown on screen after a stop
    char              notice[160];        // pop-up for the screen (START refused, recording stopped)
    volatile bool     notice_pending;
} app_t;

extern app_t g;

// ---- settings (NVS) ----------------------------------------------------------------
typedef struct {
    char  side;         // 'L', 'R' or '?' (not set)
    int   participant;  // 1..999
    float gain_db;
    bool  always_on;    // screen: true = never dim, false = auto-dim when untouched
} settings_t;
extern settings_t g_set;
void settings_load(void);
void settings_save(void);

// ---- board (I2C bus, PMU, RTC) -----------------------------------------------------
typedef struct { int percent; int mv; bool charging; bool usb; } batt_t;
esp_err_t board_init(void);               // I2C bus + PMU + RTC
esp_err_t board_battery(batt_t *out);
bool      board_battery_low(int limit_mv, batt_t *out); // on battery (not USB) and below limit_mv
void      board_battery_simulate(int mv);   // test only (console "simbatt"): 0 = real readings
bool      board_rtc_get(struct tm *t);    // false if not readable
bool      board_rtc_valid(void);          // year >= 2025
esp_err_t board_rtc_set(const struct tm *t);
void      board_time_str(char *buf, size_t n, const char *fmt); // RTC formatted
void      board_mac_str(char *buf, size_t n);

// ---- sensors -----------------------------------------------------------------------
esp_err_t imu_init(void);
void      imu_start_task(void);
esp_err_t audio_init(float gain_db);
void      audio_start_task(void);
esp_err_t audio_set_gain(float gain_db);

// ---- storage -----------------------------------------------------------------------
typedef enum {
    SD_STATE_CHECKING = 0,   // boot not tried yet, or card mounted and its free space is being counted
    SD_STATE_OK,             // card mounted at /sdcard and ready
    SD_STATE_NONE,           // no card answered (not inserted / not seated)
    SD_STATE_UNREADABLE,     // card answered but has no FAT32/exFAT file system
    SD_STATE_DEV,            // developer internal-flash storage (USB console "devstore")
} sd_state_t;

esp_err_t   storage_init(void);           // mounts the SD card; retries in the background
sd_state_t  storage_state(void);
const char *storage_fs_type(void);        // "FAT32", "exFAT", ...
esp_err_t   storage_sd_err(void);         // last SD mount result (shown in SETTINGS when there is no card)
esp_err_t   storage_sdmode_err(void);     // last native-SD-mode result (SPI mode is the fallback)
const char *storage_sd_bus(void);        // "sd1bit", "spi" or "-" (no card)
void        storage_io_busy(bool busy);   // console file listing / transfer in progress: no card check
uint32_t    storage_scan_ms(void);        // time the last free-space count took
void        storage_sd_lost(void);        // unmount after a failure; background task remounts
esp_err_t   storage_use_internal(void);   // dev only
esp_err_t   storage_dev_format_exfat(void); // dev only (tests the exFAT code path)
bool        storage_is_sd(void);
const char *storage_root(void);           // "/sdcard", "/data" (dev) or NULL = nothing usable"
bool        storage_free_mb(uint32_t *free_mb, uint32_t *total_mb);
void        storage_refresh_free(void);
int         storage_next_session(int participant);
esp_err_t   storage_session_start(void);  // creates folder + files, starts writer
void        storage_session_stop(stop_reason_t why);

// ---- events / commands -------------------------------------------------------------
void app_event(ev_type_t type, const char *detail);
void app_command(cmd_t c);
const char *stop_reason_str(stop_reason_t r);
void app_notice(const char *msg);         // show a pop-up on the screen (any task)

// ---- UI / console ------------------------------------------------------------------
esp_err_t ui_init(void);
void      ui_update(void);               // call from the control loop (takes the LVGL lock)
void      ui_flash_mark(void);
void      console_start(void);
extern volatile bool g_console_quiet;     // true while a file is being sent over USB
