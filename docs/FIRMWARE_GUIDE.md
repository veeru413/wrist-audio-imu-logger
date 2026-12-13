# AudioIMU_Logger: How the Watch Software Works

Firmware **1.1.3** for the Waveshare ESP32-S3-Touch-AMOLED-2.06 watch.
Part A is for the person **using** the watch. Part B is for whoever **maintains** the code.

- The step-by-step data-collection procedure for experimenters is shared separately with the team.
- Build and flash commands are in [`../README.md`](../README.md).

---

# Part A: Using the watch

## A1. What the watch records

| Stream | Sensor | Rate | Range / format | File |
|---|---|---|---|---|
| Motion (IMU) | QMI8658 accelerometer + gyroscope | **100 Hz**, one row every 10 ms | ±8 g, ±1024 °/s, 30 Hz low-pass | `..._imu.csv` |
| Sound | ES7210 microphone (MIC1) | **16 kHz** | 16-bit mono | `..._audio.wav` |
| Events | firmware | when they happen, plus one *anchor* per second | text | `..._events.csv` |
| Summary | firmware | once at start, rewritten at stop | JSON | `..._meta.json` |

Each watch records **on its own**, with no phone and no Bluetooth. Audio and IMU share the watch's clock. Left and right watches are aligned later on the laptop, using the "SYNC NOW" + 3 claps.

## A2. The screens

### Home screen (not recording)

```
 Bat 87%   SD 28.9/29.7 GB free     <- battery + SD free / total
 NO SD CARD - insert a card         <- warning line, only when something is wrong (see A4)
          PARTICIPANT
             P004                   <- current participant number
        [ LEFT WRIST ]              <- blue = left, orange = right, red = not set
   Next recording: session S02      <- the session number the next START will use
        [    START    ]             <- green; grey when it can't record
 [NEW PARTICIPANT] [ SETTINGS ]
 Saved P004_S01_L 23:45 OK          <- result of the last recording (or firmware/id)
```

### Recording screen

```
 ●  0:12:34                         <- blinking red dot + elapsed time
   P004_S02_L  -  LEFT              <- session folder name
 IMU 100.0 Hz   rows 75400          <- turns orange with "FAILS!" if reads fail
 MIC LEVEL [██████░░░░░░░]          <- moves with sound; turns red near clipping
 Audio 0:12:34   gaps 0             <- audio seconds written; gaps = zero-filled chunks
 SD 28.7 GB free   Bat 81%
          MARK                      <- flashes 1 s when BOOT is pressed
 [   HOLD 2 s TO STOP   ]           <- must be held; shows "KEEP HOLDING 1.2"
```

### Settings screen

| Control | What it does |
|---|---|
| **LEFT / RIGHT** | Sets which wrist this watch is worn on. The side goes into every file name (`_L` / `_R`). START refuses to begin until a side is set. |
| **Participant – / +** | Corrects the participant number (1–999). Use it if the two watches don't match. |
| **Mic gain – / +** | Microphone gain in 3 dB steps (0–36 dB). The default is 36 dB (30 dB before 1.1.3). Lower it only if the level bar turns red on normal speech; claps close to the wrist go red at any setting, which is fine. To listen to quiet recordings, use `tools/louder_copy.py` instead of raising the gain. |
| Info line | Firmware version, watch id (last 6 MAC digits), watch clock, SD card file system, size and free space. Without a card it shows the reason as two codes, SD mode / SPI mode, e.g. `no SD card (code 107/107)` (107 = the card did not answer): send a photo of it to the developer. |
| **SCREEN AUTO-DIM / ALWAYS ON** | Tap to switch. AUTO-DIM (default) lowers brightness to 35 % when untouched; ALWAYS ON never dims. |
| **DONE** | Back to home |

Settings are kept in the watch's NVS memory, so they survive power-off and `pio` uploads. Flashing the merged release `.bin` (address 0x0) erases them: set the wrist, participant, gain and screen mode again afterwards.

## A3. Buttons and screen behaviour

| Action | Result |
|---|---|
| Tap **START** | Creates the session folder and starts recording IMU + audio. If it can't (no card, card full, wrist not set, battery too low), a pop-up says why. |
| Hold **HOLD 2 s TO STOP** for 2 s | Stops, finishes the files and shows "Saved … OK" |
| Tap **NEW PARTICIPANT → YES** | Participant number + 1. The next recording goes into a new `P###` folder as session S01. |
| **BOOT** side button, short press while recording | Writes a `mark` event (time stamp) and flashes MARK on screen |
| **Power** side button, short press | Switches the watch on if it is off. Does nothing while it runs. |
| **Power** button held for **10 s** | Hard power-off. Avoid this during a recording; you lose the last ~5 s. |
| No touch for 60 s while recording (AUTO-DIM) | Screen dims to 35 %. Recording continues; a tap brings it back. |
| No touch for 5 min on the home screen (AUTO-DIM) | Screen dims to 35 % |
| SETTINGS → SCREEN **ALWAYS ON** | The screen never dims (uses a little more battery) |

To tell the side buttons apart: during a recording, a short press that makes **MARK** flash is BOOT.

## A4. Automatic behaviour

- **SD card required.** The card must be FAT32 or exFAT; any size works. The warning line on the home screen says what is wrong, and START stays grey (tapping it explains):

  | Warning line | Meaning / what to do |
  |---|---|
  | *Checking SD card...* | After switch-on or inserting a card, while the watch counts the card's free space: about 1 s, up to about 6 s on a large FAT32 card. START waits until it is done. |
  | **NO SD CARD - insert a card** | No card answered. Insert or reseat it; it is detected within about 3 s, no restart needed. |
  | **SD CARD NOT READABLE** | The card answered but isn't FAT32/exFAT (e.g. NTFS or damaged). Copy its files off on a laptop and format it as FAT32 or exFAT. |
  | **BATTERY LOW - charge the watch** | Below 3.45 V on battery (not on USB). START is refused with a pop-up; charge the watch first. |
  | **SD CARD FULL - copy data off** | Less than 100 MB free: START is blocked |
  | *SD card almost full* (amber) | Less than 2 GB free (about 14 h of recording left; one hour uses about 140 MB) |
  | *Battery low - charge soon* (amber) | Below 3.6 V on battery. Recording still works; charge before a long session. |
  | *DEV STORAGE - not for data* (amber) | A developer mounted internal flash over USB (`devstore`); a reboot clears it |
  | *Restarted after crash / watchdog / low voltage* (bottom line) | The watch restarted by itself. Note the time on the session sheet and tell the developer. |
- **Automatic stop**, with files saved properly and a pop-up *RECORDING STOPPED* that says why (the *Saved …* line also names the reason, in amber), when:
  - the battery is below 3.4 V at two checks in a row, 5 s apart, and the watch is not on USB power (`stop_reason: low_battery`),
  - free space falls below 20 MB (`storage_full`),
  - a card write fails, e.g. the card was removed (`storage_error`). The watch then forgets the card and mounts it again once it works.
- **Crash safety.** Every 5 s the files are flushed to the card and the WAV header is updated. If power is lost, everything up to the last few seconds is kept and opens normally. `meta.json` then says `"complete": false`.
- **No overwriting.** If a session folder already exists, the next free `S##` number is used.

## A5. Files and folders

```
BIWATCH/
  P004/                          one folder per participant
    P004_S01_L/                  one folder per recording: participant_session_wrist
      P004_S01_L_imu.csv
      P004_S01_L_audio.wav
      P004_S01_L_events.csv
      P004_S01_L_meta.json
    P004_S02_L/ ...
```

**`_imu.csv`**: one row per 10 ms slot:

| Column | Meaning |
|---|---|
| `n` | Slot number since START (0, 1, 2, …). A jump in `n` means a read was missed; nothing is duplicated or invented. |
| `t_us` | Exact read time in microseconds since START, on this watch's clock |
| `ax_g, ay_g, az_g` | Acceleration in g, raw sensor axes. About 1.0 g total at rest. |
| `gx_dps, gy_dps, gz_dps` | Rotation in degrees per second |

**`_audio.wav`**: standard 16 kHz, 16-bit mono WAV. Sample *k* ≈ *k*/16000 s after START; the anchors give the exact mapping. If audio was ever lost (CPU stall, full buffer), silence of exactly the lost length is inserted, so the timeline never shifts. An `audio_drop` event records it.

**`_events.csv`**: `t_us, audio_sample, event, detail`

| Event | When |
|---|---|
| `start` | Recording began (detail: session name, firmware) |
| `anchor` | Every 1 s: `audio_sample` = audio samples written by time `t_us`. Maps audio to IMU time precisely. |
| `mark` | BOOT button or console `mark` |
| `audio_drop` | Audio was zero-filled (with the reason) |
| `imu_fail` | An IMU read failed (first of a streak) |
| `stop` | Recording ended (detail: reason) |

**`_meta.json`** includes:
- firmware and build date, watch MAC, participant, session number, wrist, storage type, file system, SD bus and (from 1.1.3) `sd_card`: the card's name and size, e.g. `"SD64G 60906 MB"`
- `complete`, `stop_reason`, start/stop clock time
- IMU: rows, slots, read failures, `late_wakeups`, measured Hz
- audio: samples, `zero_filled_samples`, clipped chunks, measured rate vs the watch clock, `clock_dev_samples`
- event count, duration, battery at the start (from 1.1.3) and at the end: percent, mV and whether USB power was connected

**Quick health check after a recording:** `imu.read_failures`, `imu.late_wakeups` (with an SD card) and `audio.zero_filled_samples` should all be 0 or close to it. `imu.measured_hz` should be about 100.0.

## A6. After the session: the laptop pipeline

```
# 1. check each watch's folder
python tools/check_session.py BIWATCH/P004/P004_S01_L --plot L.png
python tools/check_session.py BIWATCH/P004/P004_S01_R --plot R.png

# 2. align left and right -> merged 100 Hz CSV + aligned audio (16 kHz and 1 kHz)
python tools/sync_pair.py BIWATCH/P004/P004_S01_L BIWATCH/P004/P004_S01_R --out merged/P004_S01 --plot

# 3. spoken labels -> activity column
python tools/labels_whisper.py merged/P004_S01/P004_S01_audio_L.wav --out merged/P004_S01/labels.csv \
       --merged merged/P004_S01/P004_S01_imu_LR_100Hz.csv
```

Run these in the `imu_dl` conda environment. Step 3 writes a draft; read `labels.csv` and the transcript before using the labels.

**Listening to the audio.** The watch records with headroom, so speech a metre away sounds quiet when a WAV is played as-is. For listening (e.g. checking the spoken labels), make louder copies:

```
python tools/louder_copy.py BIWATCH/P004          # copies go to BIWATCH/P004_listen/
```

Each copy is raised so that typical sounds reach −20 dBFS (at most +30 dB), with claps softened instead of clipped. The originals are not changed; analyse those, not the copies.

## A7. USB console (settings, status, developer tests)

Plug the watch into the laptop; it appears as a COM port (e.g. COM7). Use the tools, which open the port **without resetting the watch**:

```
python tools/watch_cli.py COM7 status            # one-line status of everything
python tools/watch_cli.py COM7 time-sync         # set the watch clock from the laptop
python tools/watch_cli.py COM7 cmd "side R"      # any console command
python tools/watch_cli.py COM7 ls                # list files
python tools/watch_cli.py COM7 pull OUT_DIR      # download sessions from the dev storage (CRC-checked); SD data: use a card reader
```

| Command | What it does |
|---|---|
| `help` | List commands |
| `status` | Firmware, side, participant, gain, storage, free MB, SD bus (`sd_bus` = `sd1bit` or `spi`), last SD errors (`sd_err` overall, `sdmode_err` for SD mode), free-space count time (`scan_ms`), clock, battery, IMU Hz and live acceleration, mic peak, recording counters |
| `start` / `stop` | Same as the screen buttons |
| `mark [text]` | Adds a mark event while recording |
| `side L` / `side R` | Sets the wrist (not while recording) |
| `pid N` | Sets the participant number |
| `gain DB` | Sets the mic gain (0–37.5 dB; not while recording) |
| `time YYYY-MM-DD HH:MM:SS` | Sets the watch clock (the time only goes into `meta.json`) |
| `ls [path]` | Lists files with sizes |
| `get <path> [offset]` | Sends a file as base64 lines with byte offsets and a CRC (used by `pull`) |
| `devstore` | *Developer:* mount the 27 MB internal flash at `/data` as storage until the next reboot (bench tests without a card) |
| `devexfat` | *Developer:* re-format that dev storage as exFAT, to test the exFAT code path |
| `rm <path>` | *Developer:* delete a file. **Dev storage only**; it refuses on the SD card. |
| `wipe_test` | *Developer:* erase the dev storage |
| `bench` | Toggle: the next START records to nowhere (`/dev/null`); STOP prints a timing `SUMMARY` and the `meta.json` it would have written. For testing only. |
| `simbatt <mV>` / `simbatt off` | *Developer:* the watch reads the battery as `<mV>` and not on USB, until `simbatt off` or a reboot. Tests the START refusal (< 3450 mV) and the low-battery stop (< 3400 mV twice), best together with `bench`. |
| `reboot` | Restart (not while recording) |

While recording, the watch prints a `REC …` line every 10 s, and a `SUMMARY …` line at stop.

---

# Part B: How the code works

## B1. Source files (`main/`)

| File | Role |
|---|---|
| `app.h` | Shared constants, data records, the global state `g`, and every module's interface |
| `main.c` | Start-up order, the control loop, events (`app_event`) and commands (`app_command`) |
| `board.c` | I2C bus, AXP2101 power chip (battery, power key), PCF85063 real-time clock, MAC id |
| `settings.c` | Wrist side, participant and gain saved in NVS |
| `imu.c` | QMI8658 set-up and the 100 Hz sampling task |
| `audio.c` | I2S + ES7210 set-up and the audio task (zero-fill, anchors, level meter) |
| `storage.c` | SD card mount and background retry, session folders, the writer task, WAV header, `meta.json` |
| `ui.c` | Display + touch set-up (LVGL 9) and all screens |
| `console.c` | USB serial command line and file transfer |

Components from the ESP component registry (`main/idf_component.yml`): the Waveshare BSP `esp32_s3_touch_amoled_2_06` 2.0.1 (display, touch, I2C), `esp_codec_dev` (ES7210 driver), `esp_lvgl_port` and `lvgl` 9.5.

## B2. Tasks and data flow

```
            core 0                                        core 1
 ┌──────────────────────────┐                ┌─────────────────────────────────┐
 │ imu task      prio 20    │ imu_row_t ───► │ writer task   prio 6            │
 │  every 10 ms: read QMI   ├──(IMU ring,    │  audio ring  -> _audio.wav      │
 │                          │  256 KB PSRAM) │  IMU ring    -> _imu.csv (text) │
 │ audio task    prio 19    │ PCM ─────────► │  event queue -> _events.csv     │
 │  20 ms chunks from I2S   ├──(audio ring,  │  every 5 s: flush + WAV header  │
 │  zero-fill, anchors      │  2 MB PSRAM)   └─────────────────────────────────┘
 └──────────┬───────────────┘                ┌─────────────────────────────────┐
            │ app_event()  ─────────────────►│ event queue (64)                │
            ▼                                └─────────────────────────────────┘
 ┌──────────────────────────┐   commands     ┌─────────────────────────────────┐
 │ control loop (app_main)  │◄── cmd queue ──│ LVGL task prio 3 (touch, screen)│
 │  start/stop, BOOT button │                │ console task prio 2 (USB)       │
 │  auto-stop checks        │                └─────────────────────────────────┘
 │  ui_update() every 250 ms│
 └──────────────────────────┘
```

- The sensor tasks never touch files. They only push into PSRAM ring buffers, so a slow card write can't delay sampling. The rings hold about 65 s of audio and 60 s of IMU.
- UI buttons and console commands never do the work themselves. They call `app_command()`, and the control loop runs it. This keeps the LVGL task responsive.

## B3. Start-up order (`app_main`)

1. `nvs_flash_init`, then `settings_load()`.
2. `alloc_buffers()`: the audio ring (2 MB) and IMU ring (256 KB) in PSRAM, plus the event and command queues.
3. `board_init()`: I2C bus from the BSP, PMU (battery ADC on, power-key hard-off set to 10 s), RTC.
4. `ui_init()`: QSPI AMOLED + FT6146 touch + LVGL, then all panels are built and hidden.
5. `imu_init()`: probes 0x6B/0x6A and configures the QMI8658.
6. `audio_init(gain)`: creates the I2S channel and the ES7210 codec.
7. `storage_init()`: mounts the SD card (two tries) and starts the background retry task.
8. Starts the IMU, audio and console tasks, sets up the BOOT button, then enters the control loop.

## B4. Functions by module

### main.c
| Function | What it does |
|---|---|
| `app_main()` | Start-up (B3), then the control loop: handles commands, polls BOOT (mark), checks battery/storage every 5 s for auto-stop (the battery must read low twice in a row), calls `ui_update()` every 250 ms, prints `REC` every 10 s |
| `app_event(type, detail)` | Queues an event stamped with `t_us` since start and the current audio sample count. Ignored when not recording (except `stop`). Commas in `detail` are replaced. |
| `app_command(cmd)` | Puts START / STOP / MARK / NEW_PARTICIPANT on the command queue |
| `handle_command(cmd)` | Runs a command in the control loop. START checks that the wrist is set and that the battery is not below `LOW_BATT_START_MV` (3450 mV, on battery only); a refusal is shown as a pop-up (`app_notice`) and on the home screen. |
| `app_notice(msg)` | Queues a pop-up for the screen; `ui_update()` shows it on the home screen and wakes a dimmed screen. Used for a refused START and for every stop the user did not ask for. |
| `alloc_buffers()` | Creates the rings and queues |
| `stop_reason_str(r)` | `user`, `low_battery`, `storage_full`, `storage_error`, … |

### board.c
| Function | What it does |
|---|---|
| `board_init()` | Attaches PMU and RTC to the BSP I2C bus, enables the battery ADC, sets the 10 s power-key off time, logs the RTC time |
| `board_battery(&b)` | Battery %, mV, charging, USB present (AXP2101 registers 0x00/0x01/0xA4/0x34). `simbatt` overrides mV and USB. |
| `board_battery_low(limit, &b)` | True when a battery is present, USB is not connected and the voltage is below `limit` mV |
| `board_rtc_get / board_rtc_set` | Read/write the PCF85063 (BCD registers from 0x04) |
| `board_rtc_valid()` | True when the year is ≥ 2025, i.e. the clock has been set |
| `board_time_str(buf, n, fmt)` | Formatted RTC time, or "unset" |
| `board_mac_str()` | 12-hex-digit MAC = watch id |

### settings.c
| Function | What it does |
|---|---|
| `settings_load()` | Reads `side`, `pid`, `gain10`, `aon` (screen always on) from NVS namespace `logger` (defaults `?`, 1, 36 dB, auto-dim) |
| `settings_save()` | Writes them back. Called on every settings change. |

### imu.c
| Function | What it does |
|---|---|
| `imu_init()` | Finds the QMI8658, soft-resets it, then sets: CTRL1 = 0x40 (auto-increment), CTRL2 = 0x25 (±8 g, 224.2 Hz), CTRL3 = 0x65 (±1024 dps, 224.2 Hz), CTRL5 = 0x77 (low-pass at 13.37% of ODR ≈ 30 Hz), CTRL7 = 0x03 (on) |
| `imu_task()` | `xTaskDelayUntil` wakes it every 10 ms on the 1 kHz tick. Each wake: take `t = esp_timer_get_time()`, burst-read 12 bytes from 0x35, update the live values, and if recording push `{n, t − start, raw[6]}`. `n` always advances, so a missed read leaves a gap. Counts late wake-ups and failures, and measures the rate every 2 s. |
| `imu_start_task()` | Core 0, priority 20 |

**Why a fixed 10 ms read instead of the sensor's own rate?** The QMI8658 has no 100 Hz setting (its rates are 112 or 224 Hz). Reading the newest of the 224 Hz samples every 10 ms gives a true 100 Hz series, like CAPTURE-24. The 30 Hz low-pass prevents aliasing.

### audio.c
| Function | What it does |
|---|---|
| `audio_init(gain)` | I2S0 standard Philips mode, 16 kHz, 16-bit mono (MCLK 16, BCLK 41, WS 45, DIN 42). DMA is 32 × 480 frames, which buffers 960 ms. Registers `on_rx_overflow`, then creates the ES7210 codec through `esp_codec_dev` and sets the gain. |
| `audio_set_gain(dB)` | ES7210 PGA gain |
| `audio_task()` | Reads 320-frame (20 ms) chunks, updates the peak meter and clip count. While recording it sends chunks to the audio ring, and every 50 chunks (1 s) it emits an `anchor` event. |
| `on_rx_overflow()` | I2S interrupt callback, run when the driver had to drop a DMA buffer. The task then inserts 480 zero frames per lost buffer. |
| `push_zeros()` | Writes silence into the ring (zero-fill) |
| `audio_start_task()` | Core 0, priority 19 |

**Zero-fill rule:** whenever audio is lost (I2S overflow, read error or full ring), exactly that many zero samples are written. The sample count of the WAV therefore always matches elapsed time, and `audio_drop` events record where.

### storage.c
| Function | What it does |
|---|---|
| `storage_init()` | Mounts the SD card via `try_sd()`, tries twice, and starts `sd_watch_task`, which counts the free space. There is no internal fallback. The slot is wired for both bus modes: SD-mode CLK/CMD/D0/D3 = GPIO 2/1/3/17 = SPI SCK/MOSI/MISO/CS. |
| `mount_sdmode_at(khz)` | Native SD mode, 1 data line, on the SDMMC host (as in Waveshare's BSP), internal pull-ups on. Holds D3 (GPIO 17) high, so the card's reset (CMD0) keeps it in SD mode: CMD0 with D3 low would switch it into SPI mode until it loses power. |
| `mount_sd_at(khz)` | SPI mode on SPI3 (the only mode up to 1.1.1), now the fallback |
| `sd_flush_bus()` | Before every SPI-mode mount: ends any transfer the card was left in by a restart (stop token 0xFD, 600 idle bytes, CMD12, wait for not-busy), bit-banged on the free SD pins. An idle card ignores it; it cannot write data. |
| `mount_sd(quiet)` | SD mode at 20, then 10 MHz; if the card does not answer in SD mode (timeout) or fails there, SPI mode at 20 → 10 → 4 MHz. It stops early on `ESP_FAIL` (card answered, no FAT32/exFAT). Never formats a card. A card used in SPI mode stays in it until power is lost: it times out in SD mode and mounts through the SPI fallback. In quiet mode (background) a timeout in SD mode is retried once after 500 ms before SPI mode is tried (a card being pushed in must not be locked into SPI mode), there is one SPI attempt per call with a rotating clock, and driver logs are muted. |
| `try_sd()` | Mounts and remembers the results (`storage_sd_err()`, `storage_sdmode_err()`; the bus in use is `storage_sd_bus()`). On success the state is `CHECKING` until the free space is counted. |
| `count_free_and_type()` / `fast_fat32_count()` | Runs in `sd_watch_task`. Counts free clusters instead of trusting the FAT32 FSINFO hint (`FF_FS_NOFSINFO 1`). For FAT32 it reads the FAT 32 sectors at a time (about 1.3 MB/s) and hands the count to FatFs; exFAT and FAT16 use FatFs's own count. |
| `finish_sd_mount()` / `on_mounted()` | Creates `BIWATCH/`, reads free/total space, logs card name, size, bus mode, clock and count time, and sets the state to `OK` |
| `sd_watch_task()` | Core 1, priority 1. Finishes a new mount (free-space count) right away. Otherwise, every 3 s while not recording: with no card it calls `try_sd(quiet)`; with a card it sends CMD13 (`sd_card_answers()`, 3 tries) and calls `storage_sd_lost()` if the card no longer answers (pulled out or swapped). The card check is skipped while the console lists or sends files (`storage_io_busy()`), and it only runs when it gets the mount lock, which START and STOP hold. |
| `storage_sd_lost()` | After a failed START, a write error or a failed card check: unmounts so the background task can remount the card |
| `storage_state()` | `CHECKING`, `OK`, `NONE`, `UNREADABLE` or `DEV`. Drives the home-screen warning and the START button. |
| `storage_use_internal()` / `storage_dev_format_exfat()` | Developer only (`devstore`, `devexfat`) |
| `storage_next_session(pid)` | Scans `BIWATCH/P###/` and returns the highest `S##` + 1 |
| `storage_session_start()` | Holds the mount lock. Checks there is a card and ≥ 100 MB free (skipped for `bench`), creates `P###/P###_S##_X/`, opens the 3 data files, writes headers and a first `meta.json` (`complete: false`), empties the rings, resets counters, starts the writer task, sets `g.start_us` and `g.recording`, logs `start` |
| `writer_task()` | Loop: drain up to 32 KB of audio, turn IMU rows into CSV text (16 KB buffer), write events. Every 5 s: flush, `fsync`, patch the WAV header. Every 30 s: update free space. Exits once a stop is requested and everything is drained. |
| `storage_session_stop(why)` | Holds the mount lock (the card check must not unmount while `meta.json` is written). Clears `g.recording`, logs `stop`, waits for the writer, rewrites `meta.json` (`complete: true`), sets the "Saved …" message (with the reason, if the watch stopped by itself, plus an `app_notice` pop-up), prints `SUMMARY` |
| `write_meta(complete, reason)` | Writes `_meta.json` (in `bench` mode it prints it to the console instead) |
| `wav_header(f, bytes)` | Writes or updates the 44-byte RIFF header in place |
| `storage_free_mb / storage_refresh_free / storage_is_sd / storage_root` | Free space (cached) and storage type |
| `g_bench` | Set by the console `bench` command. The next session writes to `/dev/null` (timing test only). |

### ui.c
| Function | What it does |
|---|---|
| `ui_init()` | `display_init()` (LVGL port, BSP panel with an even-pixel rounder, FT6146 touch, brightness), then builds the home, recording, settings, confirm and alert panels |
| `ui_update()` | Called every 250 ms with the LVGL lock: shows the home or recording panel, shows a queued `app_notice` pop-up, refreshes all labels, the battery / SD warning line, the START colour and the mic bar, and dims the screen on inactivity (unless ALWAYS ON) |
| `on_start / on_stop / on_new / on_confirm / on_settings / on_set / on_alert_ok` | Button callbacks. They only call `app_command()` or change settings and never block. `on_stop` fires only after a 2 s hold. `on_start` checks the wrist and the SD state first and explains in a dialog why it can't start. |
| `ui_flash_mark()` | Shows "MARK" for 1 s |

### console.c
| Function | What it does |
|---|---|
| `console_start()` | Installs the USB-Serial-JTAG driver (blocking line reads) and starts the console task (core 1, priority 2) |
| `handle(line)` | Parses and runs one command (§A7) |
| `send_file(path, offset)` | `#BEGIN <size> <crc32>`, then `@<offset> <base64>` lines of 768 bytes, then `#END`. Logs are muted during the transfer. The laptop resumes from the last good offset if a line is lost. |
| `print_status()` | The `STATUS …` line |

## B5. Timing and synchronisation

- **One clock per watch.** `esp_timer` (µs, from the 40 MHz crystal) stamps every IMU row and event. The audio sample clock comes from the same crystal. The 1 s anchors measure it: on the test watch it ran at 16,000.7 Hz, 46 ppm from nominal.
- **Audio → watch time:** fit `audio_sample = a + b · t_us` through the anchors (`check_session.py`, `sync_pair.py`).
- **Left ↔ right** (offline, `sync_pair.py`):
  1. The audio onset envelopes of both watches are cross-correlated over the first 4 minutes, which gives a coarse offset.
  2. 20 s windows every 30 s give fine offsets.
  3. A robust straight-line fit gives `t_R = t_L + offset + drift · t_L`.
  4. The claps seen in both IMUs check the result.

  On synthetic data it recovered a 7.3000 s / 80 ppm offset as 7.3002 s / 77.4 ppm.
- **Within one watch**, IMU spikes and audio clicks from the same tap differ by a constant of about −30 ms. The audio click comes first; the IMU peak follows the impact and passes through the low-pass filter. The constant cancels between the two watches.

## B6. Configuration (sdkconfig.defaults, partitions.csv)

| Setting | Why |
|---|---|
| `CONFIG_FREERTOS_HZ=1000` | 10 ms IMU period = exactly 10 ticks |
| `CONFIG_SPIRAM` octal 80 MHz | 8 MB PSRAM holds the rings |
| `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` | Console on the watch's USB-C |
| `CONFIG_I2S_ISR_IRAM_SAFE`, `CONFIG_GDMA_ISR_IRAM_SAFE` | The audio DMA interrupt keeps running while internal flash is written (NVS, dev storage). Without these, internal-flash recording silently lost about 1% of audio. |
| `components/fatfs` (vendored) | ESP-IDF's FatFs with `FF_FS_EXFAT 1`, so 64 GB+ exFAT cards mount. See `components/fatfs/README_AudioIMU_Logger.md`. |
| `CONFIG_FATFS_LFN_HEAP`, `MAX_LFN=255` | Long file names |
| LVGL Montserrat 14/20/28/40/48 | UI fonts |
| Partitions | `nvs` 24 KB · `phy_init` · `factory` app 4 MB @0x10000 · `storage` FAT 27.9 MB @0x410000 (developer `devstore` only) |

Important constants are in `app.h`: rates, ranges, ring sizes, the 1 s anchor interval, free-space limits, and the battery limits (START refused below 3.45 V, stop below 3.4 V, "charge soon" below 3.6 V).

## B7. Known limits

- **Only the first partition of a card is used.** A card with several partitions (e.g. a Raspberry Pi card) records into its first FAT32/exFAT partition.
- **Tested on SD:** recordings of 90 s (SPI mode) and 69 s (SD mode) on a real FAT32 card were complete (0 late, 0 gaps). Not yet tested: exFAT on a real card, and the 128 GB card that failed in SPI mode. Long (1 h+) recordings and an L+R pair are still to be verified on SD.
- **Dev storage only:** internal-flash writes pause the CPU, so IMU read times can be up to about 40 ms late. The rows are still complete and honestly time-stamped. With nothing writing (`bench`), there were 0 late reads in 3,125.
- **Card removal is noticed within about 3 s while idle**, but not during a recording: a card pulled out while recording stops the session with a storage error.
- **No on-watch speech recognition:** labels come from Whisper offline. On-watch keyword spotting was deliberately left out.
- **Battery life with screen dimming is not yet measured.**

## B8. Changing things safely

| To change | Edit |
|---|---|
| IMU rate | `IMU_PERIOD_MS` / `IMU_HZ` (app.h). Keep the sensor ODR (CTRL2/CTRL3) at least 2× the read rate. |
| Accel / gyro range | CTRL2/CTRL3 in `imu_init()` **and** `IMU_ACC_LSB_PER_G` / `IMU_GYR_LSB_PER_DPS` |
| Audio rate | `AUDIO_HZ`. The WAV header and the anchors follow automatically. |
| Default mic gain | `AUDIO_DEFAULT_GAIN` |
| Dimming | `int want = …` in `ui_update()` |
| Auto-stop limits | `MIN_FREE_MB_*`, `LOW_BATT_STOP_MV`, `LOW_BATT_START_MV`, `BATT_WARN_MV` |
| A new file / column | `storage_session_start()` (header) and `writer_task()` (rows); also update this guide and `check_session.py` |

After any change, bump `FW_VERSION`. The version goes into every `meta.json`, so you can always tell which firmware recorded a file.
