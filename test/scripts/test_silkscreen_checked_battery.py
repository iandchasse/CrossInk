"""The checked percentage uses Silkscreen's trusted view, without resampling."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument('--power-source', type=Path, default=ROOT / 'lib/hal/HalPowerManager.cpp')
args = parser.parse_args()
source = args.power_source.read_text('utf-8')
start = source.index('bool HalPowerManager::readBatteryPercentage(')
method = source[start:source.index('\n}', start) + 2]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
bool silkscreen = true;
struct BoardConfig { static bool isSilkscreen() { return silkscreen; } };
int rawReads = 0;
uint16_t cached = 75, raw = 100;
bool rawKnown = true;
struct BatteryMonitor {
  bool readPercentageChecked(uint16_t& value) const { ++rawReads; value = raw; return rawKnown; }
};
struct HalPowerManager {
  uint16_t getBatteryPercentage() const { return cached; }
  bool readBatteryPercentage(uint16_t& value) const;
};
''' + method + r'''
int main() {
  HalPowerManager power;
  uint16_t value = 42;
#if FREEINK_DEVICE_SILKSCREEN
  // Charging lift and recovered load voltage cannot replace the trusted view.
  assert(power.readBatteryPercentage(value) && value == 75 && rawReads == 0);
  raw = 0;
  assert(power.readBatteryPercentage(value) && value == 75 && rawReads == 0);
  cached = 0;
  assert(power.readBatteryPercentage(value) && value == 0 && rawReads == 0);
  cached = 100;
  assert(power.readBatteryPercentage(value) && value == 100 && rawReads == 0);
  cached = 101;
  value = 42;
  assert(!power.readBatteryPercentage(value) && value == 42 && rawReads == 0);
#endif
  // Other boards retain the checked SDK backend, including failed readings.
  silkscreen = false;
  raw = 63;
  assert(power.readBatteryPercentage(value) && value == 63 && rawReads == 1);
  rawKnown = false;
  assert(!power.readBatteryPercentage(value) && rawReads == 2);
  std::puts("PASS: trusted checked percentages, unknown vs0, no extra ADC, other-board backend unchanged");
}
'''
with tempfile.TemporaryDirectory(prefix='crossink-checked-battery-') as directory:
    work = Path(directory)
    cpp = work / 'checked.cpp'
    cpp.write_text(harness, encoding='utf-8')
    for profile in (0, 1):
        binary = work / f'checked-{profile}'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        f'-DFREEINK_DEVICE_SILKSCREEN={profile}', str(cpp), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
        print(f'Silkscreen={profile} passed', flush=True)
