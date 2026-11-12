#pragma once

inline struct TestPowerManager {
  bool cutoff = false;
  bool lowBatteryCutoffTripped() const { return cutoff; }
} powerManager;
