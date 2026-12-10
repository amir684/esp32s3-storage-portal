#include "status_led.h"
#include "config.h"
#include <math.h>

namespace StatusLed {

static volatile Mode s_mode = Mode::AUTO;
static volatile State s_state = State::BOOT;
static volatile Fx s_fx = Fx::NONE;
static volatile uint32_t s_fxStart = 0;
static volatile uint32_t s_manual = 0x00FF60;
static volatile uint8_t s_bright = LED_DEFAULT_BRIGHT;
static volatile bool s_usageColor = false;
static volatile float s_usage = 0;
static volatile bool s_ap = false;
// last activity time per Act (USB r/w, RAM r/w, eMMC r/w, flash r/w)
static volatile uint32_t s_last[ACT_COUNT] = {0};
static volatile bool s_showRam = true;
static volatile uint32_t s_act[ACT_COUNT] = {0x00DCFF, 0xFF5A00, 0xFF2ACF, 0x8A2BFF,
                                             0x00FF90, 0xFFC400, 0x5078FF, 0xFF0060};
// how long one activity keeps the LED busy (ms)
static const uint16_t ACT_WIN[ACT_COUNT] = {90, 90, 180, 180, 90, 90, 120, 120};
static volatile uint32_t s_current = 0;

struct RGB {
  uint8_t r, g, b;
};

static RGB hsv(float h, float s, float v) {
  h = fmodf(h, 360.f);
  if (h < 0) h += 360.f;
  float c = v * s, x = c * (1 - fabsf(fmodf(h / 60.f, 2) - 1)), m = v - c;
  float r = 0, g = 0, b = 0;
  if (h < 60) { r = c; g = x; }
  else if (h < 120) { r = x; g = c; }
  else if (h < 180) { g = c; b = x; }
  else if (h < 240) { g = x; b = c; }
  else if (h < 300) { r = x; b = c; }
  else { r = c; b = x; }
  return {(uint8_t)((r + m) * 255), (uint8_t)((g + m) * 255), (uint8_t)((b + m) * 255)};
}

static RGB scale(RGB c, float k) {
  if (k < 0) k = 0;
  if (k > 1) k = 1;
  return {(uint8_t)(c.r * k), (uint8_t)(c.g * k), (uint8_t)(c.b * k)};
}

static RGB toRgb(uint32_t v) { return {(uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}; }

static float breathe(uint32_t t, uint32_t period) {
  float p = (t % period) / (float)period;
  return 0.08f + 0.92f * (0.5f - 0.5f * cosf(p * 2 * PI));
}

static void out(RGB c) {
  // brightness + mild gamma
  float k = s_bright / 255.f;
  auto g = [&](uint8_t v) -> uint8_t {
    float f = (v / 255.f);
    return (uint8_t)(powf(f, 2.0f) * 255.f * k + 0.5f);
  };
  RGB o = {g(c.r), g(c.g), g(c.b)};
  static RGB last = {1, 2, 3};
  if (o.r != last.r || o.g != last.g || o.b != last.b) {
    rgbLedWriteOrdered(LED_PIN, LED_COLOR_ORDER, o.r, o.g, o.b);
    last = o;
  }
  s_current = ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b;
}

static RGB usageRgb() {
  // 0% -> green (120deg), 100% -> red (0deg)
  float u = s_usage;
  if (u < 0) u = 0;
  if (u > 100) u = 100;
  return hsv(120.f * (1.f - u / 100.f), 1, 1);
}

static bool renderFx(uint32_t now, RGB &c) {
  if (s_fx == Fx::NONE) return false;
  uint32_t t = now - s_fxStart;
  switch (s_fx) {
    case Fx::CONNECT:
      if (t > 1600) break;
      c = hsv(t * 0.9f, 1, 1);
      return true;
    case Fx::DISCONNECT:
      if (t > 1200) break;
      c = ((t / 200) % 2 == 0) ? RGB{255, 0, 0} : RGB{0, 0, 0};
      return true;
    case Fx::LOCATE:
      if (t > 6000) break;
      c = ((t / 70) % 2 == 0) ? RGB{255, 255, 255} : hsv(t * 0.5f, 1, 1);
      return true;
    case Fx::CELEBRATE:
      if (t > 2500) break;
      c = scale(hsv(t * 1.5f, 1, 1), 0.5f + 0.5f * sinf(t * 0.02f));
      return true;
    default:
      break;
  }
  s_fx = Fx::NONE;
  return false;
}

static void task(void *) {
  // boot test: R, G, B so you can verify LED pin + colour order
  const RGB seq[] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
  for (auto &c : seq) {
    out(c);
    vTaskDelay(pdMS_TO_TICKS(180));
  }
  for (;;) {
    uint32_t now = millis();
    RGB c = {0, 0, 0};

    if (renderFx(now, c)) {
      // one-shot effect has priority over everything
    } else if (s_mode == Mode::OFF) {
      c = {0, 0, 0};
    } else if (s_mode == Mode::MANUAL) {
      uint32_t m = s_manual;
      c = {(uint8_t)(m >> 16), (uint8_t)(m >> 8), (uint8_t)m};
    } else if (s_mode == Mode::RAINBOW) {
      c = hsv(now * 0.06f, 1, 1);
    } else {
      // AUTO
      // activity indicators (see Act)
      int idx[ACT_COUNT], n = 0;
      for (int i = 0; i < ACT_COUNT; i++) {
        if ((i == 2 || i == 3) && !s_showRam) continue;
        if (s_last[i] && now - s_last[i] < ACT_WIN[i]) idx[n++] = i;
      }
      if (n > 1) {
        // several at once (e.g. RAM read + eMMC write during a flush): cycle colours
        c = toRgb(s_act[idx[(now / 55) % n]]);
      } else if (n == 1) {
        int a = idx[0];
        RGB col = toRgb(s_act[a]);
        if (a == 2 || a == 3) {  // RAM: fading pulse
          c = scale(col, 0.35f + 0.65f * (1.0f - (now - s_last[a]) / (float)ACT_WIN[a]));
        } else if (a & 1) {      // drive write: fast strobe
          c = ((now / 30) % 2) ? col : scale(col, 0.15f);
        } else {                 // drive read: flicker
          c = ((now / 45) % 2) ? col : scale(col, 0.15f);
        }
      } else {
        switch (s_state) {
          case State::BOOT:
            c = scale({255, 255, 255}, breathe(now, 1200));
            break;
          case State::NO_DRIVE:
            c = s_ap ? scale({170, 0, 255}, breathe(now, 2600)) : scale({0, 60, 255}, breathe(now, 3000));
            break;
          case State::DETECTED:
            c = scale({255, 200, 0}, breathe(now, 400));
            break;
          case State::READY:
            c = s_usageColor ? usageRgb() : RGB{0, 255, 40};
            break;
          case State::ERROR:
            c = ((now / 300) % 2) ? RGB{255, 0, 0} : RGB{40, 0, 0};
            break;
        }
      }
    }
    out(c);
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void begin() {
  xTaskCreatePinnedToCore(task, "led", 3072, nullptr, 2, nullptr, 1);
}

void setMode(Mode m) { s_mode = m; }
Mode mode() { return s_mode; }
void setState(State s) { s_state = s; }
State state() { return s_state; }
void setManualColor(uint8_t r, uint8_t g, uint8_t b) { s_manual = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b; }
uint32_t manualColor() { return s_manual; }
void setBrightness(uint8_t b) { s_bright = b; }
uint8_t brightness() { return s_bright; }
void setUsageColor(bool en) { s_usageColor = en; }
bool usageColor() { return s_usageColor; }
void setUsagePercent(float p) { s_usage = p; }
void setApMode(bool ap) { s_ap = ap; }
void playFx(Fx fx) {
  s_fxStart = millis();
  s_fx = fx;
}
void activity(bool isWrite) { s_last[isWrite ? 1 : 0] = millis(); }
void ramActivity(bool isWrite) { s_last[isWrite ? 3 : 2] = millis(); }
void driveActivity(uint8_t drive, bool isWrite) {
  static const uint8_t base[3] = {0, 4, 6};
  if (drive < 3) s_last[base[drive] + (isWrite ? 1 : 0)] = millis();
}
void setActColor(Act a, uint32_t rgb) {
  if ((int)a < ACT_COUNT) s_act[(int)a] = rgb & 0xFFFFFF;
}
uint32_t actColor(Act a) { return (int)a < ACT_COUNT ? s_act[(int)a] : 0; }
void setShowRam(bool en) { s_showRam = en; }
bool showRam() { return s_showRam; }
uint32_t currentColor() { return s_current; }

const char *modeName() {
  switch (s_mode) {
    case Mode::AUTO: return "auto";
    case Mode::MANUAL: return "manual";
    case Mode::RAINBOW: return "rainbow";
    default: return "off";
  }
}
const char *stateName() {
  switch (s_state) {
    case State::BOOT: return "boot";
    case State::NO_DRIVE: return "no_drive";
    case State::DETECTED: return "detected";
    case State::READY: return "ready";
    default: return "error";
  }
}

}  // namespace StatusLed
