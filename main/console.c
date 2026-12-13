// USB serial console (the watch's USB-C port, 115200 any baud).
//
// Used for bench testing and for pulling files out of the internal TEST storage.
//   help | status | start | stop | mark [text]
//   side L|R | pid N | gain DB | time YYYY-MM-DD HH:MM:SS
//   ls [path] | get <path> | rm <path> (test storage only) | wipe_test | reboot
//   bench (record to /dev/null) | simbatt <mV>|off (test the low-battery handling)
// `get` sends "#BEGIN <size>", base64 lines, then "#END <crc32-hex>".
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "app.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "esp_rom_crc.h"
#include "mbedtls/base64.h"
#include "freertos/task.h"

volatile bool g_console_quiet = false;

static void list_dir(const char *path, int depth)
{
    DIR *d = opendir(path);
    if (!d) {
        printf("  (cannot open %s)\n", path);
        return;
    }
    struct dirent *de;
    char p[256];
    while ((de = readdir(d)) != NULL) {
        if (strlen(path) + strlen(de->d_name) + 2 > sizeof(p)) continue;
        strcpy(p, path);
        strcat(p, "/");
        strcat(p, de->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            printf("D %s\n", p);
            if (depth < 4) list_dir(p, depth + 1);
        } else {
            printf("F %s %ld\n", p, (long)st.st_size);
        }
    }
    closedir(d);
}

static void send_file(const char *path, long offset)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("#ERR cannot open %s\n", path);
        return;
    }
    struct stat st;
    stat(path, &st);
    g_console_quiet = true;
    esp_log_level_set("*", ESP_LOG_NONE);
    vTaskDelay(pdMS_TO_TICKS(50));
    static uint8_t raw[768];
    static unsigned char enc[1100];
    // whole-file CRC first, so the host can verify after resuming from an offset
    uint32_t crc = 0;
    size_t n;
    while ((n = fread(raw, 1, sizeof(raw), f)) > 0) crc = esp_rom_crc32_le(crc, raw, n);
    printf("#BEGIN %ld %08lx\n", (long)st.st_size, (unsigned long)crc);
    fseek(f, offset, SEEK_SET);
    long off = offset;
    while ((n = fread(raw, 1, sizeof(raw), f)) > 0) {
        size_t olen = 0;
        mbedtls_base64_encode(enc, sizeof(enc), &olen, raw, n);
        enc[olen] = 0;
        printf("@%ld %s\n", off, enc);   // every line carries its byte offset
        off += n;
    }
    fclose(f);
    printf("#END\n");
    fflush(stdout);
    esp_log_level_set("*", ESP_LOG_INFO);
    g_console_quiet = false;
}

static void print_status(void)
{
    uint32_t fr = 0, tot = 0;
    storage_free_mb(&fr, &tot);
    batt_t b = {0};
    board_battery(&b);
    char t[32], mac[16];
    board_time_str(t, sizeof(t), "%Y-%m-%d %H:%M:%S");
    board_mac_str(mac, sizeof(mac));
    printf("STATUS fw=%s side=%c pid=P%03d gain=%.1f storage=%s fs=%s free_mb=%lu total_mb=%lu sd_bus=%s sd_err=0x%x sdmode_err=0x%x scan_ms=%lu "
           "rtc=%s mac=%s bat=%d%% %dmV usb=%d "
           "imu_ok=%d imu_hz=%.2f acc=[%.3f %.3f %.3f] audio_ok=%d mic_peak=%.3f recording=%d session=%s "
           "imu_rows=%lu imu_fail=%lu imu_late=%lu audio_s=%.2f audio_zero=%llu clip=%lu\n",
           FW_VERSION, g_set.side, g_set.participant, g_set.gain_db, storage_state() == SD_STATE_OK ? "sd" : storage_state() == SD_STATE_DEV ? "internal_dev"
           : storage_state() == SD_STATE_UNREADABLE ? "sd_unreadable" : storage_state() == SD_STATE_NONE ? "no_sd" : "checking",
           storage_fs_type(), (unsigned long)fr, (unsigned long)tot, storage_sd_bus(), (unsigned)storage_sd_err(), (unsigned)storage_sdmode_err(),
           (unsigned long)storage_scan_ms(), t, mac, b.percent, b.mv, b.usb, g.imu_ok, g.imu_hz, g.acc_g[0], g.acc_g[1], g.acc_g[2],
           g.audio_ok, g.audio_peak, g.recording, g.recording ? g.session_name : "-", (unsigned long)g.imu_rows,
           (unsigned long)g.imu_fail, (unsigned long)g.imu_late, g.audio_samples / (double)AUDIO_HZ,
           (unsigned long long)g.audio_dropped, (unsigned long)g.audio_clip_chunks);
}

static bool path_in_test_storage(const char *p)
{
    return storage_state() == SD_STATE_DEV && strncmp(p, "/data/", 6) == 0 && !strstr(p, "..");
}

static void handle(char *line)
{
    char *cmd = strtok(line, " \t\r\n");
    char *arg = strtok(NULL, "\r\n");
    if (!cmd) return;
    if (!strcmp(cmd, "help")) {
        printf("commands: status start stop mark [text] side L|R pid N gain DB time YYYY-MM-DD HH:MM:SS "
               "ls [path] get <path> reboot | dev: bench simbatt <mV>|off devstore devexfat rm <path> wipe_test\n");
    } else if (!strcmp(cmd, "status")) {
        print_status();
    } else if (!strcmp(cmd, "start")) {
        app_command(CMD_START);
        printf("OK start requested\n");
    } else if (!strcmp(cmd, "stop")) {
        app_command(CMD_STOP);
        printf("OK stop requested\n");
    } else if (!strcmp(cmd, "mark")) {
        app_event(EV_MARK, arg ? arg : "console");
        printf("OK mark\n");
    } else if (!strcmp(cmd, "side") && arg && (arg[0] == 'L' || arg[0] == 'R' || arg[0] == 'l' || arg[0] == 'r')) {
        if (g.recording) { printf("ERR recording\n"); return; }
        g_set.side = (arg[0] == 'l' || arg[0] == 'L') ? 'L' : 'R';
        settings_save();
        printf("OK side=%c\n", g_set.side);
    } else if (!strcmp(cmd, "pid") && arg) {
        int v = atoi(arg);
        if (g.recording || v < 1 || v > 999) { printf("ERR\n"); return; }
        g_set.participant = v;
        settings_save();
        printf("OK pid=P%03d\n", v);
    } else if (!strcmp(cmd, "gain") && arg) {
        float v = atof(arg);
        if (g.recording || v < 0 || v > 37.5f) { printf("ERR\n"); return; }
        g_set.gain_db = v;
        settings_save();
        audio_set_gain(v);
        printf("OK gain=%.1f\n", v);
    } else if (!strcmp(cmd, "time") && arg) {
        struct tm t = {0};
        if (sscanf(arg, "%d-%d-%d %d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) == 6) {
            t.tm_year -= 1900;
            t.tm_mon -= 1;
            mktime(&t);   // fills tm_wday
            printf(board_rtc_set(&t) == ESP_OK ? "OK time set\n" : "ERR rtc\n");
        } else {
            printf("ERR format: time 2026-12-10 19:30:00\n");
        }
    } else if (!strcmp(cmd, "ls")) {
        char p[128];
        snprintf(p, sizeof(p), "%s", arg ? arg : (storage_root() ? storage_root() : "/"));
        printf("#LS %s\n", p);
        storage_io_busy(true);
        list_dir(p, 0);
        storage_io_busy(false);
        printf("#LSEND\n");
    } else if (!strcmp(cmd, "get") && arg) {
        char *sp = strrchr(arg, ' ');
        long off = 0;
        if (sp && sp[1] >= '0' && sp[1] <= '9') { off = atol(sp + 1); *sp = 0; }
        storage_io_busy(true);
        send_file(arg, off);
        storage_io_busy(false);
    } else if (!strcmp(cmd, "bench")) {
        extern bool g_bench;
        if (g.recording) { printf("ERR recording\n"); return; }
        g_bench = !g_bench;
        printf("OK bench=%d (%s)\n", g_bench, g_bench ? "next START records to /dev/null" : "START records to the card again");
    } else if (!strcmp(cmd, "simbatt") && arg) {
        int mv = !strcmp(arg, "off") ? 0 : atoi(arg);
        if (mv < 0 || mv > 4500) { printf("ERR simbatt <mV>|off\n"); return; }
        board_battery_simulate(mv);
        if (mv) printf("OK simbatt: battery reads %d mV, not on USB (until reboot or simbatt off)\n", mv);
        else printf("OK simbatt off: real battery readings\n");
    } else if (!strcmp(cmd, "rm") && arg) {
        if (!path_in_test_storage(arg)) { printf("ERR rm only allowed in internal test storage\n"); return; }
        printf(unlink(arg) == 0 || rmdir(arg) == 0 ? "OK removed\n" : "ERR\n");
    } else if (!strcmp(cmd, "devstore")) {
        esp_err_t e = storage_use_internal();
        printf(e == ESP_OK ? "OK internal DEV storage mounted at /data (%s) - not for real data\n" : "ERR %s\n",
               e == ESP_OK ? storage_fs_type() : esp_err_to_name(e));
    } else if (!strcmp(cmd, "devexfat")) {
        esp_err_t e = storage_dev_format_exfat();
        printf(e == ESP_OK ? "OK DEV storage re-formatted as %s\n" : "ERR %s\n",
               e == ESP_OK ? storage_fs_type() : esp_err_to_name(e));
    } else if (!strcmp(cmd, "wipe_test")) {
        if (storage_state() != SD_STATE_DEV || g.recording) { printf("ERR only with devstore, not recording\n"); return; }
        esp_err_t e = esp_vfs_fat_spiflash_format_rw_wl("/data", "storage");
        mkdir("/data/BIWATCH", 0775);
        storage_refresh_free();
        printf(e == ESP_OK ? "OK test storage wiped\n" : "ERR wipe\n");
    } else if (!strcmp(cmd, "reboot")) {
        if (g.recording) { printf("ERR recording\n"); return; }
        esp_restart();
    } else {
        printf("ERR unknown command (help)\n");
    }
}

static void console_task(void *arg)
{
    char line[200];
    for (;;) {
        if (fgets(line, sizeof(line), stdin)) handle(line);
        else vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void console_start(void)
{
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 1024;
    cfg.tx_buffer_size = 8192;
    if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, NULL, _IONBF, 0);
    xTaskCreatePinnedToCore(console_task, "console", 6144, NULL, 2, NULL, 1);
}
