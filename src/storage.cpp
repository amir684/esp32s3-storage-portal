#include "storage.h"
#include "config.h"
#include "emmc.h"
#include "event_log.h"
#include "status_led.h"
#include "usb_drive.h"
#include "flash_disk.h"
#include "pc_link.h"

#include <vfs_api.h>
#include "ff.h"
#include <Preferences.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "esp_heap_caps.h"
#include "esp_partition.h"

namespace Storage {

static const char *KEYS[COUNT] = {"usb", "emmc", "flash"};
static volatile bool s_flashDirty = true;
static volatile uint64_t s_fRd = 0, s_fWr = 0;  // app-level counters, only in the LittleFS fallback

class FlashFS : public fs::FS {
 public:
  FlashFS() : fs::FS(fs::FSImplPtr(new VFSImpl())) { _impl->mountpoint(FLASH_MOUNT_POINT); }
};
static FlashFS s_flashFs;
static uint64_t s_lifeBase[COUNT] = {0};          // lifetime bytes written before this boot
static float s_rKBs[COUNT] = {0}, s_wKBs[COUNT] = {0};

// ---------------------------------------------------------------- basics
const char *key(uint8_t id) { return id < COUNT ? KEYS[id] : "none"; }

bool parse(const String &k, uint8_t &id) {
  for (uint8_t i = 0; i < COUNT; i++)
    if (k == KEYS[i]) {
      id = i;
      return true;
    }
  if (k.length() == 1 && k[0] >= '0' && k[0] < '0' + COUNT) {
    id = k[0] - '0';
    return true;
  }
  return false;
}

const char *mountPoint(uint8_t id) {
  switch (id) {
    case USB: return USB_MOUNT_POINT;
    case EMMC: return EMMC_MOUNT_POINT;
    default: return FLASH_MOUNT_POINT;
  }
}

bool mounted(uint8_t id) {
  switch (id) {
    case USB: return UsbDrive::mounted();
    case EMMC: return Emmc::mounted();
    case FLASH: return FlashDisk::mounted();
    default: return false;
  }
}

bool isFat(uint8_t id) { return id == USB || id == EMMC || (id == FLASH && FlashDisk::isFat()); }

const char *fatDrive(uint8_t id) {
  if (id == USB) return UsbDrive::fatDrive();
  if (id == EMMC) return Emmc::fatDrive();
  if (id == FLASH) return FlashDisk::fatDrive();
  return nullptr;
}

fs::FS &fs(uint8_t id) {
  if (id == EMMC) return Emmc::fs();
  if (id == FLASH) return s_flashFs;
  return UsbDrive::fs();
}

String realPath(uint8_t id, const String &p) {
  String r = mountPoint(id);
  if (!p.startsWith("/")) r += "/";
  r += p;
  return r;
}

static void refreshFlashSpace() { FlashDisk::refreshSpace(); }

void space(uint8_t id, uint64_t &t, uint64_t &f) {
  t = f = 0;
  if (id == USB) {
    UsbDrive::Info i = UsbDrive::info();
    if (UsbDrive::mounted()) {
      t = i.total;
      f = i.freeBytes;
    }
  } else if (id == EMMC) {
    Emmc::space(t, f);
  } else if (id == FLASH) {
    FlashDisk::space(t, f);
  }
}

float usedPct(uint8_t id) {
  uint64_t t, f;
  space(id, t, f);
  return t ? 100.0f * (float)(t - f) / (float)t : 0;
}

void markDirty(uint8_t id) {
  if (id == USB) UsbDrive::markDirty();
  else if (id == EMMC) Emmc::markDirty();
  else if (id == FLASH) s_flashDirty = true;
}

void noteIo(uint8_t id, bool write, uint32_t bytes) {
  if (id == FLASH && write) s_flashDirty = true;
  // all drives are counted by their disk drivers; only the LittleFS fallback needs this
  if (id != FLASH || FlashDisk::isFat()) return;
  if (write) {
    s_fWr += bytes;
    s_flashDirty = true;
  } else {
    s_fRd += bytes;
  }
  StatusLed::driveActivity(FLASH, write);
}

static uint64_t rdTotal(uint8_t id) {
  if (id == USB) return UsbDrive::stats().readBytes;
  if (id == EMMC) return Emmc::readBytes();
  return FlashDisk::readBytes() + s_fRd;
}
static uint64_t wrTotal(uint8_t id) {
  if (id == USB) return UsbDrive::stats().writeBytes;
  if (id == EMMC) return Emmc::writeBytes();
  return FlashDisk::writeBytes() + s_fWr;
}

float readKBs(uint8_t id) { return id < COUNT ? s_rKBs[id] : 0; }
float writeKBs(uint8_t id) { return id < COUNT ? s_wKBs[id] : 0; }

bool removeRecursive(uint8_t id, const String &path) {
  String rp = realPath(id, path);
  struct stat st;
  if (stat(rp.c_str(), &st) != 0) return false;
  if (!S_ISDIR(st.st_mode)) return unlink(rp.c_str()) == 0;
  DIR *d = opendir(rp.c_str());
  if (!d) return false;
  std::vector<String> children;
  struct dirent *e;
  while ((e = readdir(d)) != nullptr) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    children.push_back(path + (path.endsWith("/") ? "" : "/") + e->d_name);
  }
  closedir(d);
  bool ok = true;
  for (auto &c : children) ok &= removeRecursive(id, c);
  ok &= rmdir(rp.c_str()) == 0;
  markDirty(id);
  return ok;
}

// ---------------------------------------------------------------- LED + counters
void refreshLedState() {
  UsbDrive::Status u = UsbDrive::info().status;
  StatusLed::State s;
  if (u == UsbDrive::Status::CONNECTING || u == UsbDrive::Status::FORMATTING) s = StatusLed::State::DETECTED;
  else if (UsbDrive::mounted() || Emmc::mounted() || Emmc::state() == Emmc::S_PC || FlashDisk::rawReady())
    s = StatusLed::State::READY;
  else if (u == UsbDrive::Status::ERROR || Emmc::state() == Emmc::S_ERROR) s = StatusLed::State::ERROR;
  else s = StatusLed::State::NO_DRIVE;
  StatusLed::setState(s);
}

void saveCounters() {
  Preferences p;
  p.begin("stor", false);
  for (uint8_t i = 0; i < COUNT; i++) {
    char k[4] = {'w', (char)('0' + i), 0};
    p.putULong64(k, s_lifeBase[i] + wrTotal(i));
  }
  p.end();
}

void begin() {
  Preferences p;
  p.begin("stor", true);
  for (uint8_t i = 0; i < COUNT; i++) {
    char k[4] = {'w', (char)('0' + i), 0};
    s_lifeBase[i] = p.getULong64(k, 0);
  }
  p.end();

  FlashDisk::begin(PcLink::usbPcMode());  // FAT on wear levelling (converts the old LittleFS once)
}

void sample() {
  static uint64_t lr[COUNT] = {0}, lw[COUNT] = {0};
  static uint32_t lt = 0, lastSave = 0, lastFlashSpace = 0;
  uint32_t now = millis();
  float dt = lt ? (now - lt) / 1000.0f : 0;
  for (uint8_t i = 0; i < COUNT; i++) {
    uint64_t r = rdTotal(i), w = wrTotal(i);
    if (i == FLASH && w != lw[i]) s_flashDirty = true;
    if (dt > 0) {
      s_rKBs[i] = (r - lr[i]) / 1024.0f / dt;
      s_wKBs[i] = (w - lw[i]) / 1024.0f / dt;
    }
    lr[i] = r;
    lw[i] = w;
  }
  lt = now;
  if (s_flashDirty && now - lastFlashSpace > 3000) {
    s_flashDirty = false;
    lastFlashSpace = now;
    refreshFlashSpace();
  }
  if (now - lastSave > 600000) {  // every 10 minutes
    lastSave = now;
    saveCounters();
  }
}

// ---------------------------------------------------------------- speed test
struct Result {
  bool valid;
  float w, r;
  uint32_t mb, bad;
  uint32_t at;  // uptime s
  char err[48];
};
static struct {
  volatile bool running, done;
  volatile uint8_t progress, cur;
  uint8_t mask;
  uint32_t mb;
  char phase[12];
  Result res[COUNT];
} s_sp = {};

static inline uint32_t pat(uint32_t i) { return i * 2654435761u; }

static void runOne(uint8_t id, uint32_t mb, uint8_t slot, uint8_t slots) {
  Result &R = s_sp.res[id];
  memset(&R, 0, sizeof(R));
  R.at = millis() / 1000;
  if (!mounted(id)) {
    strlcpy(R.err, "not mounted", sizeof(R.err));
    return;
  }
  uint64_t t, f;
  space(id, t, f);
  uint32_t fitMB = f > 1048576ULL ? (uint32_t)((f - 1048576ULL) / 1048576ULL) : 0;
  if (fitMB < mb) mb = fitMB;
  if (mb < 1) {
    strlcpy(R.err, "not enough free space", sizeof(R.err));
    return;
  }
  const size_t CH = 32 * 1024;
  uint32_t *buf = (uint32_t *)heap_caps_malloc(CH, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!buf) {
    strlcpy(R.err, "out of memory", sizeof(R.err));
    return;
  }
  String path = realPath(id, "/.speedtest.bin");
  const uint32_t chunks = mb * 1024 * 1024 / CH, words = CH / 4;
  auto prog = [&](uint32_t part /*0..100*/) { s_sp.progress = (uint8_t)((slot * 100 + part) / slots); };

  strlcpy(s_sp.phase, "write", sizeof(s_sp.phase));
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC);
  if (fd < 0) {
    strlcpy(R.err, "cannot create test file", sizeof(R.err));
    free(buf);
    return;
  }
  uint32_t t0 = millis();
  bool ok = true;
  for (uint32_t c = 0; c < chunks && ok; c++) {
    for (uint32_t i = 0; i < words; i++) buf[i] = pat(c * words + i);
    if (write(fd, buf, CH) != (ssize_t)CH) ok = false;
    noteIo(id, true, CH);
    prog((c + 1) * 50 / chunks);
  }
  fsync(fd);
  close(fd);
  float tw = (millis() - t0) / 1000.0f;
  if (!ok) {
    strlcpy(R.err, "write error (disk full?)", sizeof(R.err));
    unlink(path.c_str());
    free(buf);
    return;
  }

  strlcpy(s_sp.phase, "read", sizeof(s_sp.phase));
  fd = open(path.c_str(), O_RDONLY);
  uint32_t bad = 0;
  t0 = millis();
  for (uint32_t c = 0; c < chunks && fd >= 0; c++) {
    if (read(fd, buf, CH) != (ssize_t)CH) {
      bad += words;
      break;
    }
    noteIo(id, false, CH);
    for (uint32_t i = 0; i < words; i++)
      if (buf[i] != pat(c * words + i)) bad++;
    prog(50 + (c + 1) * 50 / chunks);
  }
  if (fd >= 0) close(fd);
  float tr = (millis() - t0) / 1000.0f;
  unlink(path.c_str());
  free(buf);
  markDirty(id);
  R.valid = true;
  R.mb = mb;
  R.w = mb / (tw > 0 ? tw : 0.001f);
  R.r = mb / (tr > 0 ? tr : 0.001f);
  R.bad = bad;
  EventLog::add(bad ? 3 : 1, "Speed test %s %u MB: write %.2f MB/s, read %.2f MB/s, verify %s", key(id),
                (unsigned)mb, R.w, R.r, bad ? "FAILED" : "OK");
}

static void speedTask(void *) {
  uint8_t ids[COUNT], n = 0;
  for (uint8_t i = 0; i < COUNT; i++)
    if (s_sp.mask & (1 << i)) ids[n++] = i;
  for (uint8_t k = 0; k < n; k++) {
    s_sp.cur = ids[k];
    runOne(ids[k], s_sp.mb, k, n);
  }
  s_sp.progress = 100;
  strlcpy(s_sp.phase, "done", sizeof(s_sp.phase));
  s_sp.done = true;
  s_sp.running = false;
  StatusLed::playFx(StatusLed::Fx::CELEBRATE);
  vTaskDelete(nullptr);
}

bool startSpeedTest(uint8_t mask, uint32_t mb) {
  if (s_sp.running || !(mask & 7)) return false;
  s_sp.mask = mask & 7;
  s_sp.mb = constrain(mb, 1UL, 256UL);
  s_sp.progress = 0;
  s_sp.done = false;
  s_sp.running = true;
  strlcpy(s_sp.phase, "start", sizeof(s_sp.phase));
  EventLog::add(0, "Speed test started (%u MB, drives mask %u)", (unsigned)s_sp.mb, s_sp.mask);
  if (xTaskCreatePinnedToCore(speedTask, "speedtest", 6144, nullptr, 3, nullptr, 1) != pdPASS) {
    s_sp.running = false;
    return false;
  }
  return true;
}

bool speedRunning() { return s_sp.running; }

void speedToJson(JsonObject o) {
  o["running"] = (bool)s_sp.running;
  o["done"] = (bool)s_sp.done;
  o["progress"] = (uint8_t)s_sp.progress;
  o["phase"] = s_sp.phase;
  o["cur"] = key(s_sp.cur);
  o["mb"] = s_sp.mb;
  JsonObject r = o["res"].to<JsonObject>();
  for (uint8_t i = 0; i < COUNT; i++) {
    const Result &R = s_sp.res[i];
    if (!R.valid && !R.err[0]) continue;
    JsonObject x = r[key(i)].to<JsonObject>();
    if (R.valid) {
      x["w"] = roundf(R.w * 100) / 100;
      x["r"] = roundf(R.r * 100) / 100;
      x["mb"] = R.mb;
      x["bad"] = R.bad;
    }
    if (R.err[0]) x["err"] = R.err;
    x["at"] = R.at;
  }
}

// number of FAT copies (2 = a damaged FAT sector can still be recovered by chkdsk) and FAT type,
// read once per mount from the FatFs volume object
static uint8_t s_fats[COUNT] = {0}, s_fatType[COUNT] = {0};
static uint32_t s_fatChk[COUNT] = {0};
static void fatInfo(uint8_t id) {
  if (!mounted(id) || !isFat(id)) {
    s_fats[id] = s_fatType[id] = 0;
    return;
  }
  if (s_fats[id] && millis() - s_fatChk[id] < 10000) return;  // re-read every 10 s (a format may change it)
  s_fatChk[id] = millis();
  const char *drv = fatDrive(id);
  if (!drv || !drv[0]) return;
  DWORD fre;
  FATFS *fs = nullptr;
  if (f_getfree(drv, &fre, &fs) == FR_OK && fs) {
    s_fats[id] = fs->n_fats;
    s_fatType[id] = fs->fs_type;  // FS_FAT12/16/32
  }
}

// ---------------------------------------------------------------- summary
void drivesToJson(JsonArray a) {
  for (uint8_t i = 0; i < COUNT; i++) {
    JsonObject o = a.add<JsonObject>();
    o["id"] = key(i);
    o["mounted"] = mounted(i);
    o["fs"] = isFat(i) ? "FAT" : "LittleFS";
    fatInfo(i);
    if (s_fats[i]) {
      o["fats"] = s_fats[i];
      o["fatType"] = s_fatType[i] == FS_FAT32 ? "FAT32" : s_fatType[i] == FS_FAT16 ? "FAT16" : "FAT12";
    }
    o["mp"] = mountPoint(i);
    uint64_t t, f;
    space(i, t, f);
    o["total"] = t;
    o["free"] = f;
    o["rd"] = roundf(s_rKBs[i] * 10) / 10;
    o["wr"] = roundf(s_wKBs[i] * 10) / 10;
    o["rdTotal"] = rdTotal(i);
    o["wrTotal"] = wrTotal(i);
    o["lifeWr"] = s_lifeBase[i] + wrTotal(i);
    JsonObject h = o["health"].to<JsonObject>();
    if (i == USB) {
      UsbDrive::Info u = UsbDrive::info();
      o["status"] = UsbDrive::statusName(u.status);
      o["name"] = String(u.manufacturer) + " " + u.product;
      o["cap"] = u.capacity;
      h["src"] = "none";  // USB sticks don't report wear
    } else if (i == EMMC) {
      o["status"] = Emmc::stateName();
      o["name"] = Emmc::chipName();
      o["cap"] = Emmc::capacity();
      h["src"] = Emmc::healthKnown() ? "extcsd" : "none";
      h["lifeA"] = Emmc::lifeA();
      h["lifeB"] = Emmc::lifeB();
      h["preEol"] = Emmc::preEol();
    } else {
      o["status"] = FlashDisk::rawReady() ? "pc" : FlashDisk::mounted() ? "mounted" : "error";
      o["name"] = "ESP32-S3 internal flash";
      o["cap"] = FlashDisk::capacity();
      if (FlashDisk::lastError()[0]) o["err"] = FlashDisk::lastError();
      // estimate: bytes written x2 (wear-levelling / FAT metadata overhead) spread over the partition
      double budget = (double)FlashDisk::capacity() * FLASH_ENDURANCE;
      h["src"] = "estimate";
      h["usedPct"] = budget > 0 ? (double)(s_lifeBase[i] + wrTotal(i)) * 2.0 / budget * 100.0 : 0;
      h["endurance"] = FLASH_ENDURANCE;
    }
  }
}

}  // namespace Storage
