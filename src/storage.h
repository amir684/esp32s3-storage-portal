#pragma once
// Unified access to the three storage options:
//   0 = USB flash drive  (FAT, USB host MSC)        at /usb
//   1 = eMMC chip         (FAT, SDMMC 1-bit)         at /emmc
//   2 = internal flash    (LittleFS partition, 9.9MB) at /flash
// Note: the precompiled ESP-IDF allows only 2 FatFs volumes, so the internal
// flash uses LittleFS (which is also the better choice for NOR flash).
#include <Arduino.h>
#include <ArduinoJson.h>
#include <FS.h>

namespace Storage {

enum Id : uint8_t { USB = 0, EMMC = 1, FLASH = 2, COUNT = 3, NONE = 0xFF };

void begin();   // mounts the internal flash, loads lifetime counters
void sample();  // call once per second: throughput, free space, counters

const char *key(uint8_t id);                 // "usb" / "emmc" / "flash"
bool parse(const String &k, uint8_t &id);    // "emmc" -> 1
const char *mountPoint(uint8_t id);
bool mounted(uint8_t id);
bool isFat(uint8_t id);
const char *fatDrive(uint8_t id);             // FatFs "N:" (FAT drives only)
fs::FS &fs(uint8_t id);
String realPath(uint8_t id, const String &p);  // "/a.txt" -> "/emmc/a.txt"
void space(uint8_t id, uint64_t &total, uint64_t &freeB);
void markDirty(uint8_t id);                    // free space must be refreshed
void noteIo(uint8_t id, bool write, uint32_t bytes);  // app-level I/O (internal flash has no driver hook)
bool removeRecursive(uint8_t id, const String &path);

float readKBs(uint8_t id);
float writeKBs(uint8_t id);
float usedPct(uint8_t id);

void refreshLedState();  // combined LED state from all drives
void saveCounters();     // persist lifetime write counters (also done every 10 min)

// ---- speed + integrity test (one drive or several in a row) ----
bool startSpeedTest(uint8_t mask, uint32_t sizeMB);  // mask bit = drive id
bool speedRunning();
void speedToJson(JsonObject o);

void drivesToJson(JsonArray a);  // summary, throughput and health of every drive
}  // namespace Storage
