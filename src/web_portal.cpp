#include "web_portal.h"
#include "config.h"
#include "event_log.h"
#include "file_ops.h"
#include "net.h"
#include "status_led.h"
#include "usb_drive.h"
#include "storage.h"
#include "emmc.h"
#include "pc_link.h"
#include "webdav.h"
#include "power_guard.h"
#include "web_index_gz.h"

#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <Update.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_chip_info.h>
#include <sys/stat.h>
#include <unistd.h>

namespace WebPortal {

static AsyncWebServer s_server(80);
static AsyncWebSocket s_ws("/ws");
static volatile bool s_rebootAt = false;
static uint32_t s_rebootMs = 0;

// ---------------------------------------------------------------------------
//  helpers
// ---------------------------------------------------------------------------
static String param(AsyncWebServerRequest *r, const char *name, const String &def = "") {
  if (r->hasParam(name, true)) return r->getParam(name, true)->value();
  if (r->hasParam(name)) return r->getParam(name)->value();
  return def;
}

static void sendJson(AsyncWebServerRequest *r, JsonDocument &doc, int code = 200) {
  String out;
  serializeJson(doc, out);
  AsyncWebServerResponse *res = r->beginResponse(code, "application/json", out);
  res->addHeader("Cache-Control", "no-store");
  r->send(res);
}

static void ok(AsyncWebServerRequest *r, const char *msg = "ok") {
  JsonDocument d;
  d["ok"] = true;
  d["msg"] = msg;
  sendJson(r, d);
}

static void fail(AsyncWebServerRequest *r, const String &msg, int code = 400) {
  JsonDocument d;
  d["ok"] = false;
  d["error"] = msg;
  sendJson(r, d, code);
}

// drive from the "drv" parameter (usb / emmc / flash, default usb) - must be mounted
static bool getDrive(AsyncWebServerRequest *r, uint8_t &id, const char *name = "drv") {
  if (!Storage::parse(param(r, name, "usb"), id)) {
    fail(r, "unknown drive");
    return false;
  }
  if (Storage::mounted(id)) return true;
  fail(r, String(Storage::key(id)) + " is not mounted", 503);
  return false;
}

static bool getPath(AsyncWebServerRequest *r, const char *name, String &out) {
  out = FileOps::normPath(param(r, name, "/"));
  if (!FileOps::safePath(out)) {
    fail(r, "invalid path");
    return false;
  }
  return true;
}

static String hexColor(uint32_t c) {
  char b[8];
  snprintf(b, sizeof(b), "#%06lx", (unsigned long)(c & 0xFFFFFF));
  return b;
}

static const char *resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP: return "deep-sleep";
    case ESP_RST_EXT: return "external";
    default: return "other";
  }
}

// ---------------------------------------------------------------------------
//  LED settings persistence
// ---------------------------------------------------------------------------
void loadLedSettings() {
  Preferences p;
  p.begin("led", true);
  StatusLed::setMode((StatusLed::Mode)p.getUChar("mode", 0));
  uint32_t c = p.getUInt("color", 0x00FF60);
  StatusLed::setManualColor(c >> 16, c >> 8, c);
  StatusLed::setBrightness(p.getUChar("bright", LED_DEFAULT_BRIGHT));
  StatusLed::setUsageColor(p.getBool("usage", false));
  StatusLed::setShowRam(p.getBool("showram", true));
  static const char *keys[StatusLed::ACT_COUNT] = {"c_ur", "c_uw", "c_rr", "c_rw", "c_er", "c_ew", "c_fr", "c_fw"};
  for (int i = 0; i < StatusLed::ACT_COUNT; i++)
    if (p.isKey(keys[i])) StatusLed::setActColor((StatusLed::Act)i, p.getUInt(keys[i]));
  p.end();
}

static const char *ACT_KEYS[StatusLed::ACT_COUNT] = {"c_ur", "c_uw", "c_rr", "c_rw", "c_er", "c_ew", "c_fr", "c_fw"};

static void saveLedSettings() {
  Preferences p;
  p.begin("led", false);
  p.putUChar("mode", (uint8_t)StatusLed::mode());
  p.putUInt("color", StatusLed::manualColor());
  p.putUChar("bright", StatusLed::brightness());
  p.putBool("usage", StatusLed::usageColor());
  p.putBool("showram", StatusLed::showRam());
  for (int i = 0; i < StatusLed::ACT_COUNT; i++) p.putUInt(ACT_KEYS[i], StatusLed::actColor((StatusLed::Act)i));
  p.end();
}

// ---------------------------------------------------------------------------
//  JSON builders
// ---------------------------------------------------------------------------
static void usbToJson(JsonObject u) {
  UsbDrive::Info i = UsbDrive::info();
  UsbDrive::Stats st = UsbDrive::stats();
  u["status"] = UsbDrive::statusName(i.status);
  u["mounted"] = UsbDrive::mounted();
  if (i.error[0]) u["error"] = i.error;
  if (i.status != UsbDrive::Status::NO_DEVICE) {
    char vp[16];
    snprintf(vp, sizeof(vp), "%04X:%04X", i.vid, i.pid);
    u["vidpid"] = vp;
    u["vendor"] = i.manufacturer;
    u["product"] = i.product;
    u["serial"] = i.serial;
    u["label"] = i.label;
    u["fs"] = i.fsType;
    u["sectors"] = i.sectorCount;
    u["sectorSize"] = i.sectorSize;
    u["capacity"] = i.capacity;
    u["total"] = i.total;
    u["free"] = i.freeBytes;
    u["since"] = i.connectedAt ? (millis() - i.connectedAt) / 1000 : 0;
  }
  u["mounts"] = i.mountCount;
  u["rdTotal"] = st.readBytes;
  u["wrTotal"] = st.writeBytes;
  u["rdOps"] = st.readOps;
  u["wrOps"] = st.writeOps;
}

static void ledToJson(JsonObject o) {
  o["mode"] = StatusLed::modeName();
  o["state"] = StatusLed::stateName();
  o["color"] = hexColor(StatusLed::manualColor());
  o["now"] = hexColor(StatusLed::currentColor());
  o["bright"] = StatusLed::brightness();
  o["usage"] = StatusLed::usageColor();
  o["pin"] = LED_PIN;
  o["showram"] = StatusLed::showRam();
  JsonObject a = o["act"].to<JsonObject>();
  for (int i = 0; i < StatusLed::ACT_COUNT; i++) a[ACT_KEYS[i]] = hexColor(StatusLed::actColor((StatusLed::Act)i));
}

static void statusJson(JsonDocument &d) {
  JsonObject dev = d["device"].to<JsonObject>();
  esp_chip_info_t ci;
  esp_chip_info(&ci);
  dev["chip"] = ESP.getChipModel();
  dev["rev"] = ci.revision;
  dev["cores"] = ci.cores;
  dev["mhz"] = ESP.getCpuFreqMHz();
  dev["flash"] = ESP.getFlashChipSize();
  dev["psram"] = ESP.getPsramSize();
  dev["heapTotal"] = ESP.getHeapSize();
  dev["heapFree"] = ESP.getFreeHeap();
  dev["heapMin"] = ESP.getMinFreeHeap();
  dev["psramFree"] = ESP.getFreePsram();
  dev["sketch"] = ESP.getSketchSize();
  dev["sketchFree"] = ESP.getFreeSketchSpace();
  dev["idf"] = esp_get_idf_version();
  dev["arduino"] = String(ESP_ARDUINO_VERSION_MAJOR) + "." + ESP_ARDUINO_VERSION_MINOR + "." + ESP_ARDUINO_VERSION_PATCH;
  dev["fw"] = FW_VERSION;
  dev["built"] = __DATE__ " " __TIME__;
  dev["uptime"] = millis() / 1000;
  dev["reset"] = resetReason();
  dev["lastEnd"] = PowerGuard::lastEnd();  // how the previous run ended (clean / power loss / crash ...)
  dev["unclean"] = PowerGuard::uncleanBoot();
  dev["temp"] = temperatureRead();
  dev["mac"] = WiFi.macAddress();
  dev["host"] = HOSTNAME;

  JsonObject w = d["wifi"].to<JsonObject>();
  w["ap"] = Net::apMode();
  w["sta"] = Net::staConnected();
  w["ssid"] = Net::ssid();
  w["saved"] = Net::savedSsid();
  w["ip"] = Net::ip();
  w["rssi"] = Net::rssi();
  w["ch"] = WiFi.channel();
  w["time"] = Net::timeSynced();
  w["clients"] = s_ws.count();

  usbToJson(d["usb"].to<JsonObject>());
  ledToJson(d["led"].to<JsonObject>());
  Storage::speedToJson(d["speed"].to<JsonObject>());
  Storage::drivesToJson(d["drives"].to<JsonArray>());
  Emmc::statusJson(d["emmc"].to<JsonObject>());
  JsonObject pc = d["pc"].to<JsonObject>();
  PcLink::statusJson(pc["usb"].to<JsonObject>());
  WebDav::statusJson(pc["dav"].to<JsonObject>());

  DataLogger::statusToJson(d["logger"].to<JsonObject>());
  d["evc"] = EventLog::counter();
}

// ---------------------------------------------------------------------------
//  Upload context (stored in request->_tempObject, freed by the library)
// ---------------------------------------------------------------------------
struct UploadCtx {
  FILE *f;
  bool error;
  uint8_t drv;
  uint32_t bytes;
  uint32_t t0;
  char path[256];
};

static void onUploadChunk(AsyncWebServerRequest *r, const String &filename, size_t index, uint8_t *data, size_t len,
                          bool final) {
  UploadCtx *ctx = (UploadCtx *)r->_tempObject;
  if (index == 0) {
    ctx = (UploadCtx *)calloc(1, sizeof(UploadCtx));
    r->_tempObject = ctx;
    if (!ctx) return;
    ctx->t0 = millis();
    String dir = FileOps::normPath(param(r, "dir", "/"));
    if (!Storage::parse(param(r, "drv", "usb"), ctx->drv)) ctx->drv = Storage::USB;
    String name = filename;
    name.replace("/", "_");
    name.replace("\\", "_");
    String path = (dir == "/" ? "" : dir) + "/" + name;
    strlcpy(ctx->path, path.c_str(), sizeof(ctx->path));
    if (!Storage::mounted(ctx->drv) || !FileOps::safePath(dir) || !name.length() || name == "..") {
      ctx->error = true;
      return;
    }
    ctx->f = fopen(Storage::realPath(ctx->drv, path).c_str(), "wb");
    if (!ctx->f) ctx->error = true;
  }
  if (!ctx || ctx->error || !ctx->f) return;
  if (len && fwrite(data, 1, len, ctx->f) != len) {
    ctx->error = true;
    fclose(ctx->f);
    ctx->f = nullptr;
    unlink(Storage::realPath(ctx->drv, ctx->path).c_str());
    return;
  }
  ctx->bytes += len;
  Storage::noteIo(ctx->drv, true, len);
  if (final) {
    fclose(ctx->f);
    ctx->f = nullptr;
    float s = (millis() - ctx->t0) / 1000.0f;
    EventLog::add(1, "Uploaded %s:%s (%.1f KB, %.0f KB/s)", Storage::key(ctx->drv), ctx->path, ctx->bytes / 1024.0f,
                  ctx->bytes / 1024.0f / (s > 0 ? s : 0.001f));
    Storage::markDirty(ctx->drv);
  }
}

static void onUploadDone(AsyncWebServerRequest *r) {
  UploadCtx *ctx = (UploadCtx *)r->_tempObject;
  if (!ctx) return fail(r, "no file");
  if (ctx->f) {  // connection ended without "final"
    fclose(ctx->f);
    ctx->f = nullptr;
  }
  if (ctx->error) return fail(r, String("upload failed: ") + ctx->path, 500);
  ok(r, "uploaded");
}

// ---------------------------------------------------------------------------
//  Routes
// ---------------------------------------------------------------------------
static void routes() {
  // ---- the single page app ----
  s_server.on("/", HTTP_GET, [](AsyncWebServerRequest *r) {
    AsyncWebServerResponse *res = r->beginResponse(200, "text/html", WEB_INDEX_GZ, WEB_INDEX_GZ_LEN);
    res->addHeader("Content-Encoding", "gzip");
    res->addHeader("Cache-Control", "no-cache");
    r->send(res);
  });

  // ---- status / history / events ----
  s_server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument d;
    statusJson(d);
    sendJson(r, d);
  });
  s_server.on("/api/history", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument d;
    DataLogger::historyToJson(d["h"].to<JsonArray>(), param(r, "n", "600").toInt());
    sendJson(r, d);
  });
  s_server.on("/api/events", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument d;
    EventLog::toJson(d["events"].to<JsonArray>());
    d["evc"] = EventLog::counter();
    sendJson(r, d);
  });

  // ---- file manager (all routes take drv=usb|emmc|flash, default usb) ----
  s_server.on("/api/list", HTTP_GET, [](AsyncWebServerRequest *r) {
    uint8_t drv;
    String path, err;
    if (!getDrive(r, drv) || !getPath(r, "path", path)) return;
    JsonDocument d;
    if (!FileOps::list(drv, path, d, err)) return fail(r, err, 404);
    sendJson(r, d);
  });

  s_server.on("/api/file", HTTP_GET, [](AsyncWebServerRequest *r) {
    uint8_t drv;
    String path;
    if (!getDrive(r, drv) || !getPath(r, "path", path)) return;
    bool dl = param(r, "dl", "0") == "1";
    if (!Storage::fs(drv).exists(path)) return fail(r, "not found", 404);
    String ct = param(r, "ct", "");
    AsyncWebServerResponse *res = r->beginResponse(Storage::fs(drv), path, ct, dl);
    res->addHeader("Cache-Control", "no-store");
    r->send(res);
  });

  s_server.on("/api/upload", HTTP_POST, onUploadDone, onUploadChunk);

  s_server.on("/api/mkdir", HTTP_POST, [](AsyncWebServerRequest *r) {
    uint8_t drv;
    String path;
    if (!getDrive(r, drv) || !getPath(r, "path", path)) return;
    if (mkdir(Storage::realPath(drv, path).c_str(), 0775) != 0) return fail(r, "mkdir failed (exists?)");
    EventLog::add(0, "Folder created: %s:%s", Storage::key(drv), path.c_str());
    ok(r);
  });

  s_server.on("/api/delete", HTTP_POST, [](AsyncWebServerRequest *r) {
    uint8_t drv;
    String path;
    if (!getDrive(r, drv) || !getPath(r, "path", path)) return;
    if (path == "/") return fail(r, "refusing to delete root");
    if (!Storage::removeRecursive(drv, path)) return fail(r, "delete failed", 500);
    EventLog::add(2, "Deleted: %s:%s", Storage::key(drv), path.c_str());
    ok(r);
  });

  s_server.on("/api/rename", HTTP_POST, [](AsyncWebServerRequest *r) {
    uint8_t drv;
    String from, to;
    if (!getDrive(r, drv) || !getPath(r, "from", from) || !getPath(r, "to", to)) return;
    if (rename(Storage::realPath(drv, from).c_str(), Storage::realPath(drv, to).c_str()) != 0)
      return fail(r, "rename failed (target exists?)");
    EventLog::add(0, "Renamed: %s:%s -> %s", Storage::key(drv), from.c_str(), to.c_str());
    ok(r);
  });

  // copy a file - also between drives (todrv), move = copy + delete source
  s_server.on("/api/copy", HTTP_POST, [](AsyncWebServerRequest *r) {
    uint8_t drv, to_drv;
    String from, to;
    if (!getDrive(r, drv)) return;
    if (!getDrive(r, to_drv, param(r, "todrv").length() ? "todrv" : "drv")) return;
    if (!getPath(r, "from", from) || !getPath(r, "to", to)) return;
    bool move = param(r, "move", "0") == "1";
    FILE *a = fopen(Storage::realPath(drv, from).c_str(), "rb");
    if (!a) return fail(r, "source not found", 404);
    FILE *b = fopen(Storage::realPath(to_drv, to).c_str(), "wb");
    if (!b) {
      fclose(a);
      return fail(r, "cannot create target");
    }
    const size_t CH = 16384;
    uint8_t *buf = (uint8_t *)malloc(CH);
    size_t n;
    uint32_t t0 = millis(), total = 0;
    bool good = buf != nullptr;
    while (good && (n = fread(buf, 1, CH, a)) > 0) {
      if (fwrite(buf, 1, n, b) != n) good = false;
      total += n;
      Storage::noteIo(drv, false, n);
      Storage::noteIo(to_drv, true, n);
    }
    free(buf);
    fclose(a);
    fclose(b);
    if (!good) {
      unlink(Storage::realPath(to_drv, to).c_str());
      return fail(r, "copy failed (target full?)", 500);
    }
    if (move) unlink(Storage::realPath(drv, from).c_str());
    float s = (millis() - t0) / 1000.0f;
    EventLog::add(1, "%s %s:%s -> %s:%s (%.1f KB, %.0f KB/s)", move ? "Moved" : "Copied", Storage::key(drv),
                  from.c_str(), Storage::key(to_drv), to.c_str(), total / 1024.0f, total / 1024.0f / (s > 0 ? s : 0.001f));
    Storage::markDirty(drv);
    Storage::markDirty(to_drv);
    ok(r);
  });

  // ---- background jobs ----
  s_server.on("/api/analyze", HTTP_POST, [](AsyncWebServerRequest *r) {
    uint8_t drv;
    if (!getDrive(r, drv)) return;
    if (!FileOps::startAnalyze(drv)) return fail(r, "busy");
    ok(r);
  });
  s_server.on("/api/search", HTTP_POST, [](AsyncWebServerRequest *r) {
    uint8_t drv;
    if (!getDrive(r, drv)) return;
    if (!FileOps::startSearch(drv, param(r, "q"))) return fail(r, "busy or empty query");
    ok(r);
  });
  s_server.on("/api/job", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument d;
    FileOps::jobToJson(d);
    sendJson(r, d);
  });

  // ---- drives overview + speed test on one drive or all ----
  s_server.on("/api/drives", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument d;
    Storage::drivesToJson(d["drives"].to<JsonArray>());
    Storage::speedToJson(d["speed"].to<JsonObject>());
    sendJson(r, d);
  });
  s_server.on("/api/speedtest", HTTP_POST, [](AsyncWebServerRequest *r) {
    String dv = param(r, "drv", "usb");
    uint8_t mask = 0, id;
    if (dv == "all") {
      for (uint8_t i = 0; i < Storage::COUNT; i++)
        if (Storage::mounted(i)) mask |= 1 << i;
    } else if (Storage::parse(dv, id) && Storage::mounted(id)) {
      mask = 1 << id;
    }
    if (!mask) return fail(r, "no mounted drive to test", 503);
    if (!Storage::startSpeedTest(mask, param(r, "mb", "16").toInt())) return fail(r, "a speed test is already running");
    ok(r);
  });

  // ---- eMMC ----
  // full EXT_CSD register as a hex dump (the copy from the last probe - nothing is sent to the chip)
  // (registered before "/api/emmc": sub-routes must come before their parent route, see /api/logger)
  s_server.on("/api/emmc/extcsd", HTTP_GET, [](AsyncWebServerRequest *r) {
    uint8_t x[512];
    if (!Emmc::extCsd(x)) return fail(r, "no EXT_CSD - the chip was not detected", 503);
    String s;
    s.reserve(3000);
    s += "EXT_CSD of ";
    s += Emmc::chipName();
    s += " (512 bytes, offsets in decimal, JEDEC eMMC byte index)\r\n\r\n";
    char t[8];
    for (int o = 0; o < 512; o += 16) {
      snprintf(t, sizeof(t), "%3d: ", o);
      s += t;
      for (int k = 0; k < 16; k++) {
        snprintf(t, sizeof(t), "%02X ", x[o + k]);
        s += t;
        if (k == 7) s += ' ';
      }
      s += ' ';
      for (int k = 0; k < 16; k++) s += (x[o + k] >= 0x20 && x[o + k] < 0x7F) ? (char)x[o + k] : '.';
      s += "\r\n";
    }
    AsyncWebServerResponse *res = r->beginResponse(200, "text/plain", s);
    res->addHeader("Content-Disposition", "attachment; filename=\"emmc_ext_csd.txt\"");
    res->addHeader("Cache-Control", "no-store");
    r->send(res);
  });

  s_server.on("/api/emmc", HTTP_POST, [](AsyncWebServerRequest *r) {
    String c = param(r, "c");
    Emmc::Job j = Emmc::J_NONE;
    int a = 0, b = 0, cc = 0;
    if (c == "probe") j = Emmc::J_PROBE;
    else if (c == "mount") j = Emmc::J_MOUNT;
    else if (c == "unmount") j = Emmc::J_UNMOUNT;
    else if (c == "enable") {
      j = Emmc::J_ENABLE;
      a = param(r, "v") == "1";
    } else if (c == "freq") {
      a = param(r, "v").toInt();
      if (a < 400 || a > 52000) return fail(r, "invalid clock");
      j = Emmc::J_FREQ;
    } else if (c == "pins") {
      a = param(r, "clk").toInt();
      b = param(r, "cmd").toInt();
      cc = param(r, "d0").toInt();
      if (!Emmc::validPin(a) || !Emmc::validPin(b) || !Emmc::validPin(cc) || a == b || a == cc || b == cc)
        return fail(r, "pin not allowed or duplicated (allowed: 1, 2, 4-18, 21, 38-42, 47)");
      j = Emmc::J_PINS;
    } else if (c == "format") {
      if (param(r, "confirm") != "FORMAT") return fail(r, "confirmation text must be FORMAT");
      j = Emmc::J_FORMAT;
    }
    if (j == Emmc::J_NONE) return fail(r, "unknown command");
    // anything that takes the eMMC away: save the logger's RAM rows first
    if ((j == Emmc::J_UNMOUNT || j == Emmc::J_FORMAT || j == Emmc::J_PINS || j == Emmc::J_FREQ ||
         (j == Emmc::J_ENABLE && !a)) &&
        DataLogger::target() == Storage::EMMC)
      DataLogger::flushNow(true, 10000);
    if (!Emmc::post(j, a, b, cc)) return fail(r, "the eMMC is busy - try again", 409);
    ok(r);
  });

  // ---- PC access ----
  // m=pc: the USB port becomes a USB drive (eMMC) after reboot; m=host: back to flash-drive host
  s_server.on("/api/usbmode", HTTP_POST, [](AsyncWebServerRequest *r) {
    String m = param(r, "m");
    if (m != "pc" && m != "host") return fail(r, "m must be pc or host");
    bool pc = m == "pc";
    if (pc == PcLink::usbPcMode()) return fail(r, "already in this mode");
    if (DataLogger::target() != Storage::NONE) DataLogger::flushNow(true, 10000);
    if (pc && UsbDrive::mounted()) UsbDrive::requestEject();
    PcLink::requestMode(pc);
    ok(r, "rebooting");
    s_rebootMs = millis();
    s_rebootAt = true;
  });
  s_server.on("/api/dav", HTTP_POST, [](AsyncWebServerRequest *r) {
    WebDav::setEnabled(param(r, "en") == "1");
    ok(r);
  });

  // ---- drive management ----
  s_server.on("/api/eject", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!UsbDrive::mounted()) return fail(r, "nothing to eject");
    DataLogger::flushNow(true, 10000);  // save the logger's RAM buffer first
    if (!UsbDrive::requestEject()) return fail(r, "nothing to eject");
    ok(r);
  });
  s_server.on("/api/rescan", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!UsbDrive::requestRescan()) return fail(r, "a drive is already connected");
    ok(r, "rescanning");
  });
  s_server.on("/api/mount", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!UsbDrive::requestMount()) return fail(r, "no ejected drive");
    ok(r);
  });
  s_server.on("/api/format", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (param(r, "confirm") != "FORMAT") return fail(r, "confirmation text must be FORMAT");
    if (!UsbDrive::requestFormat(param(r, "label", "ESP32USB").c_str())) return fail(r, "no drive / busy");
    ok(r, "formatting");
  });
  s_server.on("/api/label", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!UsbDrive::mounted()) return fail(r, "no drive mounted", 503);
    if (!UsbDrive::setLabel(param(r, "label").c_str())) return fail(r, "label failed");
    ok(r);
  });
  // ---- LED ----
  s_server.on("/api/led", HTTP_POST, [](AsyncWebServerRequest *r) {
    String m = param(r, "mode");
    if (m == "auto") StatusLed::setMode(StatusLed::Mode::AUTO);
    else if (m == "manual") StatusLed::setMode(StatusLed::Mode::MANUAL);
    else if (m == "rainbow") StatusLed::setMode(StatusLed::Mode::RAINBOW);
    else if (m == "off") StatusLed::setMode(StatusLed::Mode::OFF);
    String c = param(r, "color");
    if (c.length() == 7 && c[0] == '#') {
      uint32_t v = strtoul(c.c_str() + 1, nullptr, 16);
      StatusLed::setManualColor(v >> 16, v >> 8, v);
    }
    String b = param(r, "bright");
    if (b.length()) StatusLed::setBrightness(constrain(b.toInt(), 0, 255));
    String u = param(r, "usage");
    if (u.length()) StatusLed::setUsageColor(u == "1" || u == "true");
    String sr = param(r, "showram");
    if (sr.length()) StatusLed::setShowRam(sr == "1" || sr == "true");
    for (int i = 0; i < StatusLed::ACT_COUNT; i++) {
      String ac = param(r, ACT_KEYS[i]);
      if (ac.length() == 7 && ac[0] == '#') StatusLed::setActColor((StatusLed::Act)i, strtoul(ac.c_str() + 1, nullptr, 16));
    }
    String fx = param(r, "fx");
    if (fx == "locate") StatusLed::playFx(StatusLed::Fx::LOCATE);
    else if (fx == "party") StatusLed::playFx(StatusLed::Fx::CELEBRATE);
    else if (fx == "connect") StatusLed::playFx(StatusLed::Fx::CONNECT);
    else if (fx == "disconnect") StatusLed::playFx(StatusLed::Fx::DISCONNECT);
    if (!fx.length()) saveLedSettings();
    JsonDocument d;
    ledToJson(d.to<JsonObject>());
    sendJson(r, d);
  });

  // ---- logger ----
  // NOTE: ESPAsyncWebServer lets "/api/x" also match "/api/x/..." and the first registered handler
  //       wins, so sub-routes must be registered BEFORE their parent route.
  s_server.on("/api/logger/cleanup", HTTP_POST, [](AsyncWebServerRequest *r) {
    DataLogger::cleanupNow();  // runs in the logger task (deleting big files takes seconds)
    JsonDocument d;
    DataLogger::statusToJson(d.to<JsonObject>());
    sendJson(r, d);
  });
  s_server.on("/api/logger/flush", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (DataLogger::target() == Storage::NONE) return fail(r, "no drive - data stays in RAM", 503);
    bool done = DataLogger::flushNow(true, 15000);
    JsonDocument d;
    DataLogger::statusToJson(d.to<JsonObject>());
    d["done"] = done;
    sendJson(r, d);
  });
  s_server.on("/api/logger/clear", HTTP_POST, [](AsyncWebServerRequest *r) {
    DataLogger::clearBuffer();
    ok(r);
  });
  s_server.on("/api/logger/buffer", HTTP_GET, [](AsyncWebServerRequest *r) {
    uint32_t n = constrain(param(r, "n", "50").toInt(), 1, 2000);
    AsyncWebServerResponse *res = r->beginResponse(200, "text/csv", DataLogger::bufferTail(n));
    res->addHeader("Cache-Control", "no-store");
    r->send(res);
  });
  s_server.on("/api/logger", HTTP_POST, [](AsyncWebServerRequest *r) {
    DataLogger::Config c = DataLogger::config();
    String v;
    if ((v = param(r, "en")).length()) c.en = v == "1" || v == "true";
    if ((v = param(r, "intms")).length()) c.sampleMs = v.toInt();
    if ((v = param(r, "flush")).length()) c.flushSec = v.toInt();
    if ((v = param(r, "flushkb")).length()) c.flushKB = v.toInt();
    if ((v = param(r, "maxkb")).length()) c.maxKB = v.toInt();
    if ((v = param(r, "minfree")).length()) c.minFreePct = constrain(v.toInt(), 0, 50);
    if ((v = param(r, "keepdays")).length()) c.keepDays = constrain(v.toInt(), 0, 3650);
    if ((v = param(r, "order")).length()) {  // "emmc,usb,flash"
      uint8_t n = 0;
      int st = 0;
      uint8_t ord[3] = {Storage::NONE, Storage::NONE, Storage::NONE};
      while (st <= (int)v.length() && n < 3) {
        int cm = v.indexOf(',', st);
        if (cm < 0) cm = v.length();
        uint8_t id;
        if (Storage::parse(v.substring(st, cm), id)) {
          bool dup = false;
          for (uint8_t k = 0; k < n; k++) dup |= ord[k] == id;
          if (!dup) ord[n++] = id;
        }
        st = cm + 1;
      }
      if (!n) return fail(r, "order needs at least one drive");
      memcpy(c.order, ord, 3);
    }
    DataLogger::configure(c);
    JsonDocument d;
    DataLogger::statusToJson(d.to<JsonObject>());
    sendJson(r, d);
  });

  // ---- WiFi ----
  s_server.on("/api/wifi/scan", HTTP_GET, [](AsyncWebServerRequest *r) {
    int n = WiFi.scanComplete();
    JsonDocument d;
    if (n == WIFI_SCAN_FAILED) {
      WiFi.scanNetworks(true);
      d["scanning"] = true;
    } else if (n == WIFI_SCAN_RUNNING) {
      d["scanning"] = true;
    } else {
      JsonArray a = d["nets"].to<JsonArray>();
      for (int i = 0; i < n; i++) {
        JsonObject o = a.add<JsonObject>();
        o["ssid"] = WiFi.SSID(i);
        o["rssi"] = WiFi.RSSI(i);
        o["ch"] = WiFi.channel(i);
        o["open"] = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
      }
      WiFi.scanDelete();
      d["scanning"] = false;
    }
    sendJson(r, d);
  });
  s_server.on("/api/wifi/forget", HTTP_POST, [](AsyncWebServerRequest *r) {
    Net::forgetCredentials();
    ok(r, "forgotten - rebooting");
    s_rebootMs = millis();
    s_rebootAt = true;
  });
  s_server.on("/api/wifi", HTTP_POST, [](AsyncWebServerRequest *r) {
    String ssid = param(r, "ssid");
    if (!ssid.length()) return fail(r, "ssid required");
    Net::saveCredentials(ssid, param(r, "pass"));
    ok(r, "saved - rebooting");
    s_rebootMs = millis();
    s_rebootAt = true;
  });

  // ---- system ----
  s_server.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest *r) {
    EventLog::add(2, "Reboot requested from web");
    ok(r, "rebooting");
    s_rebootMs = millis();
    s_rebootAt = true;
  });

  // OTA firmware update (upload the .bin from .pio/build/.../firmware.bin)
  s_server.on(
      "/api/ota", HTTP_POST,
      [](AsyncWebServerRequest *r) {
        bool good = !Update.hasError();
        if (good) {
          ok(r, "update ok - rebooting");
          s_rebootMs = millis();
          s_rebootAt = true;
        } else {
          fail(r, String("update failed: ") + Update.errorString(), 500);
        }
      },
      [](AsyncWebServerRequest *r, const String &fn, size_t index, uint8_t *data, size_t len, bool final) {
        if (index == 0) {
          EventLog::add(2, "OTA update started: %s", fn.c_str());
          Storage::saveCounters();
          StatusLed::playFx(StatusLed::Fx::CELEBRATE);
          if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) Update.printError(Serial);
        }
        if (len && Update.write(data, len) != len) Update.printError(Serial);
        if (final) {
          if (Update.end(true)) EventLog::add(1, "OTA update OK (%u bytes)", (unsigned)(index + len));
          else Update.printError(Serial);
        }
      });

  // captive portal + 404
  s_server.onNotFound([](AsyncWebServerRequest *r) {
    if (Net::apMode()) {
      String host = r->host();
      if (host != WiFi.softAPIP().toString() && host != String(HOSTNAME) + ".local") {
        r->redirect("http://" + WiFi.softAPIP().toString() + "/");
        return;
      }
    }
    if (r->method() == HTTP_OPTIONS) return r->send(204);
    r->send(404, "text/plain", "Not found");
  });
}

static void onWsEvent(AsyncWebSocket *, AsyncWebSocketClient *c, AwsEventType type, void *, uint8_t *, size_t) {
  if (type == WS_EVT_CONNECT) {
    c->setCloseClientOnQueueFull(false);
  }
}

void begin() {
  s_ws.onEvent(onWsEvent);
  s_server.addHandler(&s_ws);
  routes();
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  s_server.begin();
  EventLog::add(1, "Web portal running on port 80");
}

void broadcastTick(const DataLogger::Sample &s) {
  if (!s_ws.count()) return;
  JsonDocument d;
  d["type"] = "tick";
  DataLogger::sampleToJson(s, d["s"].to<JsonObject>());
  d["up"] = millis() / 1000;
  d["evc"] = EventLog::counter();
  usbToJson(d["usb"].to<JsonObject>());
  Storage::speedToJson(d["sp"].to<JsonObject>());
  Storage::drivesToJson(d["drives"].to<JsonArray>());
  Emmc::statusJson(d["emmc"].to<JsonObject>());
  JsonObject pc = d["pc"].to<JsonObject>();
  PcLink::statusJson(pc["usb"].to<JsonObject>());
  WebDav::statusJson(pc["dav"].to<JsonObject>());
  ledToJson(d["led"].to<JsonObject>());
  DataLogger::statusToJson(d["lg"].to<JsonObject>());
  String out;
  serializeJson(d, out);
  s_ws.textAll(out);
}

void loop() {
  static uint32_t lastLed = 0, lastClean = 0, lastColor = 0xFFFFFFFF;
  uint32_t now = millis();
  // live LED mirror at ~12 FPS (only when the colour changed)
  if (now - lastLed > 80 && s_ws.count()) {
    lastLed = now;
    uint32_t c = StatusLed::currentColor();
    if (c != lastColor && s_ws.availableForWriteAll()) {
      lastColor = c;
      char b[40];
      snprintf(b, sizeof(b), "{\"type\":\"led\",\"c\":\"#%06lx\"}", (unsigned long)c);
      s_ws.textAll(b);
    }
  }
  if (now - lastClean > 2000) {
    lastClean = now;
    s_ws.cleanupClients(6);
  }
  if (s_rebootAt && now - s_rebootMs > 800) {
    // don't lose the logger rows still waiting in RAM
    if (DataLogger::target() != Storage::NONE) DataLogger::flushNow(true, 10000);
    Storage::saveCounters();
    PowerGuard::markClean();  // orderly restart - not a power loss
    delay(100);
    ESP.restart();
  }
}

}  // namespace WebPortal
