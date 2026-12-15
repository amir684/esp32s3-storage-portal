#include "power_guard.h"
#include "event_log.h"

#include <Preferences.h>
#include <esp_system.h>

namespace PowerGuard {

static bool s_unclean = false;
static const char *s_lastEnd = "unknown";

void begin() {
  Preferences p;
  p.begin("sys", false);
  uint8_t flag = p.getUChar("clean", 2);  // 1 = orderly restart, 0 = was running, 2 = first boot with this feature
  p.putUChar("clean", 0);                 // we are running now - only markClean() sets it back
  p.end();

  esp_reset_reason_t r = esp_reset_reason();
  if (flag == 1) {
    s_lastEnd = "clean";
    return;
  }
  if (flag == 2) return;  // no history yet

  s_unclean = true;
  switch (r) {
    case ESP_RST_POWERON: s_lastEnd = "power loss"; break;
    case ESP_RST_BROWNOUT: s_lastEnd = "brownout (supply voltage dropped)"; break;
    case ESP_RST_PANIC: s_lastEnd = "crash (panic)"; break;
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: s_lastEnd = "watchdog (hang)"; break;
    case ESP_RST_EXT: s_lastEnd = "reset button / EN pin"; break;
    default: s_lastEnd = "restart without orderly shutdown"; break;
  }
  EventLog::add(3, "Previous run ended WITHOUT orderly shutdown: %s - files that were being written are checked",
                s_lastEnd);
}

bool uncleanBoot() { return s_unclean; }
const char *lastEnd() { return s_lastEnd; }

void markClean() {
  Preferences p;
  p.begin("sys", false);
  p.putUChar("clean", 1);
  p.end();
}

}  // namespace PowerGuard
