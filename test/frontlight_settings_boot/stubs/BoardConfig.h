#pragma once

namespace BoardConfig {
constexpr int PIN_UNASSIGNED = -1;
struct FrontlightConfig {
  int colorSelectGpio = PIN_UNASSIGNED;
  unsigned enablePulseUs = 0;
  int monitorAdc = PIN_UNASSIGNED;
  unsigned restoreHoldoffMs = 0;
};
inline const struct {
  FrontlightConfig frontlight;
} ACTIVE;
}
