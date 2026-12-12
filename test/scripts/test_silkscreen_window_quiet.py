"""Exercise production window refresh wrappers and battery quiet bookkeeping."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

def body(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

parser = argparse.ArgumentParser()
parser.add_argument('--hal-source', type=Path, default=ROOT / 'lib/hal/HalDisplay.cpp')
args = parser.parse_args()
source = args.hal_source.read_text('utf-8')
header = (ROOT / 'lib/hal/HalDisplay.h').read_text('utf-8')
methods = '\n'.join(body(source, signature) for signature in (
    'void HalDisplay::displayWindow(', 'bool HalDisplay::displayGrayscaleWindow('))
state_start = header.index('  std::atomic<uint32_t> firstPaint{0};')
state = header[state_start:header.index('\n#endif', state_start)]
getters = '\n'.join(body(header, signature) for signature in (
    'bool batteryRefreshActive()', 'bool batteryRefreshRecent('))
harness = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
uint32_t clockMs = 100;
uint32_t millis() { return clockMs; }
struct BoardConfig { static bool isSilkscreen() { return true; } };
namespace HalSpiBus { struct Lock {}; }
void duringRefresh();
bool grayResult = true;
struct EInkDisplay {
  void displayWindow(uint16_t, uint16_t, uint16_t, uint16_t, bool) { duringRefresh(); }
  bool displayGrayscaleWindow(uint16_t, uint16_t, uint16_t, uint16_t) {
    duringRefresh(); return grayResult;
  }
};
struct HalDisplay {
  void rejectPlainUiBaseline() {}  // X4 Pro-only bookkeeping is outside this quiet-window fixture.
  void displayWindow(uint16_t x, uint16_t y, uint16_t width, uint16_t height, bool turnOffScreen);
  bool displayGrayscaleWindow(uint16_t x, uint16_t y, uint16_t width, uint16_t height);
  EInkDisplay einkDisplay;
#if FREEINK_DEVICE_SILKSCREEN
''' + getters + '\n' + state + r'''
#endif
};
HalDisplay display;
int refreshes = 0;
void duringRefresh() {
  ++refreshes;
#if FREEINK_DEVICE_SILKSCREEN
  assert(display.batteryRefreshActive());
#endif
  ++clockMs;
}
''' + methods + r'''
void checkQuiet() {
#if FREEINK_DEVICE_SILKSCREEN
  assert(!display.batteryRefreshActive());
  assert(display.batteryRefreshRecent(clockMs, 2000));
  assert(display.batteryRefreshRecent(clockMs + 1999, 2000));
  assert(!display.batteryRefreshRecent(clockMs + 2000, 2000));
#endif
}
int main() {
  display.displayWindow(0, 0, 480, 24, true);
  checkQuiet();
  grayResult = true;
  assert(display.displayGrayscaleWindow(0, 24, 480, 24));
  checkQuiet();
  grayResult = false;
#if FREEINK_DEVICE_SILKSCREEN
  display.firstPaint.store(0);
#endif
  assert(!display.displayGrayscaleWindow(0, 48, 480, 24));
  checkQuiet();
#if FREEINK_DEVICE_SILKSCREEN
  assert(display.firstPaint.load() == 0);
#endif
  assert(refreshes == 3);
  std::puts("PASS: window refresh load, quiet interval, grayscale success/failure");
}
'''
with tempfile.TemporaryDirectory(prefix='crossink-window-quiet-') as directory:
    work = Path(directory)
    cpp = work / 'window.cpp'
    cpp.write_text(harness, encoding='utf-8')
    for profile in (0, 1):
        binary = work / f'window-{profile}'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra',
                        '-Werror', '-Wno-unused-variable', f'-DFREEINK_DEVICE_SILKSCREEN={profile}',
                        str(cpp), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
        print(f'Silkscreen={profile} passed', flush=True)
