# AudioIMU_Logger

Standalone wrist audio + IMU logger for wearable activity-recognition data collection.
Board: Waveshare ESP32-S3-Touch-AMOLED-2.06 (32 MB flash, 8 MB octal PSRAM).
Each watch records **IMU at 100 Hz** (QMI8658, ±8 g, ±1024 dps, 30 Hz LPF) and **audio at 16 kHz mono**
(ES7210) to its own microSD card. Left and right watches are aligned offline (claps + audio cross-correlation).
Labels come from speech via Whisper. There is no BLE and no phone app.

How the firmware works, function by function, and how to use the watch: [`docs/FIRMWARE_GUIDE.md`](docs/FIRMWARE_GUIDE.md).
The step-by-step experimenter procedure is shared separately with the data-collection team.

## Flash a watch: no install needed (Chrome or Edge on a laptop)
1. Open [`release/AudioIMU_Logger_v1.0.0_merged_0x0.bin`](release/AudioIMU_Logger_v1.0.0_merged_0x0.bin) above and click the **download** button (↓, "Download raw file") at the top right of the file view.
2. Open **https://espressif.github.io/esptool-js/** in **Chrome or Edge**. Type it exactly, with `esptool-js` and the final `/`. Firefox can't use USB.
3. Plug the watch into the laptop with a USB-C data cable. Set **Baudrate** to `921600` and click **Connect**. Pick the port named **USB JTAG/serial debug unit**.
   - If nothing connects: unplug, **hold the BOOT side button while plugging the cable in**, then click Connect again.
4. Under *Program*, set **Flash Address** to `0x0`. Choose the downloaded `.bin` and click **Program**. Wait about 30 s until it finishes.
5. Unplug the watch, hold power **10 s** to switch it off, then press power to switch it on. The home screen shows **AudioIMU_Logger 1.0.0**.
6. Tap **SETTINGS** and choose **LEFT** or **RIGHT** for this watch. With an SD card inserted, the top line shows **SD xx GB free**.

The old firmware on the watch is replaced. Files on the SD card are not touched.

## Build / flash (PlatformIO, ESP-IDF 5.4.0)
```
pio run -t upload --upload-port COM7
```
- The project lives in `C:\dev` because ESP-IDF breaks on paths with spaces (`core_dir = C:/dev/.platformio`).
- The first build needed `idf-component-manager` 2.x in `C:\dev\.platformio\penv\.espidf-5.4.0`
  (1.5.3 cannot parse the esp_lvgl_port manifests): `python -m pip install "idf-component-manager>=2,<3"`.

**Flashing other watches without PlatformIO:**
```
python -m esptool --chip esp32s3 -p COMx -b 921600 write_flash 0x0 release/AudioIMU_Logger_v1.0.0_merged_0x0.bin
```
You can also use https://espressif.github.io/esptool-js/ with the merged bin at address 0x0.
After flashing, set the wrist in SETTINGS.

## Files on the card
`BIWATCH/P###/P###_S##_<L|R>/` contains the following (the folder name is the prefix of each file):
- `_imu.csv`: `n,t_us,ax_g,ay_g,az_g,gx_dps,gy_dps,gz_dps`. `n` is the 100 Hz slot, so a gap in `n` means a missed read. `t_us` is the watch clock.
- `_audio.wav`: 16 kHz, 16-bit, mono. Lost DMA buffers are zero-filled, so the timeline never shifts.
- `_events.csv`: `t_us,audio_sample,event,detail`. Events are start / stop / mark / audio_drop / imu_fail, plus an `anchor` every 1 s that maps audio sample to watch time.
- `_meta.json`: firmware, MAC, participant, wrist, counts, measured IMU and audio rates, clock deviation, stop reason, and `complete`.

## Tools (`tools/`, run with the `imu_dl` conda env; the serial tools work with PlatformIO's python)
| Script | What it does |
|---|---|
| `watch_cli.py COMx status / time-sync / cmd "<console cmd>" / ls / pull OUT` | Talks to a watch over USB without resetting it. `pull` downloads TEST-mode files and checks the CRC. |
| `check_session.py <session> [--plot p.png]` | One watch: IMU rate, coverage and jitter; audio length, clock and clipping; clap matching. |
| `match_events.py <session> t0 t1 ...` | Within one watch: event-by-event timing of IMU spikes vs audio clicks. |
| `sync_pair.py <L> <R> --out DIR [--plot]` | Aligns L and R (offset + drift). Writes a merged 100 Hz CSV, aligned 16 kHz and 1 kHz WAVs, and `sync.json`. |
| `labels_whisper.py <wav> --out labels.csv [--merged imu_LR_100Hz.csv]` | Uses faster-whisper to turn speech into START/STOP segments; adds an `activity` column. |
| `serial_log.py COMx secs [--reset] [--cmd ...]` | Raw console capture. |

USB console commands: `help status start stop mark side L|R pid N gain DB time YYYY-MM-DD HH:MM:SS ls get rm wipe_test bench reboot`.
`bench` records to /dev/null to test timing without storage.

## Verified on 2026-12-10 (one watch, TEST mode on internal flash, no SD card available)
- IMU: 100.000 Hz, 100% slot coverage, no gaps. On the bench (no storage writes): 0 late reads out of 6,943.
- Audio vs IMU clock: 16,000.7 Hz, +46 ppm. Audio length matches IMU span to 0.01 s.
- Hand taps: audio click to IMU spike is about −30 ms (constant), ±20 ms scatter in TEST mode.
- The sync script recovered a synthetic 7.3000 s / 80 ppm offset as 7.3002 s / 77.4 ppm.
- Whisper extracted "Sync now", "Typing start … Stop" from a real recording.
- In TEST mode, writes to internal flash stall the CPU, so IMU read times jitter up to about 40 ms. This doesn't happen with an SD card.
- **Still to verify with a real SD card (pending):** SD mount, write speed, `late_wakeups` ≈ 0, and battery life.

The original firmware of watch 1 is backed up locally in `backup_watch1/` (not in git; see `RESTORE.txt` there).
