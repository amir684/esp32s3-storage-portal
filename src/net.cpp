#include "net.h"
#include "config.h"
#include "event_log.h"
#include "status_led.h"

#include <WiFi.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <time.h>

namespace Net {

static DNSServer s_dns;
static bool s_ap = false;
static String s_ssid, s_pass;
static uint32_t s_lastRetry = 0;

// ---- link tracking (the event task only sets these, Net::loop() does the logging) ----
static volatile uint8_t s_reason = 0;      // last STA disconnect reason
static volatile uint32_t s_fails = 0;      // disconnect events since the last log line
static uint8_t s_loggedReason = 0;
static uint32_t s_lastReasonLog = 0;
static bool s_linkUp = false;              // STA had an IP on the previous loop()
static uint32_t s_downSince = 0;           // millis() when the link was lost (0 = not tracking)
static const uint32_t AP_FALLBACK_MS = 60000;   // link down this long -> open the setup AP
static const uint32_t RETRY_MS = 30000;         // one connect attempt per this period in AP mode

static const char *reasonName(uint8_t r) {
  static char num[12];
  switch (r) {
    case WIFI_REASON_AUTH_EXPIRE: return "AUTH_EXPIRE";
    case WIFI_REASON_AUTH_LEAVE: return "AUTH_LEAVE (router disconnected us)";
    case WIFI_REASON_ASSOC_EXPIRE: return "ASSOC_EXPIRE";
    case WIFI_REASON_ASSOC_TOOMANY: return "ASSOC_TOOMANY (router is full)";
    case WIFI_REASON_NOT_AUTHED: return "NOT_AUTHED";
    case WIFI_REASON_NOT_ASSOCED: return "NOT_ASSOCED";
    case WIFI_REASON_ASSOC_LEAVE: return "ASSOC_LEAVE";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4WAY_HANDSHAKE_TIMEOUT (wrong password?)";
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "HANDSHAKE_TIMEOUT (wrong password?)";
    case WIFI_REASON_BEACON_TIMEOUT: return "BEACON_TIMEOUT (router out of range / off)";
    case WIFI_REASON_NO_AP_FOUND: return "NO_AP_FOUND (network not seen in the scan)";
    case WIFI_REASON_AUTH_FAIL: return "AUTH_FAIL (wrong password?)";
    case WIFI_REASON_ASSOC_FAIL: return "ASSOC_FAIL";
    case WIFI_REASON_CONNECTION_FAIL: return "CONNECTION_FAIL";
    case 0: return "no reason reported";
    default:
      snprintf(num, sizeof(num), "reason %u", r);
      return num;
  }
}

static void loadCreds() {
  Preferences p;
  p.begin("wifi", true);
  s_ssid = p.getString("ssid", "");
  s_pass = p.getString("pass", "");
  p.end();
}

static void startAP() {
  WiFi.mode(s_ssid.length() ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP(AP_SSID, strlen(AP_PASS) >= 8 ? AP_PASS : nullptr);
  s_dns.setErrorReplyCode(DNSReplyCode::NoError);
  s_dns.start(53, "*", WiFi.softAPIP());
  s_ap = true;
  // In AP mode the saved network is retried on our own timer only (Net::loop).
  // The library's auto-reconnect rescans back-to-back, and every scan takes the
  // radio off the AP channel - the setup network would keep dropping out.
  WiFi.setAutoReconnect(false);
  s_lastRetry = millis();
  StatusLed::setApMode(true);
  EventLog::add(2, "Access point '%s' started - open http://192.168.4.1", AP_SSID);
}

void begin() {
  loadCreds();
  WiFi.persistent(false);
  WiFi.setHostname(HOSTNAME);
  WiFi.onEvent(
    [](arduino_event_id_t, arduino_event_info_t info) {
      // ASSOC_LEAVE = we disconnected ourselves (a new connect attempt, mode change) - not a cause
      if (info.wifi_sta_disconnected.reason == WIFI_REASON_ASSOC_LEAVE) return;
      s_reason = info.wifi_sta_disconnected.reason;
      s_fails = s_fails + 1;
    },
    ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  bool ok = false;

  if (s_ssid.length()) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(s_ssid.c_str(), s_pass.c_str());
    EventLog::add(0, "Connecting to WiFi '%s'...", s_ssid.c_str());
    uint32_t t0 = millis();
    while (millis() - t0 < STA_CONNECT_TIMEOUT) {
      if (WiFi.status() == WL_CONNECTED) {
        ok = true;
        break;
      }
      delay(100);
    }
  }

  if (ok) {
    s_linkUp = true;
    s_fails = 0;
    WiFi.setSleep(false);  // much better web throughput
    EventLog::add(1, "WiFi connected: %s  IP %s  RSSI %d dBm", s_ssid.c_str(), WiFi.localIP().toString().c_str(),
                  WiFi.RSSI());
    configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  } else {
    if (s_ssid.length()) {
      EventLog::add(3, "WiFi connect to '%s' failed after %ds: %s - starting setup access point", s_ssid.c_str(),
                    STA_CONNECT_TIMEOUT / 1000, reasonName(s_reason));
      s_loggedReason = s_reason;
      s_lastReasonLog = millis();
      s_fails = 0;
    }
    startAP();
  }

  if (MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    EventLog::add(0, "mDNS: http://%s.local", HOSTNAME);
  }
}

void loop() {
  if (s_ap) s_dns.processNextRequest();

  // ---- link tracking: log every loss / failure reason / recovery ----
  const bool conn = WiFi.status() == WL_CONNECTED;
  if (conn) {
    if (!s_linkUp) {
      s_linkUp = true;
      if (!s_ap)  // (in AP mode the block below logs it and closes the AP)
        EventLog::add(1, "WiFi reconnected after %lus: IP %s  RSSI %d dBm",
                      (unsigned long)(s_downSince ? (millis() - s_downSince) / 1000 : 0),
                      WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }
    s_downSince = 0;
    s_fails = 0;
    s_reason = 0;
  } else if (s_ssid.length()) {
    if (s_linkUp) {
      s_linkUp = false;
      s_downSince = millis();
      EventLog::add(2, "WiFi connection lost: %s", reasonName(s_reason));
      s_loggedReason = s_reason;
      s_lastReasonLog = millis();
      s_fails = 0;
    } else if (s_fails && millis() - s_lastReasonLog > (s_reason != s_loggedReason ? 60000UL : 600000UL)) {
      // failed connect attempts: a line when the reason changes (max 1/min), else every 10 min
      EventLog::add(2, "WiFi still not connected: %s (%lu failed attempts)", reasonName(s_reason),
                    (unsigned long)s_fails);
      s_loggedReason = s_reason;
      s_lastReasonLog = millis();
      s_fails = 0;
    }
    // connected at boot but the link stays down: open the setup AP so the board stays reachable
    if (!s_ap && s_downSince && millis() - s_downSince > AP_FALLBACK_MS) {
      EventLog::add(3, "WiFi down for %lus - opening the setup access point", (unsigned long)(AP_FALLBACK_MS / 1000));
      startAP();
    }
  }

  // In AP+STA mode keep retrying the saved network in the background
  // (only while nobody is connected to the AP - a retry scan disturbs AP clients)
  if (s_ap && s_ssid.length() && WiFi.softAPgetStationNum() == 0 && millis() - s_lastRetry > RETRY_MS) {
    s_lastRetry = millis();
    if (!conn) WiFi.begin(s_ssid.c_str(), s_pass.c_str());
  }
  if (s_ap && WiFi.status() == WL_CONNECTED && WiFi.softAPgetStationNum() == 0) {
    EventLog::add(1, "WiFi reconnected (%s, RSSI %d dBm) - closing setup AP", WiFi.localIP().toString().c_str(),
                  WiFi.RSSI());
    s_dns.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);  // normal operation: let the library recover short drops quickly
    s_ap = false;
    StatusLed::setApMode(false);
    configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  }

  static bool wasSynced = false;
  if (!wasSynced && timeSynced()) {
    wasSynced = true;
    struct tm t;
    getLocalTime(&t, 0);
    EventLog::add(1, "Time synced: %02d/%02d/%04d %02d:%02d", t.tm_mday, t.tm_mon + 1, t.tm_year + 1900, t.tm_hour,
                  t.tm_min);
  }
}

bool apMode() { return s_ap; }
bool staConnected() { return WiFi.status() == WL_CONNECTED; }
String ip() { return staConnected() ? WiFi.localIP().toString() : WiFi.softAPIP().toString(); }
String ssid() { return staConnected() ? WiFi.SSID() : String(AP_SSID); }
int rssi() { return staConnected() ? WiFi.RSSI() : 0; }
bool timeSynced() { return time(nullptr) > 1700000000; }
String savedSsid() { return s_ssid; }

void saveCredentials(const String &ssid, const String &pass) {
  Preferences p;
  p.begin("wifi", false);
  p.putString("ssid", ssid);
  p.putString("pass", pass);
  p.end();
  EventLog::add(1, "WiFi credentials saved for '%s' - rebooting", ssid.c_str());
}

void forgetCredentials() {
  Preferences p;
  p.begin("wifi", false);
  p.clear();
  p.end();
  EventLog::add(2, "WiFi credentials cleared");
}

}  // namespace Net
