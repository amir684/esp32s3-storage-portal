#pragma once
#include <Arduino.h>

// WS2812 status LED - runs in its own task at ~100 FPS.
//
//  AUTO mode colours:
//    boot ............ white sweep
//    no drive ........ breathing blue   (breathing purple when in AP/setup mode)
//    drive detected .. fast yellow pulse (mounting)
//    drive ready ..... solid green (or usage colour green->yellow->red)
//    mount error ..... blinking red
//    reading ......... cyan flicker
//    writing ......... fast orange/magenta strobe
//  One-shot effects: connect = rainbow spin, disconnect = 3 red flashes,
//  locate = white strobe, celebrate = rainbow
namespace StatusLed {

enum class Mode : uint8_t { AUTO = 0, MANUAL, RAINBOW, OFF };
enum class State : uint8_t { BOOT = 0, NO_DRIVE, DETECTED, READY, ERROR };
enum class Fx : uint8_t { NONE = 0, CONNECT, DISCONNECT, LOCATE, CELEBRATE };

void begin();
void setMode(Mode m);
Mode mode();
void setState(State s);
State state();
void setManualColor(uint8_t r, uint8_t g, uint8_t b);
uint32_t manualColor();
void setBrightness(uint8_t b);
uint8_t brightness();
void setUsageColor(bool en);
bool usageColor();
void setUsagePercent(float p);
void setApMode(bool ap);
void playFx(Fx fx);

// called from the USB disk I/O path (very cheap)
void activity(bool isWrite);
// any drive: 0 = USB, 1 = eMMC, 2 = internal flash
void driveActivity(uint8_t drive, bool isWrite);
// called by the data logger on RAM-buffer writes (row added) / reads (flush, preview)
void ramActivity(bool isWrite);

// configurable activity colours (0xRRGGBB)
enum class Act : uint8_t { USB_READ = 0, USB_WRITE, RAM_READ, RAM_WRITE, EMMC_READ, EMMC_WRITE, FLASH_READ, FLASH_WRITE };
static const int ACT_COUNT = 8;
void setActColor(Act a, uint32_t rgb);
uint32_t actColor(Act a);
void setShowRam(bool en);  // show RAM activity on the LED
bool showRam();

// current RGB actually on the LED (for the live LED preview in the portal)
uint32_t currentColor();
const char *modeName();
const char *stateName();
}  // namespace StatusLed
