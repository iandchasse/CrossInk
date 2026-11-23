#pragma once

#include <FrontlightLoad.h>
#include <FrontlightStartup.h>

#include <cassert>
#include <cstdint>

inline uint32_t millis() { return 0; }

namespace frontlight_test {
inline bool fitted = true;
inline bool i2c = true;
inline bool warmChannel = true;
inline int begins = 0;
inline int writes = 0;
inline uint8_t brightness = 0;
inline uint8_t warmth = 0;
}  // namespace frontlight_test

class FrontlightManager {
 public:
  static uint8_t normalizeBrightness(uint8_t value) { return value > 100 ? 100 : value; }
  static uint8_t brightnessStep() { return 1; }
  static uint8_t migrateLegacyBrightness(uint8_t value, bool) { return normalizeBrightness(value); }
  void begin() { ++frontlight_test::begins; }
  bool startupBlocked() const { return false; }
  bool fault() const { return false; }
  void clearFault() {}
  bool restoreAllowed() const { return true; }
  bool blendsColour() const { return false; }
  bool stringMissing(bool) const { return false; }
  freeink::frontlight::Load load() const { return freeink::frontlight::Load::Present; }
  void prepareForSleep() {}
  bool present() const { return frontlight_test::fitted && (!frontlight_test::i2c || frontlight_test::begins != 0); }
  bool hasColorTemperature() const { return present() && frontlight_test::warmChannel; }
  void setBrightness(uint8_t value) {
    assert(frontlight_test::begins == 1);
    ++frontlight_test::writes;
    frontlight_test::brightness = value;
  }
  void setColorTemperature(uint8_t value) { frontlight_test::warmth = value; }
  uint8_t colorTemperature() const { return frontlight_test::warmth; }
};
