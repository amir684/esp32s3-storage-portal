#pragma once
#include <Arduino.h>
#include <FS.h>

// USB Host + Mass Storage (flash drive) management.
// The drive is mounted (FAT/FAT32) at USB_MOUNT_POINT and exposed as an
// Arduino fs::FS (UsbDrive::fs()) so File/Dir APIs work as with SD/LittleFS.
namespace UsbDrive {

enum class Status : uint8_t { NO_DEVICE = 0, CONNECTING, MOUNTED, EJECTED, ERROR, FORMATTING };

struct Info {
  Status status;
  uint16_t vid, pid;
  char manufacturer[64];
  char product[64];
  char serial[64];
  char label[16];
  char fsType[8];
  char error[80];
  uint32_t sectorCount;
  uint32_t sectorSize;
  uint64_t capacity;   // raw device capacity (bytes)
  uint64_t total;      // filesystem total (bytes)
  uint64_t freeBytes;  // filesystem free  (bytes)
  uint32_t connectedAt;  // millis()
  uint32_t mountCount;   // how many times a drive was mounted since boot
};

struct Stats {
  uint64_t readBytes, writeBytes;  // totals since boot (physical sectors)
  uint32_t readOps, writeOps;
  float readKBs, writeKBs;  // instantaneous (updated by sample())
};

void begin(bool hostEnabled = true);  // false: port is used as a USB device (PC mode)
bool mounted();
Info info();
Stats stats();
void sample();        // call ~1x/second: computes KB/s, refreshes free space if needed
void markDirty();     // free-space should be refreshed (after writes)
const char *statusName(Status s);

fs::FS &fs();                 // Arduino FS for the drive
const char *fatDrive();       // FatFs logical drive ("0:") or nullptr when not mounted
String realPath(const String &p);  // "/dir/a.txt" -> "/usb/dir/a.txt"

// Management (asynchronous - executed by the USB task)
bool requestEject();
bool requestRescan();   // software re-plug of the USB port (when no drive is detected)
bool requestMount();
bool requestFormat(const char *label);
bool setLabel(const char *label);

// recursive helpers
bool removeRecursive(const String &path);
}  // namespace UsbDrive
