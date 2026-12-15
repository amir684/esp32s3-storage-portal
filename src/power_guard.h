#pragma once
// Power-loss awareness (software only):
//  - a "clean shutdown" flag in NVS: cleared at boot, set right before every orderly restart
//    (OTA, reboot from the portal, USB mode change). Missing at the next boot = the previous run
//    ended without warning (power loss, brownout, crash) -> logged, and the logger repairs a
//    row that may have been cut in the middle.
#include <Arduino.h>

namespace PowerGuard {
void begin();            // call once early in setup(), after the persistent event log is attached
bool uncleanBoot();      // the previous run did not shut down in an orderly way
const char *lastEnd();   // "clean" / "power loss" / "crash" / "brownout" ...
void markClean();        // call right before an orderly restart
}  // namespace PowerGuard
