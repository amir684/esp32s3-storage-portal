#pragma once
// eMMC (BGA-153) in 1-bit SDMMC mode, FAT at EMMC_MOUNT_POINT.
// Probe (talk to the chip, read CID/CSD/EXT_CSD) is separate from mounting,
// so "no answer" and "no file system" are reported differently.
// Slow operations run in one worker task; the web/serial side just posts jobs.
// Nothing is ever formatted unless J_FORMAT is posted explicitly.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <FS.h>

namespace Emmc {

enum Job : uint8_t { J_NONE = 0, J_PROBE, J_MOUNT, J_UNMOUNT, J_FORMAT, J_FREQ, J_PINS, J_ENABLE };
enum State : uint8_t { S_OFF = 0, S_NONE, S_DETECTED, S_NOFS, S_MOUNTED, S_ERROR, S_PC };

void begin();

// ---- "PC mode": the chip is exported over USB (mass storage) instead of being
// mounted here. Call setPcMode(true) before begin(). The ESP then never mounts
// FAT on it (only one side may own a FAT volume) and gives raw sector access.
void setPcMode(bool on);
bool pcMode();
bool rawReady();                 // chip initialised for raw access
uint32_t rawSectors();           // 512-byte sectors
bool rawRead(uint32_t lba, void *buf, uint32_t count);
bool rawWrite(uint32_t lba, const void *buf, uint32_t count);
bool post(Job j, int a = 0, int b = 0, int c = 0);  // false if busy
bool busy();
State state();
const char *stateName();
bool enabled();
bool mounted();

fs::FS &fs();
const char *fatDrive();  // "1:" etc, nullptr when not mounted
void space(uint64_t &total, uint64_t &freeB);
void markDirty();        // free space changed

uint64_t readBytes();
uint64_t writeBytes();
uint32_t readOps();
uint32_t writeOps();
void ioErrors(uint32_t &rd, uint32_t &wr);  // sector-level read/write errors since boot

// health from EXT_CSD (0 = not reported). life: 1..10 = 0-10%..90-100%, 11 = exceeded
bool healthKnown();
uint8_t lifeA();
uint8_t lifeB();
uint8_t preEol();
uint64_t capacity();
String chipName();  // "Samsung 4FTE4R" or ""

void statusJson(JsonObject o);
bool extCsd(uint8_t *out);  // copy of the last EXT_CSD read (512 bytes), false if none
bool validPin(int p);

}  // namespace Emmc
