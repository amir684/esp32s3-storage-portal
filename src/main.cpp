// ============================================================================
//  ESP32-S3 Storage Portal - USB drive + eMMC + internal flash
//  - USB Host: flash drive on the native USB-OTG port (FAT/FAT32)       /usb
//  - eMMC BGA-153 chip on SDMMC 1-bit (FAT)                              /emmc
//  - internal flash LittleFS partition (~9.9MB)                         /flash
//  - Web portal (Hebrew RTL): dashboard, file manager for all drives, logger
//    with selectable target + fallback, speed/integrity benchmark, health, LED
//  - WS2812 status LED reacting to drive state and read/write activity
// ============================================================================
#include <Arduino.h>
#include "config.h"
#include "data_logger.h"
#include "emmc.h"
#include "storage.h"
#include "event_log.h"
#include "net.h"
#include "status_led.h"
#include "usb_drive.h"
#include "web_portal.h"
#include "pc_link.h"
#include "webdav.h"
#include "power_guard.h"

static const char *resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "CRASH (panic)";
    case ESP_RST_INT_WDT: return "CRASH (interrupt watchdog)";
    case ESP_RST_TASK_WDT: return "CRASH (task watchdog)";
    case ESP_RST_WDT: return "CRASH (watchdog)";
    case ESP_RST_DEEPSLEEP: return "deep sleep wake";
    case ESP_RST_BROWNOUT: return "BROWNOUT (power dip)";
    case ESP_RST_SDIO: return "SDIO";
    default: return "unknown";
  }
}

static void bootReport() {
  esp_reset_reason_t r = esp_reset_reason();
  bool bad = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
             r == ESP_RST_BROWNOUT;
  EventLog::add(bad ? 3 : 1, "=== BOOT v%s - reset reason: %s ===", FW_VERSION, resetReason());
}

// Once an hour: one line that shows the system is alive and whether anything went wrong.
static void hourlyReport() {
  static uint32_t lastErrR = 0, lastErrW = 0, lastDropped = 0, lastRows = 0;
  uint32_t er, ew;
  Emmc::ioErrors(er, ew);
  JsonDocument d;
  DataLogger::statusToJson(d.to<JsonObject>());
  uint32_t rows = d["rows"] | 0u, dropped = d["dropped"] | 0u;
  bool problem = er != lastErrR || ew != lastErrW || dropped != lastDropped || d["err"].is<const char *>() ||
                 d["full"].size() > 0;
  uint8_t drv;
  float freePct = -1;
  if (Storage::parse(d["lastDrv"] | "", drv) && Storage::mounted(drv)) freePct = 100.0f - Storage::usedPct(drv);
  EventLog::add(problem ? 2 : 1,
                "Hourly: up %luh, logger +%lu rows -> %s (%.0f%% free, %lu old logs deleted), dropped %lu, eMMC errors "
                "R%lu W%lu, heap %uKB, %.1fC%s%s",
                (unsigned long)(millis() / 3600000UL), (unsigned long)(rows - lastRows),
                (const char *)(d["lastDrv"] | "-"), freePct, (unsigned long)(d["cleanFiles"] | 0u),
                (unsigned long)dropped, (unsigned long)er, (unsigned long)ew,
                (unsigned)(ESP.getFreeHeap() / 1024), temperatureRead(), problem ? " - CHECK" : " - all OK",
                d["err"].is<const char *>() ? (const char *)d["err"] : "");
  lastErrR = er;
  lastErrW = ew;
  lastDropped = dropped;
  lastRows = rows;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println(F("=============================================="));
  Serial.println(F("   ESP32-S3 Storage Portal (USB / eMMC / flash)  v" FW_VERSION));
  Serial.println(F("=============================================="));
  Serial.printf("Chip %s rev%d, %d MHz, flash %u MB, PSRAM %u MB\n", ESP.getChipModel(), ESP.getChipRevision(),
                ESP.getCpuFreqMHz(), ESP.getFlashChipSize() >> 20, ESP.getPsramSize() >> 20);

  // Time zone before the first log line: after a software restart the clock is
  // still valid, and without this the log shows UTC until WiFi connects.
  setenv("TZ", TZ_INFO, 1);
  tzset();

  EventLog::begin();
  EventLog::add(0, "Booting firmware v%s", FW_VERSION);
  if (!psramFound()) EventLog::add(2, "PSRAM not found - check board_build.arduino.memory_type");

  StatusLed::begin();
  WebPortal::loadLedSettings();

  PcLink::loadMode();    // USB port: host (flash drive) or device (eMMC -> PC)
  Storage::begin();      // internal flash + lifetime counters
  // keep ok/warn/error events on the internal flash too (survive resets) - see bootReport()
  EventLog::persistTo(FLASH_MOUNT_POINT "/system/events.log", EVENT_LOG_FILE_MAX);
  bootReport();
  PowerGuard::begin();   // did the previous run end in an orderly way?
  UsbDrive::begin(!PcLink::usbPcMode());  // USB host + MSC driver (runs in its own tasks)
  Emmc::begin();         // eMMC worker: probe + mount (or raw open in PC mode)
  PcLink::begin();       // PC mode: USB mass storage once the eMMC answers
  DataLogger::begin();
  Net::begin();          // STA or setup AP (blocking up to STA_CONNECT_TIMEOUT)
  WebPortal::begin();
  WebDav::begin();       // network drive on DAV_PORT

  if (StatusLed::state() == StatusLed::State::BOOT) Storage::refreshLedState();
  EventLog::add(1, "Ready -> http://%s  or  http://%s.local", Net::ip().c_str(), HOSTNAME);
}

void loop() {
  static uint32_t lastTick = 0;
  uint32_t now = millis();

  Net::loop();
  WebPortal::loop();

  if (now - lastTick >= 1000) {
    lastTick = now;
    UsbDrive::sample();
    Storage::sample();
    DataLogger::Sample s = DataLogger::tick();
    WebPortal::broadcastTick(s);
    static uint32_t secs = 0;
    if (++secs % 3600 == 0) hourlyReport();
  }
  delay(5);
}
