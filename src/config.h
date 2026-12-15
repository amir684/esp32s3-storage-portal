#pragma once
// ============================================================================
//  Global configuration - change here
// ============================================================================

// ---- WS2812 RGB LED on the board ----
#ifndef LED_PIN                          // can be overridden per env with -DLED_PIN=..
#define LED_PIN              48          // YD-ESP32-S3 / N16R8 boards (some use 38)
#endif
#define LED_COLOR_ORDER      LED_COLOR_ORDER_GRB   // if colors look swapped try _RGB
#define LED_DEFAULT_BRIGHT   60          // 0..255

// ---- USB drive mount ----
#define USB_MOUNT_POINT      "/usb"
#define USB_MAX_OPEN_FILES   8

// ---- eMMC (BGA-153, 1-bit SDMMC) - pins can be changed from the portal ----
#define EMMC_MOUNT_POINT     "/emmc"
#define EMMC_DEF_CLK         4
#define EMMC_DEF_CMD         5           // + 10k pull-up to 3.3V
#define EMMC_DEF_D0          6           // + 10k pull-up to 3.3V
#define EMMC_DEF_FREQ_KHZ    20000       // verified error-free up to 40 MHz with 7cm wires

// ---- internal flash (LittleFS partition "littlefs", ~9.9MB) ----
#define FLASH_MOUNT_POINT    "/flash"
#define FLASH_PART_LABEL     "littlefs"
#define FLASH_ENDURANCE      100000      // erase cycles per sector (typical NOR flash)
#define DAV_PORT             8080        // WebDAV network drive: http://esp-usb.local:8080/

// ---- WiFi ----
#define HOSTNAME             "esp-usb"                 // -> http://esp-usb.local
#define AP_SSID              "ESP32-USB-Portal"
#define AP_PASS              "12345678"                // min 8 chars, "" = open
#define STA_CONNECT_TIMEOUT  25000                     // ms before falling back to AP
#define TZ_INFO              "IST-2IDT,M3.4.4/26,M10.5.0"   // Israel

// ---- Data logger ----
#define LOG_DIR              "/logs"                   // on the USB drive
#define LOG_DEFAULT_INTERVAL 10                        // seconds
#define HISTORY_POINTS       600                       // live history kept in PSRAM (1/sec = 10 min)
#ifndef LOG_MAX_BUF_KB                                 // largest RAM buffer the portal may set
#define LOG_MAX_BUF_KB       4096                      // (8MB PSRAM; small boards override per env)
#endif

// ---- Misc ----
#define FW_VERSION "2.4.0"
#define EVENT_LOG_SIZE       60
#ifndef EVENT_LOG_FILE_MAX                             // events.log rotates to .old at this size,
#define EVENT_LOG_FILE_MAX   (512 * 1024)              // so it needs 2x this on the internal flash
#endif
