"""Run production isolated recovery routing, battery decisions and sleep ownership."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument('--main-source', type=Path, default=ROOT / 'src/main.cpp')
args = parser.parse_args()
source = args.main_source.read_text('utf-8')


def function(marker):
    start = source.index(marker)
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end] + '\n'


loop = function('void loop()')
assert loop.index('mappedInputManager.update();') < loop.index('renderwatchdog::noteLoopPass();')
assert loop.index('renderwatchdog::noteLoopPass();') < loop.index('if (isolatedBoot)')
assert '!isolatedBoot && checkBatteryCapacity' in loop
prefix = loop[:loop.index('#if SILKSCREEN_BATLOG\n  tickBatteryLog();')] + '}\n'
production = ''.join(function(marker) for marker in (
    'static void noteBatteryInput()', 'static bool buttonOrTouchActivity()',
    'static void sleepIsolatedBoot(', 'static bool userTimeoutGoverns(',
    'static void sleepOnBatteryAwakeLimits(', 'static void loopIsolatedBoot()',
)) + prefix

harness = r'''
#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include "util/RenderWatchdog.h"
#define LOG_INF(...) do {} while (0)
#define LOG_ERR(...) do {} while (0)
struct Sleeping {};
struct State {
  unsigned long now = 1000, lastInput = 0, lastSample = 0;
  bool low = false, usb = false, input = false, released = false, held = false, storageOk = true;
  bool ceiling = false, cap = false, busy = false;
  int samples = 0, polls = 0, loops = 0, updates = 0, health = 0, heartbeats = 0;
  int marks = 0, popups = 0, stops = 0, sleeps = 0, normalWrites = 0, calibrations = 0;
} state;
unsigned long millis() { return state.now; }
void delay(unsigned long ms) { state.now += ms; }
namespace renderwatchdog {
Stamp sleepStamp;
void beginSleepEntry() { ++state.marks; sleepStamp.begin(millis()); }
void noteLoopPass() { ++state.heartbeats; }
}
struct CrossPointSettings {
  enum Action { IGNORE, SLEEP, SLEEP_ONLY };
  unsigned long timeout = 600000;
  unsigned long getSleepTimeoutMs() const { return timeout; }
} SETTINGS;
auto action = CrossPointSettings::IGNORE;
auto getPowerButtonAction() { return action; }
namespace BoardConfig {
struct Policy {
  int lowBatteryCutoffMv = 3400, awakeInputCapMin = 60;
  unsigned long wakeNoInputTimeoutS = 180, storageErrorSleepS = 60;
} policy;
const Policy& powerPolicy() { return policy; }
}
struct HalGPIO {
  enum { BTN_BACK = 0, BTN_POWER = 6 };
  bool wasAnyPressed() { return state.input; }
  bool wasAnyReleased() { return state.released; }
  bool wasTouchActivity() { return false; }
  bool isPressed(int) { return state.held; }
  bool isUsbConnected() { return state.usb; }
  void stopButtonCapture() {}
} gpio;
struct {
  void update() { ++state.updates; }
} mappedInputManager;
struct HalPowerManager {
  static void endAbnormalResetRunWhenHealthy() { ++state.health; }
  static unsigned long awakeCeilingMs(unsigned long) { return 900000; }
};
struct {
  void noteInput() { state.lastInput = millis(); }
  bool lowBatteryCutoffTripped() {
    ++state.polls;
    if (!state.low || state.usb) { state.samples = 0; return false; }
    // Model the SDK's existing three consecutive one-second samples.
    if (millis() - state.lastSample >= 1000) { state.lastSample = millis(); ++state.samples; }
    return state.samples >= 3;
  }
  bool awakeCeilingPassed(unsigned long) { return state.ceiling && !state.usb; }
  bool awakeInputCapPassed() { return state.cap && !state.usb; }
  unsigned long msSinceInput() { return millis() - state.lastInput; }
  bool updateBatteryCalibration() { ++state.calibrations; return false; }
  void startDeepSleep(HalGPIO&) { ++state.sleeps; throw Sleeping{}; }
} powerManager;
struct {
  bool preventAutoSleep() { return state.busy; }
  void requestUpdate(bool = true) {}
  void loop(bool isolatedInput) { assert(isolatedInput); ++state.loops; }
} activityManager;
struct RenderLock {
  enum class Mode { Try };
  RenderLock() {
#if FREEINK_CAP_POWER_POLICY
    assert(renderwatchdog::sleepStamp.get() != 0);
#endif
  }
  explicit RenderLock(Mode) {}
  bool ownsLock() { return true; }
};
int renderer = 0;
constexpr int STR_SLEEPING = 0;
int tr(int value) { return value; }
struct { void drawPopup(int, int) { ++state.popups; } } GUI;
bool stopStorageForSleep() { ++state.stops; return state.storageOk; }
struct { void setOutputSuspended(bool value) { assert(value); } } Frontlight;
struct { void deepSleep() {} } display;
void putTiltSensorToSleepForDeepSleep() {}
void idleDisplayWhileAwake() {}
void enterDeepSleep(bool) { ++state.normalWrites; throw Sleeping{}; }
bool isolatedBoot = true, deepSleepInProgress = false, powerButtonReleasedSinceWake = true;
bool wakePowerReleasePending = false, wakeNoInputArmed = false, storageErrorScreen = false;
'''

checks = r'''
void expectSleep() {
  try { loop(); assert(false && "recovery must sleep"); } catch (const Sleeping&) {}
  assert(state.sleeps == 1 && state.normalWrites == 0 && state.popups == 1);
  assert(state.calibrations == 0);
#if FREEINK_CAP_POWER_POLICY
  assert(state.marks == 1 && state.health == state.updates && state.heartbeats == state.updates);
#else
  assert(state.marks == 0 && state.health == 0 && state.heartbeats == 0);
#endif
}
int main(int argc, char** argv) {
  assert(argc == 2);
  const std::string test = argv[1];
  if (test == "manual") { action = CrossPointSettings::SLEEP; expectSleep(); }
  else if (test == "stock") {
    state.low = true; wakeNoInputArmed = true;
    for (int i = 0; i < 4; ++i) { loop(); state.now += 1000; }
    assert(state.polls == 0 && state.marks == 0 && state.loops == 4 && state.normalWrites == 0);
  }
  else if (test == "cutoff") {
    loop(); // Enter recovery above cutoff.
    state.low = true;
    for (int i = 0; i < 2; ++i) { state.now += 1000; loop(); }
    assert(state.sleeps == 0 && state.samples == 2);
    state.now += 1000; expectSleep();
  }
  else if (test == "unattended") {
    wakeNoInputArmed = true; state.now = 180001; expectSleep();
  }
  else if (test == "input") {
    // The recovery power-button boot starts with both wake flags armed.
    wakeNoInputArmed = wakePowerReleasePending = true;
    powerButtonReleasedSinceWake = false; state.held = true; loop();
    const int heldLoops = state.loops;
    state.held = false; state.released = true; loop();
    assert(!wakePowerReleasePending && wakeNoInputArmed && state.loops == heldLoops);
    state.released = false; state.input = true;
    const auto pressed = state.now; loop();
    assert(!wakeNoInputArmed && state.lastInput == pressed && state.normalWrites == 0);
    state.input = false; state.now = pressed + 180001; loop();
    assert(state.sleeps == 0 && state.loops > heldLoops);
  }
  else if (test == "ceiling" || test == "cap") {
    SETTINGS.timeout = 0; state.ceiling = test == "ceiling"; state.cap = test == "cap"; expectSleep();
  }
  else if (test == "usb") {
    SETTINGS.timeout = 0; state.low = state.ceiling = state.cap = state.usb = wakeNoInputArmed = true;
    state.now = 3600001; loop();
    assert(state.loops == 1 && state.sleeps == 0 && state.marks == 0);
  }
  else if (test == "retry") {
    action = CrossPointSettings::SLEEP; state.storageOk = false; loop();
    const uint32_t first = renderwatchdog::sleepStamp.get();
    assert(first != 0 && deepSleepInProgress && state.loops == 0);
    state.now += renderwatchdog::SLEEP_ENTRY_BOUND_MS + renderwatchdog::TICK_MS;
    loop();
    assert(renderwatchdog::sleepStamp.get() == first && state.marks == 1);
    assert(state.popups == 1 && state.stops == 2 && state.loops == 0 && state.normalWrites == 0);
    assert(renderwatchdog::decide(state.now, 0, renderwatchdog::BOUND_MS, first,
        renderwatchdog::SLEEP_ENTRY_BOUND_MS, true).hung);
    assert(!renderwatchdog::decide(state.now, 0, renderwatchdog::BOUND_MS, first,
        renderwatchdog::SLEEP_ENTRY_BOUND_MS, false).hung);
  }
  else { assert(false); }
  std::printf("PASS policy=%d isolated recovery %s\n", FREEINK_CAP_POWER_POLICY, argv[1]);
}
'''

with tempfile.TemporaryDirectory(prefix='crossink-recovery-power-') as directory:
    cpp = Path(directory) / 'test.cpp'
    cpp.write_text(harness + production + checks)
    for policy in (0, 1):
        binary = Path(directory) / f'policy-{policy}'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
            '-Wno-unused-variable', '-Wno-unused-function', f'-DFREEINK_CAP_POWER_POLICY={policy}',
            '-DCROSSINK_APP_CAP_TOUCH=0', '-DSILKSCREEN_BATLOG=0', '-I' + str(ROOT / 'src'),
            str(cpp), '-o', str(binary)], check=True)
        scenarios = ('manual', 'stock') if policy == 0 else (
            'manual', 'cutoff', 'unattended', 'input', 'ceiling', 'cap', 'usb', 'retry')
        for scenario in scenarios:
            subprocess.run([str(binary), scenario], check=True)
