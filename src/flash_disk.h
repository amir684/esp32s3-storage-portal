#pragma once
// Internal flash drive: FAT on top of the ESP-IDF wear-levelling layer, on the
// "littlefs" data partition (label kept so the partition table doesn't change).
//  - 512-byte WL sectors (custom_sdkconfig) so the very same sectors can be
//    exported 1:1 to a PC as a USB drive (PC mode).
//  - FAT is aligned to 4KB flash blocks: full-cluster writes erase whole blocks.
//  - One-time migration: if the partition still holds the old LittleFS, its
//    files are copied to PSRAM, the partition is erased and re-created as FAT,
//    and the files are written back.
#include <Arduino.h>

// 1 = "pcflash" build (custom-compiled IDF libs): flash is FAT and is the 2nd USB drive in PC mode.
// 0 = standard build (stock libs, fast to build): flash stays LittleFS, PC access via WebDAV only.
#ifndef FLASH_PC_DRIVE
#define FLASH_PC_DRIVE 0
#endif

namespace FlashDisk {

void begin(bool pcMode);  // mount at FLASH_MOUNT_POINT, or (PC mode) keep raw access only
bool mounted();
bool rawReady();          // PC mode: WL open, FAT not mounted here
const char *fatDrive();   // "2:" etc
bool isFat();             // false only in the LittleFS fallback (conversion impossible)
void space(uint64_t &total, uint64_t &freeB);
void refreshSpace();
uint64_t readBytes();
uint64_t writeBytes();
uint64_t capacity();      // bytes available through wear levelling

// PC mode, 512-byte sectors
uint32_t rawSectors();
bool rawRead(uint32_t lba, void *buf, uint32_t count);
bool rawWrite(uint32_t lba, const void *buf, uint32_t count);

const char *lastError();
}  // namespace FlashDisk
