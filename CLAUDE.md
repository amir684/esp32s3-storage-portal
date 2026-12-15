# ESP32-S3 USB Drive Portal: project summary and work history

> This file is read automatically by Claude Code. It records the decisions, the hardware, and the current state,
> so the work can continue on any computer.
> Detailed user instructions are in `README.md`.

## The goal
A demo project using USB: a flash drive plugged into an ESP32-S3 (USB Host), a Hebrew web portal with full
drive management, a dashboard, a data logger, and a WS2812 LED that reacts to the drive's state and to read/write activity.

## Decisions made with the user (initial Q&A)
| Topic | Decision |
|---|---|
| USB mode | **USB Host**: the flash drive plugs into the ESP |
| Drive power | The user bridged the **IN-OUT** pad. Later moved to an **external USB-A socket** (see below) |
| WiFi | STA with fallback to **AP + captive portal**, plus mDNS `esp-usb.local` |
| Features | Live dashboard + charts, CSV logger to the drive, speed test, text editor + preview |
| Logger | **Internal data only** (no external sensors) |
| UI language | **Hebrew RTL** |
| LED | WS2812 on **GPIO48**, GRB |

## Hardware
- Board: ESP32-S3-N16R8 with two USB-C ports (YD-ESP32-S3 style), 16MB QIO Flash, 8MB OPI PSRAM.
- **COM** port (CH343): upload + Serial at 115200 + powering the board.
- **USB** port (native OTG): Host for the flash drive.
- Native USB is fixed in hardware: **GPIO19 = D-**, **GPIO20 = D+** (cannot be remapped).
- External USB-A socket (works ✓): VBUS→5Vin, D-→GPIO19, D+→GPIO20, GND→GND.
  Recommended: a 100–470µF capacitor at the socket (prevents brownout on plug-in), a 500mA PTC, and USBLC6-2SC6 for ESD.
  The onboard USB-C is wired in parallel to 19/20, so don't connect two devices at once.

## Technical environment
- PlatformIO with **pioarduino 53.03.13** (Arduino-ESP32 **3.1.3** / ESP-IDF **5.3**). The URL is pinned in `platformio.ini`.
- Libraries: ESP32Async/AsyncTCP 3.3.8, ESP32Async/ESPAsyncWebServer 3.7.4, ArduinoJson 7.3.1.
- Arduino 3.x already includes the USB Host stack, but **not the MSC driver**, so `lib/usb_host_msc/` holds
  Espressif usb_host_msc **v1.1.3** (from components.espressif.com), patched:
  - `diskio_usb.c`: weak hook `usb_msc_activity_hook(is_write, bytes)` on every sector transfer (LED + throughput).
  - `msc_host_vfs.c`: added `msc_host_vfs_format_device`, `get_label`, `set_label`, `get_fs_type`, `get_drive`.
- **FAT/FAT32 only**: exFAT is off in the precompiled Arduino build (`FF_FS_EXFAT 0`). Hebrew filenames work (UTF-8 LFN).
- `-DARDUINO_USB_MODE=1 -DARDUINO_USB_CDC_ON_BOOT=0` so the core doesn't take the native USB; Serial goes through COM.
- `-DCONFIG_ASYNC_TCP_USE_WDT=0`: file operations run inside the web server task.
- The portal (`web/index.html`) is gzipped and embedded in the firmware by `scripts/embed_web.py` (pre-build) into
  `include/web_index_gz.h` (auto-generated, don't edit). No uploadfs needed. No external dependencies (works in AP mode).

## Code structure
| File | Role |
|---|---|
| `src/main.cpp` | setup/loop, 1Hz tick: sample → logger → WebSocket |
| `src/config.h` | Pins, AP name/password, timezone, logger, versions |
| `src/usb_drive.*` | USB Host + MSC: detection, mount at `/usb`, eject, format, label, speed test, statistics, `fs::FS` wrapper |
| `src/storage.*` | Unified layer over the 3 drives (USB/eMMC/flash): paths, space, health, speed test |
| `src/emmc.*` | eMMC 1-bit SDMMC: probe, mount at `/emmc`, EXT_CSD, format, frequency/pins |
| `src/pc_link.*` | USB port mode (host / eMMC + internal flash as two USB drives for the PC) |
| `src/flash_disk.*` | Internal flash: FAT on wear levelling, LittleFS migration, raw sectors for PC mode |
| `src/power_guard.*` | Orderly-shutdown flag in NVS: detects power loss / crash at the next boot |
| `src/webdav.*` | WebDAV network drive server on port 8080 |
| `src/file_ops.*` | Fast listing via FatFs `f_readdir`, analysis and search in a background task |
| `src/status_led.*` | LED state machine, ~100FPS, effects |
| `src/data_logger.*` | History of 600 samples in PSRAM plus a daily CSV in `/logs` on the drive |
| `src/web_portal.*` | REST `/api/*`, WebSocket `/ws`, upload/download, OTA, captive portal |
| `src/net.*` | WiFi STA/AP, mDNS, NTP (Israel time) |
| `src/event_log.*` | Event ring buffer |
| `web/index.html` | The SPA in Hebrew: dashboard, USB drive, files, logger, LED, system |

## History / fixes made
1. First build failed with `ModuleNotFoundError: SCons.Tool.FortranCommon`, an SCons package swap in PlatformIO. **Fix: just run the build again.**
2. The logger switch and "color by usage" switch couldn't be clicked because the switch was a `<span class="sw">`. Changed to `<label class="sw">`.
3. Tested on hardware: detection, dashboard and file management work. An external USB-A socket on GPIO19/20 works ✓.
4. **v1.1.0: a drive connected at boot was not detected** (needed a physical replug). Cause: MSC 1.1.3 only reacts to
   `NEW_DEV`, which can fire before the client registers, and drives powered together with the ESP sometimes fail
   the first enumeration. Fix:
   - Patch `msc_host_scan_connected()` in `msc_host.c`: reports devices that are already enumerated. Called right after `msc_host_install`.
   - Boot auto-recovery: at 3/7/13 seconds, if there's no drive, `usb_host_lib_set_root_port_power(false→true)` (software replug).
   - A "Rescan USB" button in the portal → `POST /api/rescan`.
   - Duplicate protection: an identical `CONNECTED` for an address that is already installed is ignored (`s_devAddr`).
   - Note: the Bash safety check blocks heredocs containing `$$(` (JS), so edit `web/index.html` with Edit.

5. **v1.2.0: logger with a RAM buffer** (to reduce flash drive wear):
   - Row → RAM buffer in PSRAM every `int` seconds; RAM → USB every `flush` seconds (0 = direct), or at `flushkb`,
     or automatically at 90% full, or with "write now", eject, reboot or OTA. One file per day, by each row's date.
   - No drive: rows wait in RAM and are written as soon as a drive is mounted. A full buffer drops the oldest rows (counted in `dropped`).
   - Writes run in a separate `logger` task: snapshot → write → removed from RAM only on success.
   - API: `POST /api/logger` (en,int,flush,flushkb,maxkb), `/api/logger/flush`, `/api/logger/clear`, `GET /api/logger/buffer?n=`.
   - LED: 4 configurable activity colors (USB read/write, RAM read/write) + a "show RAM activity" switch,
     saved in Preferences `led` (`c_ur,c_uw,c_rr,c_rw,showram`). When several are active at once, it cycles between them every 55ms.
   - Portal: a live flow diagram (sample → RAM → USB) with a ring counting down to the next write, presets, and a savings estimate.

6. **v1.3.0: sampling in milliseconds + logger UI fixes**
   - Row writes to RAM moved to a dedicated `lgsample` task (priority 4, core 1) with an `intms` period of 10ms–1 hour.
     Slow values (temperature, RSSI, USB KB/s, usage %) are refreshed once a second by `tick()` and copied into every row (`s_slow`); heap/PSRAM are read live.
     A config change sends a notify to the task (cuts a long wait short). It resyncs if it falls behind (no bursts).
   - CSV: `datetime` with milliseconds (`.123`), `uptime_s` with 3 decimals. The columns themselves are unchanged (compatible with old files).
   - Preferences: `intms` (automatic migration from the old `int` key in seconds). API: `intms` instead of `int`.
   - UI: a ms/seconds/minutes selector, "turbo 10ms" / "fast 100ms" presets, an "active now" line from the board, a write mode selector
     (RAM/direct) instead of a switch, "cancel changes", unsaved changes are discarded when returning to the page, the active preset is highlighted.
   - Bug: `label.sw` picked up `min-width:120px` from `.frow label` → the rule became `.frow>label:first-child`, and the switch is smaller (36×20).
   - Checking the UI without a board: inject a stub `fetch` into a copy of index.html and take a screenshot with headless Edge (`--screenshot`).

7. **v1.3.1: the drive was not detected after a disconnect/reconnect** (disconnected while the logger was running). Cause in the driver:
   `msc_deinit_device` removed the device from the list and returned on the first error in `usb_host_interface_release`
   (a transfer still in flight at the moment of disconnection), so `usb_host_device_close` was never called → the host didn't free
   the device and the port didn't accept a new drive. Fix:
   - Patch in `msc_host.c`: release/close with retries (up to ~3s each), always finish the cleanup, delete the semaphore only
     after the release, and remove from the list at the end.
   - `recoveryCheck()` in `usb_drive.cpp`: every 3s when there's no drive and `usb_host_lib_info().num_devices>0`:
     first `msc_host_scan_connected()`, then `usb_host_device_free_all()` + a software replug. Limited to 3 attempts
     (`s_recoverLeft`, re-armed on every disconnect) so it doesn't loop with a non-MSC device.
   - `rescanPort` also calls `usb_host_device_free_all()`. A release failure is written to the event log.

8. **eMMC test (separate env, now deleted)**: eMMC BGA-153 in 1-bit mode via the S3 SDMMC host. Tested on hardware ✓:
   Samsung 4FTE4R 3.91GB eMMC 5.1, life 0–10%. Speed (32MB, 0 verify errors): 10MHz 1.1MB/s · 20MHz 2.2MB/s · 40MHz 3.6W/4.3R MB/s
   (52MHz is capped at 40MHz). Debug lesson: 10s timeouts + DAT0 held low = chip unpowered (VDDi measured 0.2V → wiring fixed).
   Bugs fixed: CID name with control chars broke JSON (printable ASCII only); UTF-8-safe log truncation.

9. **v2.0.0: unified storage portal (USB + eMMC + internal flash)**, one env `esp32s3-usb-portal`.
   - `src/storage.*`: drive ids usb=0/emmc=1/flash=2, mount points `/usb` `/emmc` `/flash`, FS access, space, KB/s,
     lifetime write counters (NVS `stor` w0..w2, saved every 10 min/reboot/OTA), combined LED state, multi-drive speed+verify test
     (`/.speedtest.bin`, 32KB chunks, pattern check), drivesToJson with health (USB none, eMMC EXT_CSD, flash estimate).
   - `src/emmc.*`: worker task (probe/mount/unmount/format/freq/pins/enable), NVS `emmc` (en,clk,cmd,d0,freq), default 20MHz,
     auto re-probe every 10s, custom FatFs diskio wrapper for activity counting + LED.
   - **Internal flash uses LittleFS, not FAT**: the precompiled IDF has `CONFIG_FATFS_VOLUME_COUNT 2` (USB + eMMC take both).
   - **Partition table** `partitions_16MB_flashfs.csv`: nvs (same offset, settings survive), 2×3MB OTA, littlefs 9.9MB, coredump.
     Changing it requires one COM upload (`pio run -t upload`); OTA cannot change partitions.
   - Logger: priority order of target drives (`order`, e.g. `emmc,usb,flash`) with automatic fallback to the next mounted drive;
     CSV gained columns `emmc_read_kbs,emmc_write_kbs,flash_read_kbs,flash_write_kbs` (appended, old files compatible).
   - API: every file route takes `drv=usb|emmc|flash` (default usb); `/api/copy` with `todrv` + `move=1` between drives;
     `GET /api/drives`; `POST /api/speedtest drv=usb|emmc|flash|all&mb=`; `POST /api/emmc c=probe|mount|unmount|enable|freq|pins|format(confirm=FORMAT)`.
   - LED: 8 activity colours (`c_ur,c_uw,c_rr,c_rw,c_er,c_ew,c_fr,c_fw`).
   - Portal: drives overview on the dashboard, drive tabs in the file manager (+ 📤 copy/move to another drive), eMMC page
     (status, chip info, EXT_CSD health, speed, freq/pins, wiring, format), "השוואה ובריאות" page (benchmark all drives + health + history in localStorage),
     logger target-order list. Note: `.ltr` is inline-block, so `td.ltr` is overridden to table-cell.

10. **v2.1.0: access from a PC** (portal page "💻 גישה מהמחשב"):
   - **USB mode** (`src/pc_link.*`): the native USB port is either host (flash drive) or device - never both.
     NVS `pclink/usbpc` chosen at boot; `POST /api/usbmode m=pc|host` saves + reboots (TinyUSB has no deinit).
     In PC mode `UsbDrive::begin(false)` (no host), `Emmc::setPcMode(true)`: the chip is opened raw (state `S_PC`/"pc"),
     **never FAT-mounted on the ESP**, and exported with Arduino `USBMSC` (+`USB.begin()`, works with `ARDUINO_USB_MODE=1`).
     Sector I/O goes through a 4KB DMA bounce buffer (`Emmc::rawRead/rawWrite`), counted for KB/s + LED.
     The UI warns to Eject in Windows before switching back (`ejected` from SCSI start/stop).
   - **WebDAV** (`src/webdav.*`): own HTTP server on `DAV_PORT` 8080 (ESPAsyncWebServer rejects PROPFIND/MKCOL...),
     listener + a task per connection (max 4), paths `/usb` `/emmc` `/flash`. OPTIONS, PROPFIND (chunked, quota props),
     PROPPATCH (applies Win32LastModifiedTime via utime), GET/HEAD with Range, PUT (Content-Length/chunked, Expect 100),
     DELETE, MKCOL, MOVE/COPY (also between drives), fake LOCK/UNLOCK. NVS `pclink/dav`, `POST /api/dav en=`.
     No authentication (same as the portal). Windows limits downloads to 50MB unless FileSizeLimitInBytes is raised.
   - Status JSON / WS tick: `pc:{usb:{mode,started,pcConnected,ejected,chipReady,sectors,idleMs}, dav:{en,port,conns,reqs,rx,tx,ago,client,last}}`.

11. **v2.2.0: internal flash as a PC drive too** (user insisted; chose "recompile core + FAT", "both drives together"):
   - **Two envs, same code, switch `FLASH_PC_DRIVE`** (user asked for the special build as a separate env):
     `esp32s3-usb-portal` = standard, stock libs, ~1 min, flash stays LittleFS, PC mode = eMMC only (flash via WebDAV);
     `esp32s3-usb-portal-pcflash` = hybrid compile, flash FAT, PC mode = 2 LUNs. The standard build never erases a
     FAT flash (blank-check, reports "flash holds FAT from the pcflash build"). **Full how-to + time savers: `docs/BUILD-PCFLASH.md`.**
     Switching envs (or building another project on the same platform) resets the shared libs package → the next
     pcflash build recompiles ESP-IDF again (~10 min). Pick one env and stay with it.
   - **Internal flash is now FAT on wear levelling** (`src/flash_disk.*`, namespace FlashDisk), same partition (subtype spiffs,
     label "littlefs" - partition table unchanged, OTA is fine). WL sector 512 SAFE mode, FAT aligned to 4KB blocks
     (`GET_BLOCK_SIZE=8`, f_mkfs FM_ANY|FM_SFD). Manual mount: wl_mount → ff_diskio_register → esp_vfs_fat_register_cfg → f_mount.
   - **One-time migration**: if the partition still holds LittleFS, files → PSRAM → erase → FAT → files restored (with mtimes).
     If they don't fit in PSRAM: LittleFS stays mounted at `/flash` as a fallback (`isFat()=false`), nothing erased.
   - **PC mode = two LUNs on one cable**: LUN0 eMMC (media inserted later if the chip answers late), LUN1 internal flash
     (raw WL sectors, FAT not mounted on the ESP). Per-LUN eject flags. Status adds `flashReady,flashSectors,flashEjected`.
     The logger buffers in RAM during PC mode. Flash write speed through the PC is slow (~50-100KB/s, erase+write).
   - **Hybrid compile** (`custom_sdkconfig` in platformio.ini): `FATFS_VOLUME_COUNT=4`, WL 512/SAFE, plus the stock qio_opi
     settings that must be repeated (Octal PSRAM, WiFi dynamic TX buffers...). `custom_component_remove` drops rainmaker/insights/
     diagnostics (insights cert breaks the build). Changing `custom_sdkconfig` recompiles all of ESP-IDF (~6-10 min); changing
     only src/ or build_flags is ~1-3 min. The rebuilt libs go into the **shared** `framework-arduinoespressif32-libs` package
     (other projects using that package will trigger a reinstall).
   - Hybrid gotchas fixed with build_flags: `-D_MAX_SS=512` (SD/SD_MMC always compiled, test obsolete macro; selective
     compilation is ignored by pioarduino), and all `CONFIG_TINYUSB_*` stock values (the prebuilt libarduino_tinyusb.a is kept
     but its Kconfig values vanish from sdkconfig.h → USBMSC/USB undeclared).
   - **Build environment**: `build_dir = C:/pio/s3usb` (OneDrive path >260 chars + OneDrive file locks broke the build).
     OTA file is now `C:\pio\s3usb\<env>\firmware.bin`. Use `~/.platformio/penv/Scripts/pio` (the bash `pio`
     is an obsolete Core 6.1.18 → "CMAKE_C_COMPILER not set"). The VS Code PlatformIO extension auto-builds whenever
     platformio.ini changes → wait for it (python scons process) before building, or builds collide.

12. **v2.2.1: overnight stability logging** (user leaves the logger writing fast/direct to the eMMC overnight):
   - `EventLog::persistTo("/flash/system/events.log")`: every event level>=1 is also appended to the internal flash by a
     background task (queue 48, burst write, rotate to `.old` at 512KB, earlier boot events flushed first). Msg size 160.
   - Boot line `=== BOOT vX - reset reason: ... ===` (panic/WDT/brownout logged as ERR).
   - eMMC sector-level errors counted (`Emmc::ioErrors`, status `rdErr/wrErr`) and logged (first 20 each, then every 100th)
     with sector + esp_err name, in FatFs diskio and in PC-mode raw I/O.
   - Hourly summary line: logger rows/hour, target drive, dropped, eMMC errors, heap, temp, "all OK" / "CHECK".
   - UI: eMMC page shows "שגיאות קריאה/כתיבה" (green 0 ✓ / red), buttons "📜 יומן קבוע" on eMMC + System pages (open in editor).
   - Build: `scripts/tinyusb_paths.py` (pcflash env) adds TinyUSB headers + links a copy of the prebuilt libarduino_tinyusb.a.
     `default_envs` is now the pcflash env (VS Code auto-build must build the same env, else the libs reset).

13. **Super Mini env `esp32s3-supermini`** (ESP32-S3FH4R2: 4MB flash, 2MB quad PSRAM, one USB-C, no COM chip).
   Builds OK (1.46MB = 86% of the slot). Tested on hardware ✓ with v2.2.2 ("מעולה עובד נהדר").
   - Based on the standard build (`FLASH_PC_DRIVE=0`, stock libs, LittleFS). `memory_type = qio_qspi`, `psram_type = qio`.
   - `partitions_4MB_supermini.csv`: 2×1.625MB OTA + 640KB `littlefs` + coredump (user wanted OTA; the small flash is for logs only).
   - Per-env limits via overridable macros in `config.h`: `LOG_MAX_BUF_KB=512` (default 4096), `EVENT_LOG_FILE_MAX=131072`
     (default 512KB; file + `.old` must fit the flash), `LED_PIN` (still 48). The flash speed test needs >1MB free, so it
     reports "not enough free space" on this board.
   - The single USB-C is the native USB = host port: first upload with the drive unplugged + BOOT/RESET, then OTA.
     Serial only on TX/RX pins (GPIO43/44). Power through the 5V pin.

14. **v2.2.2: advanced eMMC data** (eMMC page card "🔬 נתונים מתקדמים"). Read-only, **not yet tested on hardware**.
   - `Emmc` keeps a copy of the whole EXT_CSD (`s_ext`, refreshed on every probe; "קרא מחדש" = `c=probe`).
     Status JSON `emmc.info.adv`: firmware version, BKOPS support/mode/status, exception events, cache size/on, reliable write,
     TRIM/secure erase/sanitize, erase unit, optimal write/read/trim sizes, CMDQ, HS timing, RST_n, write protection,
     GP/enhanced partitions, correctly programmed sectors, vendor health report (hex). `info.mdtM/mdtY` = manufacturing date
     from the raw CID (IDF doesn't decode it for eMMC).
   - `GET /api/emmc/extcsd`: hex dump of all 512 bytes (download). Byte offsets were written from the JEDEC 5.1 spec from
     memory - if a value looks wrong on a real chip, compare with the dump.

15. **v2.2.3: WiFi robustness** (`src/net.cpp`).
   - Symptom: "the board turns WiFi off after a while". The persistent log showed the boot connect often failing within
     15s although RSSI was -65dBm → setup AP → STA connects 90s-5min later → the setup AP is closed on purpose.
     In AP+STA mode the library's auto-reconnect rescans back-to-back, which keeps taking the radio off the AP channel.
   - Fix: STA disconnect reason captured in a `WiFi.onEvent` handler and logged from `Net::loop()` ("connection lost",
     "still not connected: REASON (n attempts)", "reconnected after Ns"); `ASSOC_LEAVE` (our own disconnects) ignored.
     Auto-reconnect is off while the setup AP is open (one attempt per 30s, none while an AP client is connected) and
     back on when the AP closes. New: STA link down > 60s → the setup AP opens (before, the board stayed unreachable).
     `STA_CONNECT_TIMEOUT` 15s → 25s. `TZ` is set at the top of `setup()` (log showed UTC after a software restart).
   - Built and flashed by the user (Super Mini, 2026-12-11). First boot log: `failed after 25s: AUTH_EXPIRE` → setup AP →
     reconnected at 146s (4th 30s retry), AP closed. So the new logging and retry path work on hardware.
   - Open question: why authentication times out (AUTH_EXPIRE) although RSSI is -57..-64dBm. Hypotheses, not verified:
     weak/distorted transmit on the Super Mini (small antenna, 3.3V sag during TX) or the router. Next experiment
     proposed: lower TX power (`WiFi.setTxPower`) and compare the boot connect time.
   - The log can be read from the PC: `http://<ip>/api/file?drv=flash&path=/system/events.log` (mDNS did not resolve
     from this PC at the time; the IP 192.168.1.202 worked).

16. **v2.3.0: logger space management** (2026-12-13). Found the eMMC 100% full after 5 days of 10ms direct logging
   (~830MB/day, 5 continuous daily files = the 5-day run itself was stable), logger failing 2×/s and flooding the event log.
   Note: the board was still on 2.2.0 - 2.2.1 had been built but never uploaded (check `fw` in /api/status after a build!).
   - Config `minFreePct` (NVS `logger/minfree`, default 10%) and `keepDays` (`keepdays`, 0 = forever). Before a flush,
     `ensureSpace()` deletes the oldest `/logs/log_YYYY-MM-DD.csv` only (never the newest, never other files), each deletion
     logged (WARN). Space checked every 2s; after a deletion no new deletion for 15s (free-space cache lags ~5s).
   - Drive still full after cleanup → `s_full[drv]`, `target()` skips it → next drive in the order (one event, rechecked
     every 30s). All full → rows wait in RAM (`err` "all target drives are full").
   - Write failure backoff 1s→60s; one ERR event on the first failure + a reminder every 10 min; ENOSPC detected.
   - API: `POST /api/logger` gains `minfree,keepdays`; `POST /api/logger/cleanup` (runs in the logger task). Status gains
     `fails,minfree,keepdays,full[],cleanFiles,cleanBytes,cleanLast,cleanTs,cleaning`. Hourly line shows target free % + deletions.
   - **Bug fixed (since v1.2)**: ESPAsyncWebServer matches "/api/x" also for "/api/x/..." and the first registered handler wins →
     `/api/logger/flush|clear` and `/api/wifi/forget` never reached their handlers (they re-saved the logger config / did nothing).
     Sub-routes are now registered before the parent. Keep this order for any new sub-route.
   - TZ set at the start of setup() so persistent-log lines before NTP use local time (RTC survives a software reset).
   - Tested on hardware ✓: on logger start it deleted log_2026-12-08 (344MB, 0.4s) + 12-09 (784MB, 1.0s) → 1.1GB free, 0 dropped.
   - Logger settings page: **no Save button** (user request) - every change auto-saves (buttons/presets/order 0.3s,
     typing after a 1.2s pause or Enter/blur), "✓ נשמר" indicator. `lgMarkDirty(delay)` → `lgAutoSave()`.

17. **v2.3.0: power-loss handling, level 1 = software only** (user chose level 1 of 3; level 2 = 5V divider on a free GPIO
   (e.g. GPIO7) + 0.47–1F supercap → on power fail: WiFi off, flush RAM, close files; level 3 = LiPo UPS - not built):
   - `src/power_guard.*`: NVS `sys/clean` (1 = orderly, 0 = running, missing = first boot). Set to 0 at boot, to 1 by
     `PowerGuard::markClean()` in the single restart path (web_portal loop: OTA / reboot / usbmode / wifi). Missing → ERR event
     "Previous run ended WITHOUT orderly shutdown: power loss/brownout/crash/watchdog". Status: `device.lastEnd`, `device.unclean`.
   - Logger `checkNewestFile()`: once per drive per boot (logger task, before any write) - the newest daily file is truncated
     back to its last complete row (fallback: append '\n'); after an unclean boot logs "last row saved before the power loss: <ts>".
   - `drivesToJson` adds `fats` (FAT copies) + `fatType`. Board: eMMC FAT32 ×2, flash FAT12 ×2. USB format patched to 2 FATs
     (`msc_host_vfs.c`). Portal: System "סיום ההפעלה הקודמת", file manager shows FAT copies, logger estimate shows data at risk.
   - Data at risk in a power cut = what is still in RAM (≈ flush interval). eMMC has no volatile cache enabled by IDF.
   - v2.3.0 was written on another PC from the v2.2.1 backup (branch without items 13-15); merged in v2.4.0 (item 18).

18. **v2.4.0: merge** (2026-12-16) of the two branches that both started from v2.2.1: v2.3.0 (items 16-17, from
   `D:\Backups\esp32S3_USB_2026-12-13_v2.3.0-pcflash`) + this repo (Super Mini env, advanced eMMC data, WiFi fix).
   No common base was available (D: was unplugged) - v2.3.0 files taken whole where only it changed them, our parts
   re-applied by hand: `LOG_MAX_BUF_KB` clamp in `data_logger.cpp`, `/api/emmc/extcsd` (registered before `/api/emmc`),
   EXT_CSD card in `index.html` (JS checked in headless Edge: no errors), `EVENT_LOG_FILE_MAX` + one TZ block in `main.cpp`.
   **Not built yet and not tested on hardware.** Repo made public (All Rights Reserved licence, user's choice).

## eMMC hardware insights (from tests with the user)
- v2.1.0 tested on hardware ✓: PC mode (eMMC as a USB drive in Windows) works very well; the user's reaction: "מדהים".
  The user first didn't find the page - the board serves the new page; a browser cache can hide it (Ctrl+F5 / `#pc`).
- Current wiring: all wires straight from the chip, **no 10k pull-ups**, VDDi with a ~5µF cap to GND only. Stable at 20MHz
  (internal ESP pull-ups ~45k via `SDMMC_SLOT_FLAG_INTERNAL_PULLUP` + the chip's internal DAT pull-ups are enough on 7cm wires).
- Advice given: OK for bench use and for the logger (tiny data rate, RAM buffer, retry + fallback). For the logger lower the clock
  to 5–10MHz for margin. For a permanent/unattended build add, in order of importance: VCC 0.1µF+4.7µF and VCCQ 0.1µF+2.2µF
  next to the chip, 10k pull-ups on CMD/DAT0, VDDi 1–2.2µF ceramic. Real logger risk = power loss mid-write (FAT corruption).
- Stability check: run the 32MB verify benchmark ("השוואה ובריאות") now and then; any verify error / "data corrupted" event
  = add the pull-ups and caps.
- `docs/eMMC-BGA153-ESP32.pdf`: the user's BGA-153 wiring guide (ball maps, minimum 8 balls, all power/GND balls).
  Checked and correct, but its GPIOs (CLK=14, CMD=15, DAT0=2) are for the **classic ESP32**. On this S3 we use
  **CLK=GPIO4, CMD=GPIO5, DAT0=GPIO6** (any pin is allowed on the S3; GPIO2 strapping issue doesn't apply).
- Debug lesson: 10s timeouts + DAT0 held low = chip unpowered (VDDi measured 0.2V). VCCQ is mandatory; VDDi gets only a cap.

## Backups
- **GitHub (public since v2.4.0, All Rights Reserved): `amir684/esp32s3-storage-portal`**, created 2026-12-11 with v2.2.2.
  Commits use `amir684@users.noreply.github.com` (local git config) - history was rewritten so the private email is not public. README.md is in English
  (user's choice) and was rewritten for the three drives and three envs. Build artifacts are in `.gitignore`
  (`managed_components/`, `.dummy/`, `sdkconfig.*`, `include/web_index_gz.h`).
- The project is backed up to an external drive (D:, earlier also E:) as a full copy without `.pio` (rebuilt by `pio run`).
  To continue on another PC: copy the folder, open it in VS Code with PlatformIO; CLAUDE.md carries the history.
- `D:\Backups\esp32S3_USB_2026-12-08` = v2.1 (before the flash-FAT work).
  `D:\Backups\esp32S3_USB_2026-12-08_v2.2.1-pcflash` = v2.2.1, two envs, + `firmware/firmware-v2.2.1-pcflash.bin`.
  `D:\Backups\esp32S3_USB_2026-12-13_v2.3.0-pcflash` = v2.3.0 (other PC), also copied to `Projects\esp32S3_USB_2026-12-13_v2.3.0-pcflash`.

## Current state
Everything works on hardware up to v1.1.0; eMMC tested on hardware with the (deleted) test env. v2.0.0 (unified USB+eMMC+flash) tested on hardware ✓. v2.1.0 (USB PC mode + WebDAV) tested on hardware ✓. v2.2.0 pcflash build (flash as FAT + 2-LUN PC mode) tested on hardware ✓ ("מעולה עובד"). The N16R8 board ran v2.3.0 pcflash (OTA 2026-12-13); the Super Mini runs v2.2.3. v2.4.0 (merge) is not built yet. `FW_VERSION` in `config.h`.

## Open ideas (not implemented)
- Drive power control (VBUS) through a MOSFET/load switch on a free GPIO (e.g. GPIO4): a "power cycle the drive" button in the portal,
  and turning the drive off when the logger isn't running.
- Adding external sensors (temperature/humidity/voltage) as extra logger columns.
- Translating README.md to Hebrew.

## Working with the user
- The user speaks Hebrew; reply in Hebrew.
- The user prefers being asked relevant questions before starting a large task.
- Upload: `pio run -t upload` (COM), or OTA from the portal: System → Firmware update → `C:\pio\s3usb\<env>\firmware.bin` (build_dir moved out of OneDrive in v2.2).
