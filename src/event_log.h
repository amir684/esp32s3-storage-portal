#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

// Small thread-safe ring buffer of system events shown in the portal.
// level: 0=info 1=ok 2=warn 3=error
namespace EventLog {
void begin();
void add(uint8_t level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void toJson(JsonArray arr);
uint32_t counter();  // increments on every new event (for change detection)

// Persistent copy: from now on every event of level >= 1 (ok/warn/error) is also
// appended to this text file (e.g. on the internal flash) by a background task,
// so problems are still there after a reset/brownout. Events already in RAM
// from this boot are written first. Rotates to <name>.old at maxBytes.
void persistTo(const char *path, uint32_t maxBytes = 512 * 1024);
const char *persistPath();  // "" if not enabled
uint32_t persistDropped();  // lines not saved (queue full / file system unavailable)

// Optional listener (the web portal pushes new events over WebSocket)
typedef void (*Listener)(uint8_t level, uint32_t ts, const char *msg);
void setListener(Listener l);
}  // namespace EventLog
