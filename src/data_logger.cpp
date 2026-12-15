#include "data_logger.h"
#include "config.h"
#include "event_log.h"
#include "net.h"
#include "power_guard.h"
#include "status_led.h"
#include "storage.h"

#include <Preferences.h>
#include <algorithm>
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/time.h>
#include <time.h>
#include <esp_timer.h>

namespace DataLogger {

static const char *CSV_HEADER =
    "datetime,epoch,uptime_s,chip_temp_c,free_heap_kb,free_psram_kb,rssi_dbm,usb_read_kbs,usb_write_kbs,disk_used_pct,"
    "emmc_read_kbs,emmc_write_kbs,flash_read_kbs,flash_write_kbs\n";

// ---------------- live history (charts) ----------------
static Sample *s_hist = nullptr;
static int s_head = 0, s_count = 0;
static SemaphoreHandle_t s_histMtx;

// ---------------- config ----------------
static Config s_cfg = {false, LOG_DEFAULT_INTERVAL * 1000, 60, 0, 256, {Storage::USB, Storage::EMMC, Storage::FLASH},
                       10, 0};

// slow-changing values, refreshed once per second by tick() and copied into
// every row (so the fast sampler never touches the temperature sensor / WiFi)
struct Slow {
  float tempC;
  int8_t rssi;
  float rKBs, wKBs, usedPct;
  float eRd, eWr, fRd, fWr;
};
static volatile Slow s_slow = {};
static TaskHandle_t s_sampler = nullptr;

// ---------------- RAM buffer ----------------
static char *s_buf = nullptr;
static size_t s_len = 0, s_cap = 0;
static uint32_t s_rows = 0;  // rows currently in RAM
static SemaphoreHandle_t s_bufMtx;
static volatile bool s_flushing = false;

// ---------------- flush task + statistics ----------------
static TaskHandle_t s_task = nullptr;
static volatile bool s_flushReq = false;
static SemaphoreHandle_t s_flushDone;
static uint32_t s_lastFlushMs = 0;    // millis() of last flush (or of buffer start)
static uint32_t s_lastFlushTs = 0;    // epoch/uptime of last successful flush
static uint32_t s_lastFlushRows = 0, s_lastFlushBytes = 0, s_lastFlushDur = 0;
static uint32_t s_flushes = 0, s_dropped = 0, s_ramRowsTotal = 0;
static uint32_t s_usbRows = 0;
static uint64_t s_usbBytes = 0;
static char s_lastFile[40] = "";
static uint8_t s_lastDrv = Storage::NONE;
static uint32_t s_drvRows[Storage::COUNT] = {0};
static char s_lastErr[64] = "";

// write-failure backoff (no event flood when a drive misbehaves)
static uint32_t s_fails = 0;        // consecutive failed flushes
static uint32_t s_retryAt = 0;      // millis() of the next allowed attempt
static uint32_t s_lastFailLog = 0;  // millis() of the last failure event

// space management
static bool s_full[Storage::COUNT] = {false};       // drive has no room even after cleanup
static uint32_t s_spaceChk[Storage::COUNT] = {0};   // millis() of the last free-space check
static uint32_t s_cleanAt[Storage::COUNT] = {0};    // millis() of the last deletion (free-space cache is stale for ~5 s)
static uint32_t s_ageChk[Storage::COUNT] = {0};     // millis() of the last keepDays check
static uint32_t s_cleanFiles = 0;                   // daily files deleted since boot
static uint64_t s_cleanBytes = 0;
static char s_cleanLast[40] = "";                   // last deleted file
static uint32_t s_cleanLastTs = 0;
static volatile bool s_cleanReq = false;

static uint32_t histCap() { return psramFound() ? HISTORY_POINTS : 120; }
static uint32_t nowTs() { return Net::timeSynced() ? (uint32_t)time(nullptr) : millis() / 1000; }

// (re)allocate the RAM buffer - caller must hold s_bufMtx and buffer must fit
static bool allocBuffer(uint32_t kb) {
  size_t cap = (size_t)kb * 1024;
  char *nb = (char *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
  if (!nb) nb = (char *)malloc(cap);
  if (!nb) return false;
  if (s_buf) {
    size_t keep = min(s_len, cap);
    memcpy(nb, s_buf + (s_len - keep), keep);  // keep the newest data
    s_len = keep;
    free(s_buf);
  }
  s_buf = nb;
  s_cap = cap;
  return true;
}

// ---------------------------------------------------------------------------
//  RAM -> drive
// ---------------------------------------------------------------------------
// first mounted drive in the order that is not full
uint8_t target() {
  for (uint8_t i = 0; i < 3; i++) {
    uint8_t d = s_cfg.order[i];
    if (d < Storage::COUNT && Storage::mounted(d) && !s_full[d]) return d;
  }
  return Storage::NONE;
}

static bool anyMounted() {
  for (uint8_t i = 0; i < 3; i++) {
    uint8_t d = s_cfg.order[i];
    if (d < Storage::COUNT && Storage::mounted(d)) return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
//  Space management: delete the oldest daily files (/logs/log_YYYY-MM-DD.csv)
//  when free space drops below minFreePct, or when older than keepDays.
//  Never touches other files, and never the newest daily file.
// ---------------------------------------------------------------------------
static bool isDailyLog(const char *n) {
  return strlen(n) == 18 && !strncmp(n, "log_", 4) && n[8] == '-' && n[11] == '-' && !strcmp(n + 14, ".csv");
}

// returns the estimated free bytes after cleanup
static uint64_t cleanup(uint8_t drv, uint64_t freeB, uint64_t want, bool byAge) {
  String dir = Storage::realPath(drv, LOG_DIR);
  DIR *dp = opendir(dir.c_str());
  if (!dp) return freeB;
  std::vector<String> files;
  struct dirent *e;
  while ((e = readdir(dp)) != nullptr)
    if (e->d_type != DT_DIR && isDailyLog(e->d_name)) files.push_back(e->d_name);
  closedir(dp);
  if (files.size() < 2) return freeB;  // keep the newest file no matter what
  std::sort(files.begin(), files.end());  // YYYY-MM-DD sorts by date

  char cutoff[11] = "";  // daily files before this date are expired
  if (byAge) {
    time_t lim = time(nullptr) - (time_t)s_cfg.keepDays * 86400;
    struct tm t;
    localtime_r(&lim, &t);
    strftime(cutoff, sizeof(cutoff), "%Y-%m-%d", &t);
  }
  for (size_t i = 0; i + 1 < files.size(); i++) {
    const String &n = files[i];
    bool expired = cutoff[0] && strncmp(n.c_str() + 4, cutoff, 10) < 0;
    bool needRoom = s_cfg.minFreePct && freeB < want;
    if (!expired && !needRoom) break;  // sorted: nothing older is left to delete
    String p = dir + "/" + n;
    struct stat st;
    uint64_t sz = stat(p.c_str(), &st) == 0 ? (uint64_t)st.st_size : 0;
    uint32_t t0 = millis();
    if (unlink(p.c_str()) != 0) {
      EventLog::add(3, "Logger: could not delete old log %s on %s", n.c_str(), Storage::key(drv));
      break;
    }
    freeB += sz;
    s_cleanFiles++;
    s_cleanBytes += sz;
    strlcpy(s_cleanLast, n.c_str(), sizeof(s_cleanLast));
    s_cleanLastTs = nowTs();
    s_cleanAt[drv] = millis();
    EventLog::add(2, "Logger: deleted old log %s (%.1f MB, %s) on %s in %lu ms", n.c_str(), sz / 1048576.0,
                  expired ? "older than keep-days" : "low free space", Storage::key(drv),
                  (unsigned long)(millis() - t0));
  }
  Storage::markDirty(drv);
  return freeB;
}

// make sure drv has room for a flush of n bytes; false = drive full (even after cleanup)
static bool ensureSpace(uint8_t drv, size_t n, bool force) {
  uint32_t now = millis();
  // the cached free-space value lags ~5 s after a deletion - don't delete again on stale numbers
  if (!force && s_cleanAt[drv] && now - s_cleanAt[drv] < 15000) return true;
  bool ageDue = s_cfg.keepDays && Net::timeSynced() && (!s_ageChk[drv] || now - s_ageChk[drv] > 3600000UL);
  if (!force && !ageDue) {
    if (s_full[drv]) {
      if (now - s_spaceChk[drv] < 30000) return false;  // re-check a full drive every 30 s
    } else if (s_spaceChk[drv] && now - s_spaceChk[drv] < 2000) {
      return true;  // checked recently
    }
  }
  s_spaceChk[drv] = now;

  uint64_t t, f;
  Storage::space(drv, t, f);
  if (!t) return true;  // size unknown - just try
  uint64_t floorB = (uint64_t)n * 2 + 64 * 1024;            // always room for this flush with margin
  uint64_t want = max(floorB, t * s_cfg.minFreePct / 100);  // the configured reserve
  if (ageDue || force) s_ageChk[drv] = now;
  if (f < want || ageDue || force) f = cleanup(drv, f, want, s_cfg.keepDays && Net::timeSynced());

  bool ok = f >= floorB;
  if (!ok && !s_full[drv])
    EventLog::add(3, "Logger: %s is full (%.1f MB free, no old daily logs left to delete) - using the next drive",
                  Storage::key(drv), f / 1048576.0);
  else if (ok && s_full[drv])
    EventLog::add(1, "Logger: %s has free space again (%.1f MB)", Storage::key(drv), f / 1048576.0);
  s_full[drv] = !ok;
  return ok;
}

// ---------------------------------------------------------------------------
//  Power-loss repair: a cut in the middle of a write can leave half a row at the
//  end of the newest daily file. Once per drive per boot: cut the file back to
//  its last complete row, and after an unclean shutdown report the last saved row.
// ---------------------------------------------------------------------------
static bool s_tailChecked[Storage::COUNT] = {false};
static bool s_lastRowReported = false;

static void checkNewestFile(uint8_t drv) {
  s_tailChecked[drv] = true;
  String dir = Storage::realPath(drv, LOG_DIR);
  DIR *dp = opendir(dir.c_str());
  if (!dp) return;
  String newest;
  struct dirent *e;
  while ((e = readdir(dp)) != nullptr)
    if (e->d_type != DT_DIR && isDailyLog(e->d_name) && newest < e->d_name) newest = e->d_name;
  closedir(dp);
  if (!newest.length()) return;

  String p = dir + "/" + newest;
  struct stat st;
  if (stat(p.c_str(), &st) != 0 || st.st_size <= 0) return;
  size_t size = st.st_size;
  size_t chunk = min<size_t>(size, 1024);
  char buf[1025];
  FILE *f = fopen(p.c_str(), "r");
  if (!f) return;
  size_t got = (fseek(f, size - chunk, SEEK_SET) == 0) ? fread(buf, 1, chunk, f) : 0;
  fclose(f);
  if (!got) return;
  buf[got] = 0;

  int lastNl = -1;  // last '\n' in the tail
  for (int i = (int)got - 1; i >= 0; i--)
    if (buf[i] == '\n') {
      lastNl = i;
      break;
    }
  if (lastNl >= 0 && lastNl != (int)got - 1) {  // ends with a partial row -> cut it off
    size_t keep = size - got + lastNl + 1;
    unsigned cut = (unsigned)(size - keep);
    if (truncate(p.c_str(), keep) == 0) {
      EventLog::add(2, "Logger: %s on %s ended with a cut row (%u bytes, power loss during a write) - removed",
                    newest.c_str(), Storage::key(drv), cut);
    } else {  // can't truncate: at least end the broken row so new rows start on their own line
      FILE *a = fopen(p.c_str(), "a");
      if (a) {
        fputc('\n', a);
        fclose(a);
      }
      EventLog::add(2, "Logger: %s on %s ended with a cut row (%u bytes) - closed with a newline", newest.c_str(),
                    Storage::key(drv), cut);
    }
    got = lastNl + 1;
    buf[got] = 0;
  }

  if (PowerGuard::uncleanBoot() && !s_lastRowReported && got > 1) {
    // start of the last complete row = its timestamp
    int start = (int)got - 2;
    while (start > 0 && buf[start - 1] != '\n') start--;
    char ts[24];
    strlcpy(ts, buf + start, sizeof(ts));
    char *comma = strchr(ts, ',');
    if (comma) *comma = 0;
    s_lastRowReported = true;
    EventLog::add(2, "Logger: last row saved before the %s: %s (%s on %s)", PowerGuard::lastEnd(), ts,
                  newest.c_str(), Storage::key(drv));
  }
}

// first drive in the order that is mounted and has room (runs cleanup as needed)
static uint8_t pickDrive(size_t n) {
  for (uint8_t i = 0; i < 3; i++) {
    uint8_t d = s_cfg.order[i];
    if (d < Storage::COUNT && Storage::mounted(d) && ensureSpace(d, n, false)) return d;
  }
  return Storage::NONE;
}

static FILE *openDay(uint8_t drv, const char *day /* "YYYY-MM-DD" or "" */) {
  char name[40];
  if (day[0]) snprintf(name, sizeof(name), LOG_DIR "/log_%s.csv", day);
  else snprintf(name, sizeof(name), LOG_DIR "/log_nodate.csv");
  strlcpy(s_lastFile, name, sizeof(s_lastFile));
  String rp = Storage::realPath(drv, name);
  struct stat st;
  bool isNew = stat(rp.c_str(), &st) != 0;
  FILE *f = fopen(rp.c_str(), "a");
  if (f && isNew) {
    fputs(CSV_HEADER, f);
    EventLog::add(0, "Logger: new file %s on %s", name, Storage::key(drv));
  }
  return f;
}

static void doFlush() {
  uint8_t drv = pickDrive(s_len);
  if (drv == Storage::NONE) {  // every mounted target is full - rows wait in RAM
    if (anyMounted()) strlcpy(s_lastErr, "all target drives are full - data kept in RAM", sizeof(s_lastErr));
    return;
  }

  // 1) snapshot the buffer (RAM read)
  xSemaphoreTake(s_bufMtx, portMAX_DELAY);
  size_t n = s_len;
  uint32_t rows = s_rows;
  char *snap = n ? (char *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM) : nullptr;
  if (n && !snap) snap = (char *)malloc(n);
  if (snap) memcpy(snap, s_buf, n);
  if (snap) s_flushing = true;
  xSemaphoreGive(s_bufMtx);
  if (!n) {
    s_lastFlushMs = millis();
    return;
  }
  if (!snap) {
    strlcpy(s_lastErr, "out of memory for flush", sizeof(s_lastErr));
    return;
  }
  StatusLed::ramActivity(false);

  // 2) write rows to the target drive, one file per day (row's date)
  uint32_t t0 = millis();
  mkdir(Storage::realPath(drv, LOG_DIR).c_str(), 0775);
  bool ok = true;
  int err = 0;
  FILE *f = nullptr;
  char curDay[11] = "#";
  size_t pos = 0;
  while (pos < n && ok) {
    char *nl = (char *)memchr(snap + pos, '\n', n - pos);
    size_t lineLen = (nl ? (size_t)(nl - (snap + pos)) + 1 : n - pos);
    const char *line = snap + pos;
    char day[11] = "";
    if (lineLen > 10 && line[4] == '-' && line[7] == '-') {
      memcpy(day, line, 10);
      day[10] = 0;
    }
    if (strcmp(day, curDay) != 0) {
      if (f) fclose(f);
      f = openDay(drv, day);
      strlcpy(curDay, day, sizeof(curDay));
      if (!f) {
        err = errno;
        ok = false;
        break;
      }
    }
    if (fwrite(line, 1, lineLen, f) != lineLen) {
      err = errno;
      ok = false;
    }
    pos += lineLen;
    if ((pos & 0x3FFF) < lineLen) StatusLed::ramActivity(false);  // keep the RAM-read colour alive on big flushes
  }
  if (f && fclose(f) != 0 && ok) {  // buffered data is written on close
    err = errno;
    ok = false;
  }
  free(snap);

  // 3) remove the written part from RAM (rows added meanwhile stay)
  xSemaphoreTake(s_bufMtx, portMAX_DELAY);
  if (ok) {
    memmove(s_buf, s_buf + n, s_len - n);
    s_len -= n;
    s_rows -= rows;
  }
  s_flushing = false;
  xSemaphoreGive(s_bufMtx);

  if (ok) {
    s_lastFlushDur = millis() - t0;
    s_lastFlushMs = millis();
    s_lastFlushTs = nowTs();
    s_lastFlushRows = rows;
    s_lastFlushBytes = n;
    s_flushes++;
    s_usbRows += rows;
    s_usbBytes += n;
    s_lastErr[0] = 0;
    if (s_fails) EventLog::add(1, "Logger: writing to %s works again (after %lu failed attempts)", Storage::key(drv),
                               (unsigned long)s_fails);
    s_fails = 0;
    if (s_lastDrv != drv && s_lastDrv != Storage::NONE)
      EventLog::add(2, "Logger: writing to %s now (was %s)", Storage::key(drv), Storage::key(s_lastDrv));
    s_lastDrv = drv;
    s_drvRows[drv] += rows;
    Storage::noteIo(drv, true, n);
    Storage::markDirty(drv);
    if (rows > 1) EventLog::add(0, "Logger: RAM -> %s %lu rows (%.1f KB) in %lu ms", Storage::key(drv),
                                (unsigned long)rows, n / 1024.0f, (unsigned long)s_lastFlushDur);
  } else {
    bool full = err == ENOSPC;
    snprintf(s_lastErr, sizeof(s_lastErr), "%s %s - data kept in RAM", full ? "no space on" : "write failed on",
             Storage::key(drv));
    if (full) {  // free-space cache said OK but the drive is full: force a cleanup on the next try
      Storage::markDirty(drv);
      s_spaceChk[drv] = 0;
      s_cleanAt[drv] = 0;
    }
    s_fails++;
    // retry after 1, 2, 4 ... 60 s instead of every 500 ms
    uint32_t backoff = min<uint32_t>(1000UL << min<uint32_t>(s_fails - 1, 6), 60000UL);
    s_retryAt = millis() + backoff;
    if (s_fails == 1 || millis() - s_lastFailLog > 600000UL) {  // first failure, then a reminder every 10 min
      s_lastFailLog = millis();
      EventLog::add(3, "Logger: %s (%s, attempt %lu, next try in %lus)", s_lastErr, strerror(err),
                    (unsigned long)s_fails, (unsigned long)(backoff / 1000));
    }
  }
}

static bool flushDue() {
  if (s_len == 0) return false;
  if (s_flushReq) return true;
  if (s_fails && (int32_t)(millis() - s_retryAt) < 0) return false;  // backing off after a failure
  if (s_cfg.flushSec == 0) return true;  // direct mode
  if (millis() - s_lastFlushMs >= s_cfg.flushSec * 1000UL) return true;
  if (s_cfg.flushKB && s_len >= (size_t)s_cfg.flushKB * 1024) return true;
  if (s_len >= s_cap * 9 / 10) return true;  // safety: never let the buffer overflow while a drive is present
  return false;
}

static void loggerTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
    // once per drive per boot, before the first write: repair a row cut by a power loss
    for (uint8_t i = 0; i < 3; i++) {
      uint8_t d = s_cfg.order[i];
      if (d < Storage::COUNT && !s_tailChecked[d] && Storage::mounted(d)) checkNewestFile(d);
    }
    if (s_cleanReq) {  // "clean now" from the portal: every mounted drive in the order
      s_cleanReq = false;
      for (uint8_t i = 0; i < 3; i++) {
        uint8_t d = s_cfg.order[i];
        if (d < Storage::COUNT && Storage::mounted(d)) ensureSpace(d, s_len, true);
      }
    }
    bool wasReq = s_flushReq;
    if (flushDue() && anyMounted()) {
      s_flushReq = false;
      doFlush();
    } else if (wasReq && s_len == 0) {
      s_flushReq = false;
      s_lastFlushMs = millis();
    } else if (wasReq && !anyMounted()) {
      s_flushReq = false;  // nothing we can do now - data stays in RAM
    } else {
      continue;
    }
    if (wasReq) xSemaphoreGive(s_flushDone);
  }
}

// ---------------------------------------------------------------------------
//  RAM append
// ---------------------------------------------------------------------------
static void appendRow(const char *line) {
  size_t need = strlen(line);
  xSemaphoreTake(s_bufMtx, portMAX_DELAY);
  if (need > s_cap) {
    xSemaphoreGive(s_bufMtx);
    return;
  }
  if (s_len + need > s_cap) {
    if (s_flushing) {  // can't move data while it is being written
      s_dropped++;
      xSemaphoreGive(s_bufMtx);
      return;
    }
    // drop the oldest rows until the new one fits
    size_t cut = 0;
    while (s_len - cut + need > s_cap && cut < s_len) {
      char *nl = (char *)memchr(s_buf + cut, '\n', s_len - cut);
      cut = nl ? (size_t)(nl - s_buf) + 1 : s_len;
      s_dropped++;
      if (s_rows) s_rows--;
    }
    memmove(s_buf, s_buf + cut, s_len - cut);
    s_len -= cut;
  }
  memcpy(s_buf + s_len, line, need);
  s_len += need;
  s_rows++;
  s_ramRowsTotal++;
  xSemaphoreGive(s_bufMtx);
  StatusLed::ramActivity(true);

  if (s_cfg.flushSec == 0 || (s_cfg.flushKB && s_len >= (size_t)s_cfg.flushKB * 1024)) xTaskNotifyGive(s_task);
}

// one CSV row with millisecond timestamps
static void buildRow(char *out, size_t len) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  bool synced = Net::timeSynced();
  char dt[32] = "-";
  if (synced) {
    struct tm t;
    time_t sec = tv.tv_sec;
    localtime_r(&sec, &t);
    size_t n = strftime(dt, sizeof(dt), "%Y-%m-%d %H:%M:%S", &t);
    snprintf(dt + n, sizeof(dt) - n, ".%03ld", (long)(tv.tv_usec / 1000));
  }
  uint64_t upMs = esp_timer_get_time() / 1000;
  Slow sl;
  memcpy(&sl, (const void *)&s_slow, sizeof(sl));
  snprintf(out, len, "%s,%lu,%llu.%03llu,%.1f,%lu,%lu,%d,%.1f,%.1f,%.2f,%.1f,%.1f,%.1f,%.1f\n", dt,
           (unsigned long)(synced ? tv.tv_sec : upMs / 1000), upMs / 1000, upMs % 1000, sl.tempC,
           (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), sl.rssi, sl.rKBs, sl.wKBs, sl.usedPct,
           sl.eRd, sl.eWr, sl.fRd, sl.fWr);
}

// Dedicated sampler: row -> RAM every sampleMs (down to 10 ms = 100 rows/s).
// Re-configuration notifies this task so a long wait is cut short.
static void samplerTask(void *) {
  uint32_t next = millis();
  for (;;) {
    if (!s_cfg.en) {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
      next = millis();
      continue;
    }
    int32_t wait = (int32_t)(next - millis());
    if (wait > 0 && ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait)) > 0) {
      next = millis();  // settings changed -> start a fresh schedule now
      continue;
    }
    char line[220];
    buildRow(line, sizeof(line));
    appendRow(line);
    uint32_t period = s_cfg.sampleMs;
    next += period;
    // fell far behind (e.g. a long flush blocked the CPU) -> resync instead of bursting
    if ((int32_t)(millis() - next) > (int32_t)(period * 5 + 50)) next = millis() + period;
  }
}

// ---------------------------------------------------------------------------
void begin() {
  s_histMtx = xSemaphoreCreateMutex();
  s_bufMtx = xSemaphoreCreateMutex();
  s_flushDone = xSemaphoreCreateBinary();
  s_hist = (Sample *)heap_caps_calloc(HISTORY_POINTS, sizeof(Sample), MALLOC_CAP_SPIRAM);
  if (!s_hist) s_hist = (Sample *)calloc(120, sizeof(Sample));

  Preferences p;
  p.begin("logger", true);
  s_cfg.en = p.getBool("en", false);
  // "intms" (v1.3+) - migrate the old seconds setting "int"
  s_cfg.sampleMs = p.isKey("intms") ? p.getUInt("intms") : p.getUInt("int", LOG_DEFAULT_INTERVAL) * 1000;
  s_cfg.flushSec = p.getUInt("flush", 60);
  s_cfg.flushKB = p.getUInt("flushkb", 0);
  s_cfg.maxKB = p.getUInt("maxkb", 256);
  String ord = p.getString("order", "usb,emmc,flash");
  s_cfg.minFreePct = p.getUChar("minfree", 10);
  s_cfg.keepDays = p.getUShort("keepdays", 0);
  p.end();
  for (uint8_t i = 0; i < 3; i++) s_cfg.order[i] = Storage::NONE;
  {
    uint8_t n = 0;
    int st = 0;
    while (st <= (int)ord.length() && n < 3) {
      int c = ord.indexOf(',', st);
      if (c < 0) c = ord.length();
      uint8_t id;
      if (Storage::parse(ord.substring(st, c), id)) s_cfg.order[n++] = id;
      st = c + 1;
    }
    if (!n) s_cfg.order[0] = Storage::USB;
  }
  if (!psramFound() && s_cfg.maxKB > 32) s_cfg.maxKB = 32;
  if (s_cfg.maxKB > LOG_MAX_BUF_KB) s_cfg.maxKB = LOG_MAX_BUF_KB;

  xSemaphoreTake(s_bufMtx, portMAX_DELAY);
  allocBuffer(s_cfg.maxKB);
  xSemaphoreGive(s_bufMtx);
  s_lastFlushMs = millis();
  xTaskCreatePinnedToCore(loggerTask, "logger", 6144, nullptr, 2, &s_task, 1);
  xTaskCreatePinnedToCore(samplerTask, "lgsample", 4096, nullptr, 4, &s_sampler, 1);
}

Sample tick() {
  Sample s;
  s.ts = nowTs();
  s.tempC = temperatureRead();
  s.heapKB = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
  s.psramKB = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
  s.rssi = (int8_t)Net::rssi();
  s.rKBs = Storage::readKBs(Storage::USB);
  s.wKBs = Storage::writeKBs(Storage::USB);
  s.eRd = Storage::readKBs(Storage::EMMC);
  s.eWr = Storage::writeKBs(Storage::EMMC);
  s.fRd = Storage::readKBs(Storage::FLASH);
  s.fWr = Storage::writeKBs(Storage::FLASH);
  uint8_t t = target();
  s.usedPct = Storage::usedPct(t == Storage::NONE ? Storage::USB : t);

  // hand the slow values to the fast sampler task
  Slow sl = {s.tempC, s.rssi, s.rKBs, s.wKBs, s.usedPct, s.eRd, s.eWr, s.fRd, s.fWr};
  memcpy((void *)&s_slow, &sl, sizeof(sl));
  s.bufKB = s_len / 1024.0f;

  xSemaphoreTake(s_histMtx, portMAX_DELAY);
  uint32_t cap = histCap();
  s_hist[s_head] = s;
  s_head = (s_head + 1) % cap;
  if (s_count < (int)cap) s_count++;
  xSemaphoreGive(s_histMtx);
  return s;
}

void sampleToJson(const Sample &s, JsonObject o) {
  o["t"] = s.ts;
  o["temp"] = roundf(s.tempC * 10) / 10;
  o["heap"] = s.heapKB;
  o["psram"] = s.psramKB;
  o["rssi"] = s.rssi;
  o["rd"] = roundf(s.rKBs * 10) / 10;
  o["wr"] = roundf(s.wKBs * 10) / 10;
  o["used"] = roundf(s.usedPct * 100) / 100;
  o["buf"] = roundf(s.bufKB * 100) / 100;
  o["erd"] = roundf(s.eRd * 10) / 10;
  o["ewr"] = roundf(s.eWr * 10) / 10;
  o["frd"] = roundf(s.fRd * 10) / 10;
  o["fwr"] = roundf(s.fWr * 10) / 10;
}

void historyToJson(JsonArray arr, uint32_t maxPoints) {
  xSemaphoreTake(s_histMtx, portMAX_DELAY);
  uint32_t cap = histCap();
  uint32_t n = min((uint32_t)s_count, maxPoints);
  int start = (s_head - (int)n + (int)cap) % (int)cap;
  for (uint32_t i = 0; i < n; i++) {
    const Sample &s = s_hist[(start + i) % cap];
    // compact array form: [t,temp,heap,psram,rssi,rd,wr,used,buf,erd,ewr,frd,fwr]
    JsonArray a = arr.add<JsonArray>();
    a.add(s.ts);
    a.add(roundf(s.tempC * 10) / 10);
    a.add(s.heapKB);
    a.add(s.psramKB);
    a.add(s.rssi);
    a.add(roundf(s.rKBs * 10) / 10);
    a.add(roundf(s.wKBs * 10) / 10);
    a.add(roundf(s.usedPct * 100) / 100);
    a.add(roundf(s.bufKB * 100) / 100);
    a.add(roundf(s.eRd * 10) / 10);
    a.add(roundf(s.eWr * 10) / 10);
    a.add(roundf(s.fRd * 10) / 10);
    a.add(roundf(s.fWr * 10) / 10);
  }
  xSemaphoreGive(s_histMtx);
}

Config config() { return s_cfg; }
bool enabled() { return s_cfg.en; }

void configure(const Config &in) {
  Config c = in;
  c.sampleMs = constrain(c.sampleMs, 10UL, 3600000UL);
  c.flushSec = constrain(c.flushSec, 0UL, 86400UL);
  c.maxKB = constrain(c.maxKB, 8UL, psramFound() ? (unsigned long)LOG_MAX_BUF_KB : 32UL);
  if (c.flushKB >= c.maxKB) c.flushKB = c.maxKB * 3 / 4;
  c.minFreePct = min<uint8_t>(c.minFreePct, 50);
  c.keepDays = min<uint16_t>(c.keepDays, 3650);
  if (c.minFreePct != s_cfg.minFreePct || c.keepDays != s_cfg.keepDays) {
    EventLog::add(1, "Logger space management: keep %u%% free, keep days %u%s", c.minFreePct, c.keepDays,
                  c.keepDays ? "" : " (forever)");
    for (uint8_t i = 0; i < Storage::COUNT; i++) s_spaceChk[i] = s_ageChk[i] = s_cleanAt[i] = 0;  // apply now
  }

  if (c.en != s_cfg.en) EventLog::add(1, "Data logger %s", c.en ? "started" : "stopped");
  if (c.maxKB != s_cfg.maxKB) {
    if (s_len > (size_t)c.maxKB * 1024) flushNow(true);  // try to save before shrinking
    xSemaphoreTake(s_bufMtx, portMAX_DELAY);
    if (!s_flushing && !allocBuffer(c.maxKB)) c.maxKB = s_cfg.maxKB;
    xSemaphoreGive(s_bufMtx);
  }
  bool stopping = s_cfg.en && !c.en;
  s_cfg = c;
  if (s_sampler) xTaskNotifyGive(s_sampler);  // restart the sampling schedule now
  if (stopping) flushNow(false);              // write what is left

  EventLog::add(0, "Logger config: row every %lu ms, RAM->drive %s%lus, at %lu KB, buffer %lu KB",
                (unsigned long)c.sampleMs, c.flushSec ? "every " : "direct ", (unsigned long)c.flushSec,
                (unsigned long)c.flushKB, (unsigned long)c.maxKB);
  Preferences p;
  p.begin("logger", false);
  p.putBool("en", c.en);
  p.putUInt("intms", c.sampleMs);
  p.putUInt("flush", c.flushSec);
  p.putUInt("flushkb", c.flushKB);
  p.putUInt("maxkb", c.maxKB);
  String ord;
  for (uint8_t i = 0; i < 3; i++)
    if (c.order[i] < Storage::COUNT) ord += String(ord.length() ? "," : "") + Storage::key(c.order[i]);
  p.putString("order", ord);
  p.putUChar("minfree", c.minFreePct);
  p.putUShort("keepdays", c.keepDays);
  p.end();
  xTaskNotifyGive(s_task);
}

bool flushNow(bool wait, uint32_t timeoutMs) {
  if (!s_task) return false;
  xSemaphoreTake(s_flushDone, 0);  // clear stale signal
  s_flushReq = true;
  xTaskNotifyGive(s_task);
  if (!wait) return true;
  bool done = xSemaphoreTake(s_flushDone, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
  return done && s_len == 0;
}

void cleanupNow() {
  s_cleanReq = true;
  if (s_task) xTaskNotifyGive(s_task);
}

void clearBuffer() {
  xSemaphoreTake(s_bufMtx, portMAX_DELAY);
  if (!s_flushing) {
    EventLog::add(2, "Logger: RAM buffer cleared (%lu rows discarded)", (unsigned long)s_rows);
    s_len = 0;
    s_rows = 0;
  }
  xSemaphoreGive(s_bufMtx);
  s_lastFlushMs = millis();
}

String bufferTail(uint32_t rows) {
  String out;
  xSemaphoreTake(s_bufMtx, portMAX_DELAY);
  if (s_len) {
    // walk backwards to find the start of the last N rows
    size_t start = s_len - 1;  // last char is '\n'
    uint32_t found = 0;
    while (start > 0) {
      if (s_buf[start - 1] == '\n' && ++found >= rows) break;
      start--;
    }
    out.reserve(s_len - start + 1);
    out.concat(s_buf + start, s_len - start);
  }
  xSemaphoreGive(s_bufMtx);
  StatusLed::ramActivity(false);
  return out;
}

void statusToJson(JsonObject o) {
  o["en"] = s_cfg.en;
  o["intms"] = s_cfg.sampleMs;
  o["flush"] = s_cfg.flushSec;
  o["flushkb"] = s_cfg.flushKB;
  o["maxkb"] = s_cfg.maxKB;
  o["ramRows"] = s_rows;
  o["ramBytes"] = (uint32_t)s_len;
  o["cap"] = (uint32_t)s_cap;
  o["flushing"] = (bool)s_flushing;
  uint32_t el = (millis() - s_lastFlushMs) / 1000;
  o["next"] = (s_cfg.flushSec && s_len) ? (el >= s_cfg.flushSec ? 0 : s_cfg.flushSec - el) : 0;
  o["sinceFlush"] = el;
  o["flushes"] = s_flushes;
  o["lastTs"] = s_lastFlushTs;
  o["lastRows"] = s_lastFlushRows;
  o["lastBytes"] = s_lastFlushBytes;
  o["lastMs"] = s_lastFlushDur;
  o["dropped"] = s_dropped;
  o["ramTotal"] = s_ramRowsTotal;
  o["rows"] = s_usbRows;
  o["usbBytes"] = s_usbBytes;
  o["file"] = s_lastFile;
  uint8_t t = target();
  o["waiting"] = s_len > 0 && t == Storage::NONE;
  o["target"] = t == Storage::NONE ? "" : Storage::key(t);
  o["lastDrv"] = s_lastDrv == Storage::NONE ? "" : Storage::key(s_lastDrv);
  JsonArray ord = o["order"].to<JsonArray>();
  for (uint8_t i = 0; i < 3; i++)
    if (s_cfg.order[i] < Storage::COUNT) ord.add(Storage::key(s_cfg.order[i]));
  JsonObject dr = o["drvRows"].to<JsonObject>();
  for (uint8_t i = 0; i < Storage::COUNT; i++) dr[Storage::key(i)] = s_drvRows[i];
  if (s_lastErr[0]) o["err"] = s_lastErr;
  o["fails"] = s_fails;
  // space management
  o["minfree"] = s_cfg.minFreePct;
  o["keepdays"] = s_cfg.keepDays;
  JsonArray full = o["full"].to<JsonArray>();
  for (uint8_t i = 0; i < Storage::COUNT; i++)
    if (s_full[i]) full.add(Storage::key(i));
  o["cleanFiles"] = s_cleanFiles;
  o["cleanBytes"] = s_cleanBytes;
  o["cleanLast"] = s_cleanLast;
  o["cleanTs"] = s_cleanLastTs;
  o["cleaning"] = (bool)s_cleanReq;
}

}  // namespace DataLogger
