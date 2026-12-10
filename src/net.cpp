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
  StatusLed::setApMode(true);
  EventLog::add(2, "Access point '%s' started - open http://192.168.4.1", AP_SSID);
}

void begin() {
  loadCreds();
  WiFi.persistent(false);
  WiFi.setHostname(HOSTNAME);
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
    WiFi.setSleep(false);  // much better web throughput
    EventLog::add(1, "WiFi connected: %s  IP %s  RSSI %d dBm", s_ssid.c_str(), WiFi.localIP().toString().c_str(),
                  WiFi.RSSI());
    configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  } else {
    if (s_ssid.length()) EventLog::add(3, "WiFi connect failed - starting setup access point");
    startAP();
  }

  if (MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    EventLog::add(0, "mDNS: http://%s.local", HOSTNAME);
  }
}

void loop() {
  if (s_ap) s_dns.processNextRequest();

  // In AP+STA mode keep retrying the saved network in the background
  // (only while nobody is connected to the AP - a retry scan disturbs AP clients)
  if (s_ap && s_ssid.length() && WiFi.softAPgetStationNum() == 0 && millis() - s_lastRetry > 30000) {
    s_lastRetry = millis();
    if (WiFi.status() != WL_CONNECTED) WiFi.begin(s_ssid.c_str(), s_pass.c_str());
  }
  if (s_ap && WiFi.status() == WL_CONNECTED && WiFi.softAPgetStationNum() == 0) {
    EventLog::add(1, "WiFi reconnected (%s) - closing setup AP", WiFi.localIP().toString().c_str());
    s_dns.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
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
