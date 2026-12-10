#include "event_log.h"
#include "config.h"
#include <time.h>
#include <stdio.h>
#include <sys/stat.h>

namespace EventLog {

struct Entry {
  uint32_t ts;     // epoch seconds if time is synced, else uptime seconds
  uint8_t level;
  char msg[160];
};

static Entry s_buf[EVENT_LOG_SIZE];
static int s_head = 0, s_count = 0;
static uint32_t s_counter = 0;
static SemaphoreHandle_t s_mtx = nullptr;
static Listener s_listener = nullptr;
static QueueHandle_t s_q = nullptr;
static char s_path[64] = "";
static uint32_t s_maxBytes = 0;
static volatile uint32_t s_pDropped = 0;

void begin() {
  if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
}

void setListener(Listener l) { s_listener = l; }
uint32_t counter() { return s_counter; }

static uint32_t nowTs() {
  time_t t = time(nullptr);
  if (t > 1700000000) return (uint32_t)t;
  return millis() / 1000;
}

void add(uint8_t level, const char *fmt, ...) {
  if (!s_mtx) begin();
  Entry e;
  e.ts = nowTs();
  e.level = level;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e.msg, sizeof(e.msg), fmt, ap);
  va_end(ap);

  static const char *lv[] = {"INFO", " OK ", "WARN", "ERR "};
  Serial.printf("[%s] %s\n", lv[level & 3], e.msg);

  xSemaphoreTake(s_mtx, portMAX_DELAY);
  s_buf[s_head] = e;
  s_head = (s_head + 1) % EVENT_LOG_SIZE;
  if (s_count < EVENT_LOG_SIZE) s_count++;
  s_counter++;
  xSemaphoreGive(s_mtx);

  if (s_listener) s_listener(e.level, e.ts, e.msg);
  if (s_q && e.level >= 1 && xQueueSend(s_q, &e, 0) != pdTRUE) s_pDropped++;
}

// ---- persistent copy (background task, never logs itself -> no recursion)
static void fmtLine(const Entry &e, char *out, size_t n) {
  static const char *lv[] = {"INFO", "OK  ", "WARN", "ERR "};
  char t[24];
  if (e.ts > 1700000000) {
    time_t tt = e.ts;
    struct tm tm;
    localtime_r(&tt, &tm);
    strftime(t, sizeof(t), "%Y-%m-%d %H:%M:%S", &tm);
  } else {
    snprintf(t, sizeof(t), "uptime %lus", (unsigned long)e.ts);
  }
  snprintf(out, n, "%s  %s  %s\n", t, lv[e.level & 3], e.msg);
}

static void persistTask(void *) {
  Entry e;
  char line[200];
  for (;;) {
    if (xQueueReceive(s_q, &e, portMAX_DELAY) != pdTRUE) continue;
    vTaskDelay(pdMS_TO_TICKS(200));  // let a burst collect, then write it in one open/close
    struct stat st;
    if (stat(s_path, &st) == 0 && (uint32_t)st.st_size > s_maxBytes) {
      char old[72];
      snprintf(old, sizeof(old), "%s.old", s_path);
      remove(old);
      rename(s_path, old);
    }
    FILE *f = fopen(s_path, "a");
    do {
      if (f) {
        fmtLine(e, line, sizeof(line));
        if (fputs(line, f) < 0) s_pDropped++;
      } else {
        s_pDropped++;  // file system not mounted (e.g. PC mode) - the RAM log still has it
      }
    } while (xQueueReceive(s_q, &e, 0) == pdTRUE);
    if (f) fclose(f);
  }
}

void persistTo(const char *path, uint32_t maxBytes) {
  if (s_q || !path || !*path) return;
  if (!s_mtx) begin();
  strlcpy(s_path, path, sizeof(s_path));
  s_maxBytes = maxBytes;
  char dir[64];
  strlcpy(dir, path, sizeof(dir));
  char *sl = strrchr(dir, '/');
  if (sl && sl != dir) {
    *sl = 0;
    mkdir(dir, 0777);
  }
  s_q = xQueueCreate(48, sizeof(Entry));
  if (!s_q) return;
  // events from this boot that happened before the file system was ready
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  int start = (s_head - s_count + EVENT_LOG_SIZE) % EVENT_LOG_SIZE;
  for (int i = 0; i < s_count; i++) {
    const Entry &x = s_buf[(start + i) % EVENT_LOG_SIZE];
    if (x.level >= 1) xQueueSend(s_q, &x, 0);
  }
  xSemaphoreGive(s_mtx);
  xTaskCreatePinnedToCore(persistTask, "evpersist", 4096, nullptr, 1, nullptr, 1);
}

const char *persistPath() { return s_path; }
uint32_t persistDropped() { return s_pDropped; }

void toJson(JsonArray arr) {
  if (!s_mtx) return;
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  int start = (s_head - s_count + EVENT_LOG_SIZE) % EVENT_LOG_SIZE;
  for (int i = 0; i < s_count; i++) {
    const Entry &e = s_buf[(start + i) % EVENT_LOG_SIZE];
    JsonObject o = arr.add<JsonObject>();
    o["t"] = e.ts;
    o["l"] = e.level;
    o["m"] = e.msg;
  }
  xSemaphoreGive(s_mtx);
}

}  // namespace EventLog
