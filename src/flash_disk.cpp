// ============================================================================
//  Internal flash drive - FAT on wear levelling (Windows readable, PC mode)
// ============================================================================
#include "flash_disk.h"
#include "config.h"
#include "event_log.h"
#include "status_led.h"

#include <LittleFS.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <vector>
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"
extern "C" {
#include "diskio_impl.h"
#include "ff.h"
}

namespace FlashDisk {

static const esp_partition_t *s_part = nullptr;
static wl_handle_t s_wl = WL_INVALID_HANDLE;
static BYTE s_pdrv = 0xFF;
static char s_drive[4] = "";
static FATFS *s_fs = nullptr;
static volatile bool s_mounted = false, s_raw = false;
static bool s_lfs = false;  // fallback: old LittleFS left mounted (too big to convert)
static uint64_t s_total = 0, s_free = 0;
static volatile uint64_t s_rd = 0, s_wr = 0;
static char s_err[96] = "";
static SemaphoreHandle_t s_mtx;
static const uint32_t SS = 512;  // WL sector size (custom_sdkconfig)

// ---------------------------------------------------------------- sector I/O (FatFs + PC mode)
static bool ioRead(uint32_t sector, void *buf, uint32_t count) {
  if (s_wl == WL_INVALID_HANDLE) return false;
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  bool ok = wl_read(s_wl, sector * SS, buf, count * SS) == ESP_OK;
  xSemaphoreGive(s_mtx);
  if (ok) {
    s_rd += count * SS;
    StatusLed::driveActivity(2, false);
  }
  return ok;
}

static bool ioWrite(uint32_t sector, const void *buf, uint32_t count) {
  if (s_wl == WL_INVALID_HANDLE) return false;
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  bool ok = wl_erase_range(s_wl, sector * SS, count * SS) == ESP_OK &&
            wl_write(s_wl, sector * SS, buf, count * SS) == ESP_OK;
  xSemaphoreGive(s_mtx);
  if (ok) {
    s_wr += count * SS;
    StatusLed::driveActivity(2, true);
  }
  return ok;
}

static DSTATUS dioInit(BYTE) { return 0; }
static DSTATUS dioStatus(BYTE) { return 0; }
static DRESULT dioRead(BYTE, BYTE *buf, DWORD sector, UINT count) {
  return ioRead(sector, buf, count) ? RES_OK : RES_ERROR;
}
static DRESULT dioWrite(BYTE, const BYTE *buf, DWORD sector, UINT count) {
  return ioWrite(sector, buf, count) ? RES_OK : RES_ERROR;
}
static DRESULT dioIoctl(BYTE, BYTE cmd, void *buf) {
  switch (cmd) {
    case CTRL_SYNC: return RES_OK;
    case GET_SECTOR_COUNT: *((DWORD *)buf) = wl_size(s_wl) / SS; return RES_OK;
    case GET_SECTOR_SIZE: *((WORD *)buf) = SS; return RES_OK;
    case GET_BLOCK_SIZE: *((DWORD *)buf) = 4096 / SS; return RES_OK;  // align FAT to 4KB flash blocks
    case CTRL_TRIM: return RES_OK;
    default: return RES_ERROR;
  }
}
static const ff_diskio_impl_t s_dio = {dioInit, dioStatus, dioRead, dioWrite, dioIoctl};

// ---------------------------------------------------------------- FAT mount / format
[[maybe_unused]] static bool mountFat(bool formatIfNeeded) {
  if (ff_diskio_get_drive(&s_pdrv) != ESP_OK) {
    strlcpy(s_err, "no free FAT drive slot", sizeof(s_err));
    return false;
  }
  ff_diskio_register(s_pdrv, &s_dio);
  snprintf(s_drive, sizeof(s_drive), "%u:", s_pdrv);
  esp_vfs_fat_conf_t conf = {FLASH_MOUNT_POINT, s_drive, 8};
  if (esp_vfs_fat_register_cfg(&conf, &s_fs) != ESP_OK) {
    strlcpy(s_err, "VFS register failed", sizeof(s_err));
    ff_diskio_unregister(s_pdrv);
    return false;
  }
  FRESULT fr = f_mount(s_fs, s_drive, 1);
  if (fr == FR_NO_FILESYSTEM && formatIfNeeded) {
    EventLog::add(2, "Internal flash: creating FAT file system...");
    const size_t WORK = 4096;
    void *work = heap_caps_malloc(WORK, MALLOC_CAP_DEFAULT);
    MKFS_PARM opt = {(BYTE)(FM_ANY | FM_SFD), 2, 4096 / SS, 0, 4096};
    fr = work ? f_mkfs(s_drive, &opt, work, WORK) : FR_NOT_ENOUGH_CORE;
    free(work);
    if (fr == FR_OK) fr = f_mount(s_fs, s_drive, 1);
  }
  if (fr != FR_OK) {
    snprintf(s_err, sizeof(s_err), "FAT mount failed (FRESULT %d)", fr);
    esp_vfs_fat_unregister_path(FLASH_MOUNT_POINT);
    ff_diskio_unregister(s_pdrv);
    s_fs = nullptr;
    return false;
  }
  s_mounted = true;
  s_err[0] = 0;
  refreshSpace();
  return true;
}

[[maybe_unused]] static void unmountFat() {
  if (!s_mounted) return;
  s_mounted = false;
  f_mount(nullptr, s_drive, 0);
  esp_vfs_fat_unregister_path(FLASH_MOUNT_POINT);
  ff_diskio_unregister(s_pdrv);
  s_fs = nullptr;
  s_drive[0] = 0;
}

// ---------------------------------------------------------------- LittleFS -> FAT migration
struct MFile {
  String path;  // relative, "/a/b.txt"
  bool dir;
  uint8_t *data;
  size_t size;
  time_t mtime;
};

[[maybe_unused]] static bool collect(const String &root, const String &rel, std::vector<MFile> &out, size_t &total, size_t limit) {
  String full = root + rel;
  DIR *d = opendir(full.c_str());
  if (!d) return false;
  struct dirent *e;
  bool ok = true;
  std::vector<String> names;
  while ((e = readdir(d)) != nullptr)
    if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.push_back(e->d_name);
  closedir(d);
  for (auto &n : names) {
    String r = (rel == "/" ? "/" : rel + "/") + n;
    struct stat st;
    if (stat((root + r).c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      out.push_back({r, true, nullptr, 0, st.st_mtime});
      ok &= collect(root, r, out, total, limit);
      continue;
    }
    total += st.st_size;
    if (total > limit) return false;
    uint8_t *buf = st.st_size ? (uint8_t *)heap_caps_malloc(st.st_size, MALLOC_CAP_SPIRAM) : nullptr;
    if (st.st_size && !buf) return false;
    int fd = open((root + r).c_str(), O_RDONLY);
    if (fd < 0) {
      free(buf);
      return false;
    }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
      int n2 = read(fd, buf + got, st.st_size - got);
      if (n2 <= 0) break;
      got += n2;
    }
    close(fd);
    out.push_back({r, false, buf, got, st.st_mtime});
  }
  return ok;
}

#if FLASH_PC_DRIVE
// one-time conversion; returns false if the old LittleFS had to be kept
static bool migrateFromLittleFs() {
  if (!LittleFS.begin(false, "/lfsold", 5, FLASH_PART_LABEL)) return true;  // not LittleFS
  EventLog::add(2, "Internal flash: converting LittleFS -> FAT (one time)...");
  StatusLed::playFx(StatusLed::Fx::CONNECT);
  std::vector<MFile> files;
  size_t total = 0, limit = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 1048576
                                    ? heap_caps_get_free_size(MALLOC_CAP_SPIRAM) - 1048576 : 0;
  bool ok = collect("/lfsold", "/", files, total, limit);
  LittleFS.end();
  if (!ok) {  // never erase what we couldn't save: keep LittleFS so the files can be moved off
    for (auto &f : files) free(f.data);
    snprintf(s_err, sizeof(s_err), "old LittleFS too big to convert (>%u KB) - move files to eMMC/USB",
             (unsigned)(limit / 1024));
    EventLog::add(3, "Internal flash: %s, then reboot", s_err);
    if (LittleFS.begin(false, FLASH_MOUNT_POINT, 10, FLASH_PART_LABEL)) s_lfs = s_mounted = true;
    return false;
  }
  uint32_t t0 = millis();
  esp_partition_erase_range(s_part, 0, s_part->size);
  EventLog::add(0, "Internal flash: partition erased in %.1f s", (millis() - t0) / 1000.0);
  if (wl_mount(s_part, &s_wl) != ESP_OK || !mountFat(true)) {
    for (auto &f : files) free(f.data);
    EventLog::add(3, "Internal flash: FAT creation failed: %s", s_err);
    return true;
  }
  uint32_t nf = 0;
  for (auto &f : files) {
    String p = String(FLASH_MOUNT_POINT) + f.path;
    if (f.dir) {
      mkdir(p.c_str(), 0777);
    } else {
      int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (fd >= 0) {
        if (f.size) write(fd, f.data, f.size);
        close(fd);
        struct utimbuf u = {f.mtime, f.mtime};
        utime(p.c_str(), &u);
        nf++;
      }
      free(f.data);
    }
  }
  refreshSpace();
  EventLog::add(1, "Internal flash converted to FAT: %u files (%u KB) restored", (unsigned)nf, (unsigned)(total / 1024));
  return true;
}
#endif

// ---------------------------------------------------------------- public
void begin(bool pcMode) {
  s_mtx = xSemaphoreCreateMutex();
  s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, FLASH_PART_LABEL);
  if (!s_part) {
    strlcpy(s_err, "partition not found - flash the partition table over COM", sizeof(s_err));
    EventLog::add(3, "Internal flash: %s", s_err);
    return;
  }
#if !FLASH_PC_DRIVE
  // Standard build (stock libs: only 2 FAT volumes, 4KB WL sectors): the flash stays LittleFS
  // and is reachable from the PC only through WebDAV. Never format a partition that holds data
  // (e.g. the FAT made by the "pcflash" build) - only a blank one.
  (void)pcMode;
  if (!LittleFS.begin(false, FLASH_MOUNT_POINT, 10, FLASH_PART_LABEL)) {
    uint32_t probe[256];
    bool blank = esp_partition_read(s_part, 0, probe, sizeof(probe)) == ESP_OK;
    for (int i = 0; blank && i < 256; i++) blank = probe[i] == 0xFFFFFFFF;
    if (!blank) {
      strlcpy(s_err, "flash holds FAT from the pcflash build - not touched (use that build)", sizeof(s_err));
      EventLog::add(3, "Internal flash: %s", s_err);
      return;
    }
    if (!LittleFS.begin(true, FLASH_MOUNT_POINT, 10, FLASH_PART_LABEL)) {
      strlcpy(s_err, "LittleFS format failed", sizeof(s_err));
      EventLog::add(3, "Internal flash: %s", s_err);
      return;
    }
  }
  s_lfs = s_mounted = true;
  refreshSpace();
  EventLog::add(1, "Internal flash (LittleFS) mounted at %s: %.2f MB", FLASH_MOUNT_POINT, s_total / 1048576.0);
  return;
#else
  if (!migrateFromLittleFs()) return;  // no-op unless the old LittleFS is still there
  if (s_wl == WL_INVALID_HANDLE && wl_mount(s_part, &s_wl) != ESP_OK) {
    strlcpy(s_err, "wear levelling mount failed", sizeof(s_err));
    EventLog::add(3, "Internal flash: %s", s_err);
    return;
  }
  // mount (and format if blank) even in PC mode, so the PC always gets a valid FAT
  if (!s_mounted && !mountFat(true)) {
    EventLog::add(3, "Internal flash: %s", s_err);
    return;
  }
  if (pcMode) {
    unmountFat();  // only one owner of a FAT volume at a time: the PC
    s_raw = true;
    EventLog::add(1, "Internal flash ready for the PC: %.2f MB", wl_size(s_wl) / 1048576.0);
  } else {
    EventLog::add(1, "Internal flash (FAT) mounted at %s: %.2f MB, %.2f MB free", FLASH_MOUNT_POINT,
                  s_total / 1048576.0, s_free / 1048576.0);
  }
#endif
}

bool mounted() { return s_mounted; }
bool rawReady() { return s_raw; }
const char *fatDrive() { return s_mounted && !s_lfs ? s_drive : nullptr; }
bool isFat() { return !s_lfs; }

void refreshSpace() {
  if (!s_mounted) {
    s_total = s_free = 0;
    return;
  }
  uint64_t t = 0, f = 0;
  if (s_lfs) {
    s_total = LittleFS.totalBytes();
    s_free = s_total - LittleFS.usedBytes();
    return;
  }
  if (esp_vfs_fat_info(FLASH_MOUNT_POINT, &t, &f) == ESP_OK) {
    s_total = t;
    s_free = f;
  }
}

void space(uint64_t &t, uint64_t &f) {
  t = s_mounted ? s_total : 0;
  f = s_mounted ? s_free : 0;
}

uint64_t readBytes() { return s_rd; }
uint64_t writeBytes() { return s_wr; }
uint64_t capacity() { return s_wl != WL_INVALID_HANDLE ? wl_size(s_wl) : (s_lfs && s_part) ? s_part->size : 0; }
uint32_t rawSectors() { return s_raw ? wl_size(s_wl) / SS : 0; }
bool rawRead(uint32_t lba, void *buf, uint32_t count) { return s_raw && ioRead(lba, buf, count); }
bool rawWrite(uint32_t lba, const void *buf, uint32_t count) { return s_raw && ioWrite(lba, buf, count); }
const char *lastError() { return s_err; }

}  // namespace FlashDisk
