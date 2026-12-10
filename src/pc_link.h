#pragma once
// Access to the drives from a PC:
//  1. USB mode: the native USB port becomes a USB mass-storage device that
//     exposes the eMMC chip as a normal drive. The port can be either USB host
//     (flash drive) or USB device (PC) - never both - so the mode is stored in
//     NVS and applied at boot. Switching = save + reboot (TinyUSB can't be
//     stopped at run time).
//  2. Network drive: see webdav.h.
#include <Arduino.h>
#include <ArduinoJson.h>

namespace PcLink {

void loadMode();          // call first in setup(): reads the mode from NVS
bool usbPcMode();         // true = port is a USB device exposing the eMMC
void begin();             // in PC mode: starts USB mass storage once the eMMC is ready
bool requestMode(bool pc);  // saves the mode; the caller reboots
void statusJson(JsonObject o);

}  // namespace PcLink
