#pragma once
struct MockSettings {
  bool pluginsEnabled = true;
  unsigned long getSleepTimeoutMs() const { return 300000; }
};
inline MockSettings SETTINGS;
