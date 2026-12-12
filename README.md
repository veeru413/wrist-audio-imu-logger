# AudioIMU_Logger

Standalone wrist audio + IMU logger for wearable activity-recognition data collection.
Board: Waveshare ESP32-S3-Touch-AMOLED-2.06 (32 MB flash, 8 MB octal PSRAM).
Each watch records **IMU at 100 Hz** (QMI8658, ±8 g, ±1024 dps, 30 Hz LPF) and **audio at 16 kHz mono**
(ES7210) to its own microSD card. Left and right watches are aligned offline (claps + audio cross-correlation).
Labels come from speech via Whisper. There is no BLE and no phone app.

**A microSD card is required** (FAT32 or exFAT, any size). Without a readable card the watch shows why and refuses to record.

How the firmware works, function by function, and how to use the watch: [`docs/FIRMWARE_GUIDE.md`](docs/FIRMWARE_GUIDE.md).
The step-by-step experimenter procedure is shared separately with the data-collection team.

## Flash a watch: no install needed (Chrome or Edge on a laptop)
1. Open [`release/AudioIMU_Logger_v1.1.2_merged_0x0.bin`](release/AudioIMU_Logger_v1.1.2_merged_0x0.bin) above and click the **download** button (↓, "Download raw file") at the top right of the file view.
2. Open **https://espressif.github.io/esptool-js/** in **Chrome or Edge**. Type it exactly, with `esptool-js` and the final `/`. Firefox can't use USB.
3. Plug the watch into the laptop with a USB-C data cable. Set **Baudrate** to `921600` and click **Connect**. Pick the port named **USB JTAG/serial debug unit**.
   - If nothing connects: unplug, **hold the BOOT side button while plugging the cable in**, then click Connect again.
4. Under *Program*, set **Flash Address** to `0x0`. Choose the downloaded `.bin` and click **Program**. Wait about 30 s until it finishes.
5. Unplug the watch, hold power **10 s** to switch it off, then press power to switch it on. The home screen shows **AudioIMU_Logger 1.1.2**.
6. Tap **SETTINGS** and choose **LEFT** or **RIGHT** for this watch. Flashing resets the settings, so also check the participant number, gain and screen mode. With an SD card inserted, the top line shows **SD free/total GB free**, e.g. `SD 58.9/59.5 GB free`.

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
python -m esptool --chip esp32s3 -p COMx -b 921600 write_flash 0x0 release/AudioIMU_Logger_v1.1.2_merged_0x0.bin
```
You can also use https://espressif.github.io/esptool-js/ with the merged bin at address 0x0.
After flashing, set the wrist in SETTINGS.

## Changes in 1.1.2 (2026-12-12)
- **Native SD mode first, SPI mode as fallback.** Up to 1.1.1 the card was only driven in SPI mode. SPI mode is optional for SD cards and some cards, often large SDXC ones, do not work in it: a 128 GB card showed NO SD CARD on 1.1.0 and 1.1.1 while an 8 GB card worked. The watch now mounts the card in native SD mode, 1 data line (CLK 2, CMD 1, D0 3, D3 17 held high), which every SD card supports and which Waveshare's own board support package uses for this slot. If the card does not answer in SD mode it falls back to SPI mode as before. A card that was used in SPI mode stays in SPI mode until it loses power, so right after an update from 1.1.x the first mount is in SPI mode; after the card is re-inserted or the watch is switched off and on, it runs in SD mode.
- **A card pulled out or swapped while the watch is on is noticed** within about 3 s (status command CMD13 while idle). The screen says NO SD CARD and the next card is mounted fresh. Before, the watch kept showing the old card until START failed. The check pauses while recording, while START / STOP open or close files, and during USB listing / downloads.
- SETTINGS shows two codes without a card: `no SD card (code 107/107)` = SD mode / SPI mode (107 = the card did not answer). The console `status` adds `sd_bus` (`sd1bit` / `spi`) and `sdmode_err`; `meta.json` adds `"sd_bus"`.

## Changes in 1.1.1 (2026-12-12)
- **Correct free space on FAT32 cards.** The watch used to trust the card's stored free-space hint (FSINFO), which a phone, camera or another OS can leave stale: an 8 GB card with 6 GB free showed `SD 0.1/7.4 GB free`. The watch now counts the free clusters itself after mounting, reading the FAT 32 sectors at a time (about 1.3 MB/s: 0.8 s for a 1 MB FAT, about 6 s worst case for an 8 GB card with 4 KB clusters). Meanwhile the screen shows *Checking SD card...* and START waits.
- **A card left mid-transfer by a restart is recovered.** If the watch restarted during an SD read or write (crash, watchdog, flashing), the card kept waiting in that transfer and the watch showed NO SD CARD until the card lost power. Before each mount the firmware now ends any open transfer on the SD pins (stop token, idle clocks, CMD12). This cannot write data: a write needs a start token and a valid CRC.
- **SETTINGS shows why there is no card**, e.g. `no SD card (code 0x107)` (0x107 = the card did not answer). The console `status` adds `sd_err` and `scan_ms`. The boot log names the card (e.g. `SD64G SDHC/XC 60906 MB`) and the mount speed.

## Changes in 1.1.0 (2026-12-11)
- **exFAT cards now work.** Every 64 GB+ card ships as exFAT, and stock ESP-IDF 5.4 can't mount it. The `fatfs` component is vendored in `components/fatfs` with exFAT enabled.
- **No more TEST-mode fallback.** Without a readable card the home screen says **NO SD CARD** or **SD CARD NOT READABLE**, START turns grey, and tapping it explains what to do. A card inserted later is detected within about 3 s, without a reboot. Mounting tries 20, 10 and 4 MHz SPI.
- The top line shows **free/total** space. There are warnings for **SD card almost full** (< 2 GB) and **SD CARD FULL** (< 100 MB, START blocked).
- The screen dims more gently: to 35 % after 60 s untouched while recording, or 5 min on the home screen. **SETTINGS → SCREEN ALWAYS ON** turns dimming off. The settings screen also shows the card's file system, size and free space.
- After a crash, watchdog reset or brown-out, the home screen says *Restarted after …*.
- `meta.json` now has `"filesystem"` (`FAT32` / `exFAT`). Internal flash is only available to developers, via the console `devstore` command.

## Files on the card
`BIWATCH/P###/P###_S##_<L|R>/` contains the following (the folder name is the prefix of each file):
- `_imu.csv`: `n,t_us,ax_g,ay_g,az_g,gx_dps,gy_dps,gz_dps`. `n` is the 100 Hz slot, so a gap in `n` means a missed read. `t_us` is the watch clock.
- `_audio.wav`: 16 kHz, 16-bit, mono. Lost DMA buffers are zero-filled, so the timeline never shifts.
- `_events.csv`: `t_us,audio_sample,event,detail`. Events are start / stop / mark / audio_drop / imu_fail, plus an `anchor` every 1 s that maps audio sample to watch time.
- `_meta.json`: firmware, MAC, participant, wrist, counts, measured IMU and audio rates, clock deviation, stop reason, and `complete`.

## Tools (`tools/`, run with the `imu_dl` conda env; the serial tools work with PlatformIO's python)
| Script | What it does |
|---|---|
| `watch_cli.py COMx status / time-sync / cmd "<console cmd>" / ls / pull OUT` | Talks to a watch over USB without resetting it. `pull` downloads files from the dev internal storage and checks the CRC. |
| `check_session.py <session> [--plot p.png]` | One watch: IMU rate, coverage and jitter; audio length, clock and clipping; clap matching. |
| `match_events.py <session> t0 t1 ...` | Within one watch: event-by-event timing of IMU spikes vs audio clicks. |
| `sync_pair.py <L> <R> --out DIR [--plot]` | Aligns L and R (offset + drift). Writes a merged 100 Hz CSV, aligned 16 kHz and 1 kHz WAVs, and `sync.json`. |
| `labels_whisper.py <wav> --out labels.csv [--merged imu_LR_100Hz.csv]` | Uses faster-whisper to turn speech into START/STOP segments; adds an `activity` column. |
| `serial_log.py COMx secs [--reset] [--cmd ...]` | Raw console capture. |

USB console commands: `help status start stop mark side L|R pid N gain DB time YYYY-MM-DD HH:MM:SS ls get reboot`.
Developer only: `bench` (next START records to /dev/null, a timing test), `devstore` (mount the 27 MB internal flash as storage until reboot), `devexfat` (re-format that storage as exFAT to test the exFAT path), `rm`, and `wipe_test`.

## Verified on 2026-12-12 (v1.1.2, watch 1, same real SD card)
- Card still in SPI mode from 1.1.1: SD mode got no answer (`0x107`) and the SPI fallback mounted it. 30 s recording: IMU 3,001/3,001, 0 late, 0 fails, audio 30.000 s, 0 zero-filled; `check_session.py` RESULT OK.
- Card pulled out with the watch on: noticed at the next check (NO SD CARD). Pushed back in: mounted in **SD mode 1-bit at 20 MHz** within about 8 s. Free-space count 566–623 ms (780 ms in SPI mode).
- 69 s recording in SD mode: IMU 6,929/6,929, 0 late, 0 fails; audio 69.300 s, 0 zero-filled; `check_session.py` RESULT OK (100.000 Hz, 100 % coverage, audio clock +17 ppm); `meta.json` `"sd_bus": "sd1bit"`. Files pulled over USB with CRC OK.
- Restart while idle and restart during the free-space count: both remounted in SD mode on the first try.
- **Not verified here:** the 128 GB card itself (not available), and exFAT on a real card.

## Verified on 2026-12-12 (v1.1.1, watch 1, real SD card)
- Card: 64 GB SDHC/XC whose first partition is a 509 MB FAT32 volume (the watch uses the first partition). Mounted at 20 MHz SPI, also when inserted while the watch was on.
- Free space: the new count (780 ms for a 1019 KB FAT, 261,115 clusters of 2 KB) agrees with FatFs's own one-sector-at-a-time count (1,976 ms) and with the card's FSINFO: 432 MB free.
- Restart during an SD read: before the fix, the next boot failed to mount (6 × `0x107`) and the card only came back about 6 s later. With the fix, the flush reported the card "still in a transfer (31,727 bytes)", and the card mounted on the first try.
- 90 s recording on the card: IMU 9,001/9,001 slots, 0 late, 0 fails; audio 90.000 s, 0 zero-filled. `check_session.py`: RESULT OK, 100.000 Hz, 100 % coverage, audio 90.00 s vs IMU 90.00 s, audio clock +8 ppm. Files pulled over USB with CRC OK.
- The 411 files and 2 folders outside `BIWATCH/` had identical names and sizes before and after the test.

## Verified on 2026-12-11 (v1.1.0, watch 1, no SD card available here)
- With no card: `storage=no_sd`, START is refused (`start failed: ESP_ERR_NOT_FOUND`), and the background card retry takes about 27 ms every 3 s with no console spam.
- exFAT path: dev storage re-formatted as exFAT, then a 32 s recording. `check_session.py` reports RESULT OK: IMU 3,203/3,203 slots (100 %), audio 32.04 s vs IMU 32.02 s, 0 zero-filled, `"filesystem": "exFAT"`.
- Bench (no storage writes): IMU 3,125/3,125 slots, 0 late, 0 fails; audio 31.26 s vs 31.24 s, 0 zero-filled.

## Verified on 2026-12-10 (v1.0.0, one watch, internal flash)
- IMU: 100.000 Hz, 100% slot coverage, no gaps. On the bench (no storage writes): 0 late reads out of 6,943.
- Audio vs IMU clock: 16,000.7 Hz, +46 ppm. Audio length matches IMU span to 0.01 s.
- Hand taps: audio click to IMU spike is about −30 ms (constant), ±20 ms scatter in TEST mode.
- The sync script recovered a synthetic 7.3000 s / 80 ppm offset as 7.3002 s / 77.4 ppm.
- Whisper extracted "Sync now", "Typing start … Stop" from a real recording.
- In TEST mode, writes to internal flash stall the CPU, so IMU read times jitter up to about 40 ms. This doesn't happen with an SD card.
- v1.0.0 on two more watches: one card mounted over SPI (pins confirmed). The other (a 128 GB card) showed no card, also on 1.1.0 and 1.1.1, so not an exFAT problem: the card did not get through start-up in SPI mode (NO SD CARD, not "not readable"). 1.1.2 tries native SD mode first.
- **Still to verify:** battery life, a full-length (1 h+) recording on SD, an L+R pair, and a 128 GB / exFAT card in SD mode.

The original firmware of watch 1 is backed up locally in `backup_watch1/` (not in git; see `RESTORE.txt` there).
