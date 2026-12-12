#pragma once

inline unsigned hostPowerChecks = 0;
inline unsigned hostBlockOnPowerCheck = 0;

struct HalPowerManager {
  bool firmwareUpdateBlockedByBattery() const {
    ++hostPowerChecks;
    return hostBlockOnPowerCheck != 0 && hostPowerChecks >= hostBlockOnPowerCheck;
  }
};
inline HalPowerManager powerManager;
