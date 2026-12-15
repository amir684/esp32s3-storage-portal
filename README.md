# ESP32-S3 Storage Portal 💾

![ESP32-S3](https://img.shields.io/badge/ESP32--S3-Arduino%203.1.3%20%2F%20IDF%205.3-E7352C)
![PlatformIO](https://img.shields.io/badge/PlatformIO-pioarduino-F5822A)
![Firmware](https://img.shields.io/badge/firmware-v2.4.0-2ea44f)
![License](https://img.shields.io/badge/license-All%20Rights%20Reserved-lightgrey)

A web portal that turns an ESP32-S3 into a small storage station. It manages three drives from one
browser page: a **USB flash drive** (USB Host), a bare **eMMC chip** (BGA-153, 1-bit SDMMC) and the
board's **internal flash**. It also logs data to them, exposes them to a PC, and drives an RGB LED
that shows what the storage is doing.

The portal UI is in Hebrew (RTL). It is embedded in the firmware, has no external dependencies and
works in access-point mode with no internet.

**Firmware version:** 2.4.0 · **Framework:** Arduino-ESP32 3.1.3 (ESP-IDF 5.3) on PlatformIO / pioarduino

---

## Contents

- [Features](#features)
- [Supported boards](#supported-boards)
- [Wiring](#wiring)
- [Build environments](#build-environments)
- [Flashing](#flashing)
- [First connection](#first-connection)
- [Portal pages](#portal-pages)
- [Access from a PC](#access-from-a-pc)
- [Data logger](#data-logger)
- [RGB LED](#rgb-led)
- [REST API](#rest-api)
- [Project structure](#project-structure)
- [Limitations](#limitations)
- [Troubleshooting](#troubleshooting)
- [Credits](#credits)
- [License](#license)

---

## Features

| Area | What you get |
|---|---|
| **Three drives, one UI** | USB flash drive at `/usb`, eMMC at `/emmc`, internal flash at `/flash`. Every file operation works on any of them, including copy and move between drives. |
| **File manager** | Browse, drag-and-drop upload with progress, download, rename, move, duplicate, multi-select delete, new folder/file, text editor (Ctrl+S), preview of images, video, audio, PDF and CSV, search across a whole drive, content analysis by file type. |
| **Dashboard** | Live status of all drives, throughput charts, temperature, RAM, RSSI, a live mirror of the LED, recent events. |
| **eMMC tools** | Chip identification (CID), health and wear from EXT_CSD, advanced EXT_CSD fields, full EXT_CSD dump, clock and pin selection from the portal, FAT32 format, sector-level error counters. |
| **Benchmark and health** | Write/read speed test with data verification on one drive or all of them, with a history kept in the browser. |
| **Data logger** | CSV logging from 10 ms to 1 hour per row, with a RAM buffer to reduce flash wear, automatic fallback between drives, and automatic deletion of the oldest daily files when a drive runs low on space. |
| **PC access** | The USB port can switch to device mode and show the eMMC (and, in one build, the internal flash) as USB drives in Windows. A WebDAV server gives network-drive access to all three drives. |
| **Stability logging** | Events are also written to a persistent log on the internal flash, with the reset reason on every boot and an hourly summary. |
| **Power-loss handling** | Detects at boot whether the previous run ended without an orderly shutdown (power cut, brownout, crash), repairs a half-written last CSV row, and formats drives with two FAT copies. |
| **Networking** | WiFi station with fallback to an access point and captive portal, mDNS (`esp-usb.local`), NTP (Israel time zone), OTA firmware update from the browser. |

---

## Supported boards

| | ESP32-S3-N16R8 (dual USB-C) | ESP32-S3 Super Mini |
|---|---|---|
| Chip | ESP32-S3, YD-ESP32-S3 style board | ESP32-S3FH4R2 |
| Flash / PSRAM | 16 MB QIO / 8 MB octal | 4 MB / 2 MB quad |
| USB ports | **COM** (CH343 UART) + **USB** (native OTG) | one USB-C (native OTG) |
| Upload and serial log | COM port | native USB in download mode; log on TX/RX pins |
| Internal flash drive | 9.9 MB | 640 KB |
| PlatformIO env | `esp32s3-usb-portal` or `esp32s3-usb-portal-pcflash` | `esp32s3-supermini` |

The native USB pins are fixed in hardware on the ESP32-S3: **GPIO19 = D-**, **GPIO20 = D+**.

---

## Wiring

### USB flash drive (host mode)

The ESP32 must supply 5 V to the drive.

**N16R8 board, onboard USB-C:** bridge the **IN-OUT** solder pad next to the RGB LED, and plug the
drive in through a USB-C to USB-A OTG adapter. On some board versions the **USB-OTG** pad on the
back must be bridged too. Once the pad is bridged the 5 V lines of both ports are joined, so power
the board from the COM port only.

**External USB-A socket (either board):**

| USB-A pin | Connect to |
|---|---|
| VBUS | 5V |
| D- | GPIO19 |
| D+ | GPIO20 |
| GND | GND |

Recommended at the socket: a 100–470 µF capacitor (prevents a brownout when a drive is plugged in),
a 500 mA PTC fuse, and a USBLC6-2SC6 for ESD protection. The onboard USB-C is wired in parallel to
GPIO19/20, so never connect two devices at once.

### eMMC chip (BGA-153, 1-bit mode)

| eMMC signal | ESP32-S3 pin (default) |
|---|---|
| CLK | GPIO4 |
| CMD | GPIO5 |
| DAT0 | GPIO6 |
| VCC and VCCQ | 3.3V |
| VSS / VSSQ | GND |
| VDDi | capacitor to GND only (1–2.2 µF) |

Pins and clock can be changed from the portal. The full ball map is in
[docs/eMMC-BGA153-ESP32.pdf](docs/eMMC-BGA153-ESP32.pdf) (its GPIO numbers are for the classic
ESP32; use the table above on the S3).

For a permanent build add, in order of importance: 0.1 µF + 4.7 µF on VCC and 0.1 µF + 2.2 µF on
VCCQ next to the chip, and 10 kΩ pull-ups on CMD and DAT0. Short bench wiring works without them at
20 MHz.

### RGB LED

WS2812 on **GPIO48**, GRB order. Change `LED_PIN` or `LED_COLOR_ORDER` in
[src/config.h](src/config.h) if your board differs.

---

## Build environments

All three environments build the same source code.

| Environment | Board | Internal flash | PC mode exports | Build time |
|---|---|---|---|---|
| `esp32s3-usb-portal` | N16R8 | LittleFS | eMMC | about 1 min |
| `esp32s3-usb-portal-pcflash` (default) | N16R8 | FAT on wear levelling | eMMC + internal flash | about 10 min the first time |
| `esp32s3-supermini` | Super Mini | LittleFS | eMMC | about 1 min |

The `pcflash` environment recompiles ESP-IDF, because the stock Arduino libraries allow only two FAT
volumes. Read [docs/BUILD-PCFLASH.md](docs/BUILD-PCFLASH.md) (Hebrew) before using it.

Things to know:

- The rebuilt libraries live in a PlatformIO package that is **shared between projects**. Building
  another environment, or another ESP32 project, resets it, and the next `pcflash` build takes
  10 minutes again.
- The two N16R8 builds use different file systems on the internal flash. The `pcflash` build
  converts LittleFS to FAT automatically. The standard build never erases a FAT flash; it reports
  an error instead.
- Build output goes to `C:/pio/s3usb/<env>/`, outside the project folder, to avoid the Windows
  260-character path limit and OneDrive file locks.

---

## Flashing

Use the PlatformIO core that ships with the VS Code extension
(`~/.platformio/penv/Scripts/pio`).

### N16R8 board

```
pio run -e esp32s3-usb-portal-pcflash -t upload     # through the COM port
pio device monitor                                   # 115200 baud
```

### Super Mini

The single USB-C port is also the host port for the flash drive, so the first upload needs download
mode:

1. Unplug the flash drive and connect the board to the PC.
2. Hold **BOOT**, tap **RESET**, release **BOOT**.
3. Run `pio run -e esp32s3-supermini -t upload`.
4. Tap **RESET**.

After that, update over the air. In normal use power the board through the **5V pin**. The serial
log is available only on the TX/RX pins (GPIO43/44, 115200 baud) with an external USB-UART adapter.

### OTA update

Portal → **System** → **Firmware update** → choose `C:\pio\s3usb\<env>\firmware.bin`.
OTA cannot change the partition table; a new partition layout needs one upload by cable.

The portal page is gzipped and embedded at build time (`web/index.html` →
`include/web_index_gz.h`), so no file system upload is needed.

---

## First connection

1. On first boot the board opens a WiFi access point named **`ESP32-USB-Portal`**, password
   `12345678`. The LED breathes purple.
2. Connect to it. The portal opens by itself, or browse to `http://192.168.4.1`.
3. Go to **System → WiFi**, pick your network and save.
4. After the reboot open **`http://esp-usb.local`**.

Two boards on the same network would both answer to `esp-usb.local`. Change `HOSTNAME` in
[src/config.h](src/config.h) on one of them, or use the IP address.

---

## Portal pages

| Page | Contents |
|---|---|
| 📊 Dashboard | Overview of all drives, live throughput, temperature / RAM / RSSI, LED mirror, recent events |
| 🔌 USB drive | Vendor, product, serial, VID:PID, label, file system, safe eject, remount, rescan, label change, FAT32 format, speed test, content analysis |
| 🧩 eMMC | Status, chip details, health and wear, advanced EXT_CSD data, speed test, clock and pin settings, wiring help, format |
| 🗂️ Files | File manager with a tab per drive and copy/move between drives |
| 🏁 Benchmark and health | Speed and verify test across all drives, health summary, history |
| 📈 Data logger | Settings, presets, live flow diagram (sample → RAM → drive), charts, old log files |
| 💻 PC access | USB port mode switch, WebDAV switch and status |
| 💡 RGB LED | Mode, brightness, colours for each activity type, effects |
| ⚙️ System | Hardware info, WiFi, OTA update, event log, persistent log, reboot |

### eMMC data

Read from the chip's CID and EXT_CSD registers, read-only:

- **Identification:** manufacturer, model, serial number, capacity, eMMC version, manufacturing
  date, firmware version, supported speed modes, boot and RPMB partition sizes.
- **Health:** wear estimate type A and B, pre-EOL (spare blocks) status, background operations
  status, exception events, vendor health report (raw hex).
- **Performance and settings:** cache size and state, erase unit, optimal write / read / trim
  sizes, command queue support, reliable write, TRIM / secure erase / sanitize support, write
  protection, RESET pin function, general-purpose and enhanced partitions.

The values are read when the chip is detected. **"קרא מחדש"** reads them again, and
**"EXT_CSD מלא"** downloads all 512 bytes as a hex dump.

---

## Access from a PC

### USB mode

The native USB port is either a **host** (flash drive) or a **device** (the board is a USB drive for
the PC), never both. The mode is chosen in the portal and applied with a reboot.

In PC mode the eMMC is opened as raw sectors and is not mounted on the ESP32, so only one side owns
the FAT volume. With the `pcflash` build the internal flash appears as a second drive on the same
cable. **Eject the drives in Windows before switching back to host mode.**

### WebDAV

A WebDAV server runs on port **8080** and works alongside everything else:

```
http://esp-usb.local:8080/usb
http://esp-usb.local:8080/emmc
http://esp-usb.local:8080/flash
```

Map it in Windows Explorer as a network drive. There is no authentication, the same as the portal.
Windows limits WebDAV downloads to 50 MB unless `FileSizeLimitInBytes` is raised in the registry.

---

## Data logger

- One row every **10 ms to 1 hour**. Rows carry date and time with milliseconds, uptime, free heap
  and PSRAM, temperature, RSSI, drive usage and read/write throughput of each drive.
- Rows go to a **RAM buffer** first and are written to the drive on a timer, at a size threshold,
  at 90 % full, on demand, and before eject, reboot or OTA. A "direct" mode writes every row
  immediately.
- A **priority list of target drives** (for example `emmc,usb,flash`) with automatic fallback to
  the next mounted drive. With no drive mounted, rows wait in RAM.
- One CSV file per day in `/logs`. New columns are appended at the end, so old files stay
  compatible.
- **Space management:** before each write the logger keeps a minimum free space on the target drive
  (default 10 %) and can keep only the last *N* days. It deletes only its own daily files, oldest
  first, never the newest one, and logs every deletion. A drive that is still full is skipped and
  the next drive in the list is used; if all are full, rows wait in RAM.
- **Power loss:** at boot the newest daily file is trimmed back to its last complete row. Data at
  risk in a power cut is what is still in the RAM buffer, so a shorter write interval means less
  loss. Settings are saved automatically as you change them.

---

## RGB LED

Automatic mode:

| Colour | Meaning |
|---|---|
| R → G → B on boot | LED test (if the order is wrong, change `LED_COLOR_ORDER`) |
| 🔵 blue breathing | waiting for a drive |
| 🟣 purple breathing | setup mode (access point) |
| 🟡 fast yellow pulse | drive detected, mounting |
| 🌈 rainbow spin | drive connected |
| 🟢 solid green | drive ready (optionally green → red by usage) |
| fast flicker | read or write activity |
| 🔴 red blinking | error or disconnect |

Read and write activity has its own configurable colour for each source: USB, eMMC, internal flash
and the logger RAM buffer. When several are active at once the LED cycles between them. Manual
colour, rainbow, effects and off are also available.

---

## REST API

Every file route takes `drv=usb|emmc|flash` (default `usb`). The live status is pushed over a
WebSocket at `/ws` once a second. The main routes (the full list is in
[src/web_portal.cpp](src/web_portal.cpp)):

| Route | Purpose |
|---|---|
| `GET /api/drives` | All drives with space, state and health |
| `POST /api/copy` | Copy or move (`move=1`), also between drives (`todrv`) |
| `POST /api/speedtest` | `drv=usb\|emmc\|flash\|all`, `mb=` test size |
| `POST /api/rescan` | Rescan the USB host port |
| `POST /api/emmc` | `c=probe\|mount\|unmount\|enable\|freq\|pins\|format` (`confirm=FORMAT`) |
| `GET /api/emmc/extcsd` | Hex dump of the EXT_CSD register |
| `POST /api/logger` | Logger settings: `en`, `intms`, `flush`, `flushkb`, `maxkb`, `order`, `minfree`, `keepdays` |
| `POST /api/logger/flush` · `/clear` · `/cleanup` | Write the RAM buffer now, clear it, or run space management now |
| `GET /api/logger/buffer?n=` | Tail of the RAM buffer |
| `POST /api/usbmode` | `m=pc\|host`, saves and reboots |
| `POST /api/dav` | `en=` WebDAV on or off |
| `POST /api/wifi` · `/api/wifi/forget` | Save WiFi credentials, or forget them (both reboot) |

---

## Project structure

```
src/main.cpp           setup/loop and the 1 Hz tick
src/config.h           pins, AP name, time zone, limits, firmware version
src/usb_drive.*        USB Host + MSC: detection, mount, eject, format, label, recovery
src/emmc.*             eMMC over SDMMC: probe, mount, EXT_CSD, format, raw sectors for PC mode
src/flash_disk.*       internal flash: LittleFS or FAT on wear levelling, migration
src/storage.*          one layer over the three drives: paths, space, health, speed test
src/pc_link.*          USB port mode: host, or USB drive(s) for the PC
src/webdav.*           WebDAV server on port 8080
src/file_ops.*         fast listing, analysis and search in a background task
src/data_logger.*      history, RAM buffer and CSV writer
src/status_led.*       LED state machine and effects
src/web_portal.*       REST API, WebSocket, upload/download, OTA, captive portal
src/net.*              WiFi STA/AP, mDNS, NTP
src/event_log.*        event ring buffer and persistent log
src/power_guard.*      orderly-shutdown flag: detects power loss or a crash at the next boot
web/index.html         the portal (single page, embedded at build time)
lib/usb_host_msc/      Espressif USB Host MSC driver v1.1.3, patched
scripts/               build scripts (web embedding, TinyUSB paths)
docs/                  pcflash build guide, eMMC BGA-153 wiring guide
firmware/              ready-made firmware files for OTA
partitions_*.csv       partition tables (16 MB and 4 MB)
CLAUDE.md              full development history and design decisions
```

### Partition tables

| Table | App slots (OTA) | Internal flash drive |
|---|---|---|
| `partitions_16MB_flashfs.csv` | 2 × 3 MB | 9.9 MB |
| `partitions_4MB_supermini.csv` | 2 × 1.625 MB | 640 KB |

### Changes to the Espressif MSC driver

- A weak hook, `usb_msc_activity_hook`, on every sector transfer (LED and throughput).
- `format_device` (with two FAT copies), `get_label`, `set_label`, `get_fs_type` and `get_drive` helpers.
- `msc_host_scan_connected()`: reports a drive that was already plugged in at boot.
- Device teardown retries the release and always finishes, so the port accepts a new drive after an
  unclean disconnect.

---

## Limitations

- **FAT and FAT32 only.** exFAT is disabled in the precompiled Arduino build. Drives larger than
  32 GB usually ship as exFAT; format them from the portal.
- The ESP32-S3 is USB **Full-Speed** (12 Mbit/s): roughly 0.8–1.2 MB/s on a flash drive.
- eMMC in 1-bit mode, measured: about 1.1 MB/s at 10 MHz, 2.2 MB/s at 20 MHz, 3.6 MB/s write and
  4.3 MB/s read at 40 MHz.
- One USB drive at a time, no hub support.
- No authentication on the portal or on WebDAV. Use it on a trusted network.
- Super Mini: the flash speed test needs more than 1 MB free, so it does not run on the 640 KB
  internal flash.
- Writing to the internal flash through PC mode is slow (about 50–100 KB/s).

---

## Troubleshooting

| Symptom | What to check |
|---|---|
| First build fails with `ModuleNotFoundError: SCons.Tool.FortranCommon` | Run the build again. |
| `CMAKE_C_COMPILER not set` | An old PlatformIO core is on the PATH. Use `~/.platformio/penv/Scripts/pio`. |
| Builds collide or fail randomly | VS Code starts its own build when `platformio.ini` is saved. Wait for it to finish. |
| The drive gets no power | Check 5 V at the socket and the IN-OUT pad. |
| A drive plugged in at boot is not detected | It is retried automatically; otherwise press "Rescan USB". |
| eMMC: timeouts and DAT0 stuck low | The chip is not powered. VCCQ is mandatory; VDDi gets only a capacitor. |
| eMMC verify errors or "data corrupted" events | Lower the clock, then add the pull-ups and decoupling capacitors. |
| A new portal page does not appear after an update | Browser cache. Press Ctrl+F5. |
| "PSRAM not found" in the event log | The `memory_type` in `platformio.ini` does not match the board. |

---

## Credits

- USB Host MSC driver: Espressif `usb_host_msc` v1.1.3 (Apache-2.0), patched as listed above.
- [ESPAsyncWebServer](https://github.com/ESP32Async/ESPAsyncWebServer) 3.7.4 and
  [AsyncTCP](https://github.com/ESP32Async/AsyncTCP) 3.3.8.
- [ArduinoJson](https://arduinojson.org) 7.3.1.
- [pioarduino](https://github.com/pioarduino/platform-espressif32) platform 53.03.13.

---

## License

Copyright © 2026 amir684. **All rights reserved.**

The source code is published for viewing only. You may not copy, modify, distribute, or use it,
in whole or in part, in any project, commercial or not, without prior written permission from the
author. See [LICENSE](LICENSE).

Exception: the third-party code in [lib/usb_host_msc/](lib/usb_host_msc/) remains under its own
Apache-2.0 licence ([LICENCE](lib/usb_host_msc/LICENCE)).
