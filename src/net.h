#pragma once
#include <Arduino.h>

// WiFi: tries saved STA credentials, falls back to an access point with a
// captive portal (DNS hijack) so the setup page pops up automatically.
namespace Net {
void begin();
void loop();
bool apMode();
bool staConnected();
String ip();
String ssid();
int rssi();
bool timeSynced();
void saveCredentials(const String &ssid, const String &pass);  // reboots into STA attempt
void forgetCredentials();
String savedSsid();
}  // namespace Net
