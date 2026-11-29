#pragma once

#ifdef SIMULATOR

#include <cstdint>

// The simulator has no physical light. Keep the same stateful HAL contract so
// frontlight UI code can compile and be exercised without SDK PWM hardware.
class HalFrontlight {
 public:
  static HalFrontlight& getInstance() {
    static HalFrontlight instance;
    return instance;
  }

  void initializeHardware() {}
  void begin(const uint8_t brightness, const uint8_t warmth, const bool on) {
    lastBrightness = brightness > 100 ? 100 : brightness;
    lastWarmth = warmth > 100 ? 100 : warmth;
    lit = on;
  }
  constexpr bool present() const {
#ifdef SIMULATOR_DEVICE_X4_PRO
    return true;
#else
    return false;
#endif
  }
  constexpr bool hasColorTemperature() const {
#ifdef SIMULATOR_DEVICE_X4_PRO
    return true;
#else
    return false;
#endif
  }
  constexpr bool warmthIsSelection() const { return false; }
  constexpr bool hasColourSelect() const { return false; }
  static uint8_t normalizeBrightness(const uint8_t percent) { return percent > 100 ? 100 : percent; }
  static constexpr uint8_t brightnessStep() { return 1; }
  static uint8_t migrateLegacyBrightness(const uint8_t percent, bool = false) { return normalizeBrightness(percent); }
  constexpr bool startupBlocked() const { return false; }
  bool takeStartupNotice() { return false; }
  void updateRestore(uint32_t) {}
  void setBrightness(const uint8_t percent) { lastBrightness = percent > 100 ? 100 : percent; }
  void setWarmth(const uint8_t percent) { lastWarmth = percent > 100 ? 100 : percent; }
  void setOn(const bool on) { lit = on; }
  void setOutputSuspended(bool) {}
  uint8_t brightness() const { return lastBrightness; }
  uint8_t warmth() const { return lastWarmth; }
  bool isOn() const { return lit; }
  // No LED monitor or load probe: nothing faults, and every switch-on lights.
  constexpr bool fault() const { return false; }
  void update() {}
  constexpr bool switchOnPending() const { return false; }
  constexpr bool noLightFound() const { return false; }
  constexpr bool stringMissing(const bool) const { return false; }
  bool takeNoLightNotice() { return false; }
  bool takeRestoreNoLightNotice() { return false; }
  void prepareForSleep() {}

 private:
  uint8_t lastBrightness = 60;
  uint8_t lastWarmth = 50;
  bool lit = false;
};

#define Frontlight HalFrontlight::getInstance()

#else

#include <HalFrontlight.h>

#endif
