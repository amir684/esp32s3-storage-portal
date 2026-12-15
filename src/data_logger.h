#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

// System metrics sampled once per second:
//  - kept in a PSRAM ring buffer (live charts in the portal)
//  - optionally logged as CSV rows to the USB drive through a RAM buffer:
//
//      sample (every sampleMs, own task) ──► RAM buffer (PSRAM) ──► drive (/logs/log_YYYY-MM-DD.csv)
//    The drive is the first *mounted* one in Config::order (e.g. eMMC, then USB,
//    then internal flash) - automatic fallback when the preferred drive is missing.
//                                     flushed when:  flushSec elapsed      (0 = write every sample)
//                                                    buffer >= flushKB     (0 = off)
//                                                    "write now" / eject / reboot / OTA
//    If the drive is missing the rows wait in RAM and are written as soon
//    as a drive is mounted again. When the buffer is full the oldest rows
//    are dropped (and counted).
namespace DataLogger {

struct Sample {
  uint32_t ts;      // epoch (or uptime if no NTP)
  float tempC;      // chip temperature
  uint32_t heapKB;  // free internal heap
  uint32_t psramKB; // free PSRAM
  int8_t rssi;
  float rKBs, wKBs;  // USB throughput
  float usedPct;     // usage % of the logger's target drive
  float bufKB;       // logger RAM buffer fill
  float eRd, eWr;    // eMMC throughput KB/s
  float fRd, fWr;    // internal flash throughput KB/s
};

struct Config {
  bool en;            // logging on/off
  uint32_t sampleMs;  // milliseconds between rows (row -> RAM), 10 .. 3,600,000
  uint32_t flushSec;  // seconds between RAM -> USB writes (0 = direct, every row)
  uint32_t flushKB;   // also write when the buffer reaches this size (0 = off)
  uint32_t maxKB;     // RAM buffer capacity
  uint8_t order[3];   // target drives by priority (Storage::Id, 0xFF = none)
  // space management on the target drive (only daily files /logs/log_YYYY-MM-DD.csv are ever deleted,
  // oldest first, never the newest one):
  uint8_t minFreePct;  // keep at least this % of the drive free (0 = never delete for space)
  uint16_t keepDays;   // delete daily files older than this (0 = keep forever)
};

void begin();
Sample tick();  // call once per second, returns the new sample

void sampleToJson(const Sample &s, JsonObject o);
void historyToJson(JsonArray arr, uint32_t maxPoints);

Config config();
void configure(const Config &c);
bool enabled();

bool flushNow(bool wait, uint32_t timeoutMs = 15000);  // RAM -> drive now
uint8_t target();                                        // drive the next flush goes to (Storage::NONE if none)
void cleanupNow();                                       // run space management on the target(s) now (async)
void clearBuffer();                                      // discard rows in RAM
String bufferTail(uint32_t rows);                        // last rows from RAM (counts as a RAM read)
void statusToJson(JsonObject o);                         // config + buffer statistics
}  // namespace DataLogger
