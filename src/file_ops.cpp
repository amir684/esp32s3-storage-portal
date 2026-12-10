#include "file_ops.h"
#include "event_log.h"
#include "storage.h"

#include <dirent.h>
#include <sys/stat.h>

#include <time.h>
#include <vector>
#include <algorithm>

extern "C" {
#include "ff.h"
}

namespace FileOps {

bool safePath(const String &p) {
  if (!p.length() || p[0] != '/') return false;
  if (p.indexOf("/../") >= 0 || p.endsWith("/..") || p.indexOf('\\') >= 0) return false;
  if (p.length() > 240) return false;
  return true;
}

String normPath(String p) {
  p.trim();
  if (!p.startsWith("/")) p = "/" + p;
  while (p.length() > 1 && p.endsWith("/")) p.remove(p.length() - 1);
  return p;
}

static uint32_t fatTimeToEpoch(WORD fdate, WORD ftime) {
  if (fdate == 0) return 0;
  struct tm t = {};
  t.tm_year = ((fdate >> 9) & 0x7F) + 80;
  t.tm_mon = ((fdate >> 5) & 0x0F) - 1;
  t.tm_mday = fdate & 0x1F;
  t.tm_hour = (ftime >> 11) & 0x1F;
  t.tm_min = (ftime >> 5) & 0x3F;
  t.tm_sec = (ftime & 0x1F) * 2;
  t.tm_isdst = -1;
  return (uint32_t)mktime(&t);
}

static String fatPath(const char *drive, const String &path) {
  String s = drive;  // "0:"
  s += path;         // "/dir"
  return s;
}

struct Entry {
  const char *name;
  bool dir, hidden;
  uint64_t size;
  uint32_t mtime;
};

// Iterate one directory. FAT drives: FatFs f_readdir (one pass, sizes included).
// Internal flash (LittleFS): POSIX readdir + stat.
template <typename F>
static bool forEach(uint8_t drv, const String &path, F cb, String *err = nullptr) {
  const char *fd = Storage::fatDrive(drv);
  if (Storage::isFat(drv)) {
    if (!fd) {
      if (err) *err = "drive not mounted";
      return false;
    }
    FF_DIR dir;
    FRESULT fr = f_opendir(&dir, fatPath(fd, path.length() ? path : "/").c_str());
    if (fr != FR_OK) {
      if (err) *err = "cannot open directory (" + String((int)fr) + ")";
      return false;
    }
    FILINFO *fi = (FILINFO *)malloc(sizeof(FILINFO));
    uint32_t n = 0;
    while (fi && f_readdir(&dir, fi) == FR_OK && fi->fname[0]) {
      Entry e = {fi->fname, (fi->fattrib & AM_DIR) != 0, (fi->fattrib & (AM_HID | AM_SYS)) != 0, (uint64_t)fi->fsize,
                 fatTimeToEpoch(fi->fdate, fi->ftime)};
      if (!cb(e)) break;
      if (++n % 64 == 0) vTaskDelay(1);
    }
    free(fi);
    f_closedir(&dir);
    return true;
  }
  if (!Storage::mounted(drv)) {
    if (err) *err = "drive not mounted";
    return false;
  }
  String base = Storage::realPath(drv, path.length() ? path : "/");
  while (base.length() > 1 && base.endsWith("/")) base.remove(base.length() - 1);
  DIR *d = opendir(base.c_str());
  if (!d) {
    if (err) *err = "cannot open directory";
    return false;
  }
  struct dirent *de;
  uint32_t n = 0;
  while ((de = readdir(d)) != nullptr) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    struct stat st = {};
    String fp = base + "/" + de->d_name;
    stat(fp.c_str(), &st);
    Entry e = {de->d_name, S_ISDIR(st.st_mode), false, (uint64_t)st.st_size, (uint32_t)st.st_mtime};
    if (!cb(e)) break;
    if (++n % 32 == 0) vTaskDelay(1);
  }
  closedir(d);
  return true;
}

bool list(uint8_t drv, const String &path, JsonDocument &doc, String &err) {
  doc["drv"] = Storage::key(drv);
  doc["path"] = path;
  JsonArray items = doc["items"].to<JsonArray>();
  return forEach(
      drv, path,
      [&](const Entry &e) {
        JsonObject o = items.add<JsonObject>();
        o["n"] = e.name;
        o["d"] = e.dir;
        o["s"] = e.dir ? 0 : e.size;
        o["t"] = e.mtime;
        if (e.hidden) o["h"] = true;
        return true;
      },
      &err);
}

// ---------------------------------------------------------------------------
//  Background jobs
// ---------------------------------------------------------------------------
struct Cat {
  const char *name;
  const char *exts;  // space separated, surrounded by spaces
  uint64_t bytes;
  uint32_t files;
};

static Cat s_cats[] = {
    {"images", " jpg jpeg png gif bmp webp svg ico heic tif tiff raw ", 0, 0},
    {"video", " mp4 mkv avi mov wmv webm m4v mpg mpeg 3gp ", 0, 0},
    {"audio", " mp3 wav flac aac ogg m4a wma opus ", 0, 0},
    {"docs", " pdf doc docx xls xlsx ppt pptx txt md csv json xml html htm rtf odt ods log ini cfg ", 0, 0},
    {"archives", " zip rar 7z tar gz bz2 xz iso img bin ", 0, 0},
    {"code", " c h cpp hpp py js ts ino java cs go rs sh bat ps1 css ", 0, 0},
    {"apps", " exe msi apk dmg deb rpm dll so ", 0, 0},
    {"other", "", 0, 0},
};
static const int NCATS = sizeof(s_cats) / sizeof(s_cats[0]);

struct BigFile {
  String path;
  uint64_t size;
};

static volatile bool s_running = false;
static Job s_job = Job::NONE;
static String s_query;
static uint32_t s_files = 0, s_dirs = 0, s_scanned = 0, s_t0 = 0, s_elapsed = 0;
static uint64_t s_totalBytes = 0;
static std::vector<BigFile> s_big;      // top 10 biggest
static std::vector<BigFile> s_results;  // search results
static String s_error;
static SemaphoreHandle_t s_mtx = nullptr;

static int catOf(const char *name) {
  const char *dot = strrchr(name, '.');
  if (!dot || !dot[1]) return NCATS - 1;
  char ext[12];
  size_t i = 0;
  for (const char *p = dot + 1; *p && i < sizeof(ext) - 3; p++) ext[i++] = tolower(*p);
  ext[i] = 0;
  char pat[16];
  snprintf(pat, sizeof(pat), " %s ", ext);
  for (int c = 0; c < NCATS - 1; c++)
    if (strstr(s_cats[c].exts, pat)) return c;
  return NCATS - 1;
}

static bool icontains(const char *hay, const String &needle) {
  size_t n = needle.length();
  if (!n) return false;
  for (const char *h = hay; *h; h++) {
    size_t i = 0;
    while (i < n && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) i++;
    if (i == n) return true;
  }
  return false;
}

static uint8_t s_drv = 0;

static void walk(const String &path, int depth) {
  if (depth > 16 || !Storage::mounted(s_drv)) return;
  std::vector<String> subdirs;
  forEach(s_drv, path.length() ? path : "/", [&](const Entry &e) {
    s_scanned++;
    String child = path + "/" + e.name;
    if (s_job == Job::SEARCH && icontains(e.name, s_query) && s_results.size() < 300) {
      xSemaphoreTake(s_mtx, portMAX_DELAY);
      s_results.push_back({child + (e.dir ? "/" : ""), e.size});
      xSemaphoreGive(s_mtx);
    }
    if (e.dir) {
      s_dirs++;
      subdirs.push_back(child);
    } else {
      s_files++;
      s_totalBytes += e.size;
      if (s_job == Job::ANALYZE) {
        int c = catOf(e.name);
        s_cats[c].bytes += e.size;
        s_cats[c].files++;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        if (s_big.size() < 10 || e.size > s_big.back().size) {
          s_big.push_back({child, e.size});
          std::sort(s_big.begin(), s_big.end(), [](const BigFile &a, const BigFile &b) { return a.size > b.size; });
          if (s_big.size() > 10) s_big.pop_back();
        }
        xSemaphoreGive(s_mtx);
      }
    }
    return true;
  });
  for (auto &d : subdirs) walk(d, depth + 1);
}

static void jobTask(void *) {
  if (Storage::mounted(s_drv)) walk("", 0);
  else s_error = "drive not mounted";
  s_elapsed = millis() - s_t0;
  if (s_job == Job::ANALYZE)
    EventLog::add(0, "Disk analysis: %lu files, %lu folders in %.1f s", (unsigned long)s_files, (unsigned long)s_dirs,
                  s_elapsed / 1000.0f);
  s_running = false;
  vTaskDelete(nullptr);
}

static bool start(uint8_t drv, Job j) {
  if (s_running || !Storage::mounted(drv)) return false;
  s_drv = drv;
  if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
  s_job = j;
  s_files = s_dirs = s_scanned = 0;
  s_totalBytes = 0;
  for (auto &c : s_cats) c.bytes = c.files = 0;
  s_big.clear();
  s_results.clear();
  s_error = "";
  s_t0 = millis();
  s_elapsed = 0;
  s_running = true;
  if (xTaskCreatePinnedToCore(jobTask, "fsjob", 12288, nullptr, 2, nullptr, 1) != pdPASS) {
    s_running = false;
    return false;
  }
  return true;
}

bool startAnalyze(uint8_t drv) { return start(drv, Job::ANALYZE); }
bool startSearch(uint8_t drv, const String &q) {
  if (q.length() < 1) return false;
  s_query = q;
  return start(drv, Job::SEARCH);
}

void jobToJson(JsonDocument &doc) {
  doc["job"] = s_job == Job::ANALYZE ? "analyze" : s_job == Job::SEARCH ? "search" : "none";
  doc["running"] = (bool)s_running;
  doc["drv"] = Storage::key(s_drv);
  doc["files"] = s_files;
  doc["dirs"] = s_dirs;
  doc["scanned"] = s_scanned;
  doc["bytes"] = s_totalBytes;
  doc["ms"] = s_running ? millis() - s_t0 : s_elapsed;
  if (s_error.length()) doc["error"] = s_error;
  if (!s_mtx) return;
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  if (s_job == Job::ANALYZE) {
    JsonArray cats = doc["cats"].to<JsonArray>();
    for (auto &c : s_cats) {
      JsonObject o = cats.add<JsonObject>();
      o["name"] = c.name;
      o["bytes"] = c.bytes;
      o["files"] = c.files;
    }
    JsonArray big = doc["big"].to<JsonArray>();
    for (auto &b : s_big) {
      JsonObject o = big.add<JsonObject>();
      o["p"] = b.path;
      o["s"] = b.size;
    }
  } else if (s_job == Job::SEARCH) {
    doc["q"] = s_query;
    JsonArray r = doc["results"].to<JsonArray>();
    for (auto &b : s_results) {
      JsonObject o = r.add<JsonObject>();
      o["p"] = b.path;
      o["s"] = b.size;
    }
  }
  xSemaphoreGive(s_mtx);
}

}  // namespace FileOps
