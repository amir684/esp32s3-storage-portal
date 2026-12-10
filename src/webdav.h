#pragma once
// WebDAV server (class 1+2) on its own port so Windows / macOS / Linux can map
// the drives as a network drive:   http://esp-usb.local:8080/
//   /usb/...   /emmc/...   /flash/...   (only mounted drives are listed)
// Own minimal HTTP implementation: ESPAsyncWebServer rejects PROPFIND/MKCOL/...
// Each connection is served by its own task, so blocking file I/O never stalls
// the web portal.
#include <Arduino.h>
#include <ArduinoJson.h>

namespace WebDav {

void begin();             // reads enable flag from NVS, starts the listener
void setEnabled(bool en);  // saved in NVS, takes effect immediately
bool enabled();
void statusJson(JsonObject o);

}  // namespace WebDav
