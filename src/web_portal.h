#pragma once
#include <Arduino.h>
#include "data_logger.h"

namespace WebPortal {
void begin();
void loop();                                    // call often (pushes LED colour, cleans WS clients)
void broadcastTick(const DataLogger::Sample &s);  // call once per second
void loadLedSettings();
}  // namespace WebPortal
