"""Run the real wake predicate and first-Home refresh choice across board profiles."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument("--main-source", type=Path, default=ROOT / "src/main.cpp")
args = parser.parse_args()
source = args.main_source.read_text(encoding="utf-8")
start = source.index("bool shouldClearX4WakeGhosting() {")
predicate = source[start:source.index("\n}", start) + 2]
start = source.index("const auto homeRefreshMode = x3WakeNeedsRefresh")
choice = source[start:source.index(";", start) + 1]

harness = r'''
#include <cassert>
#include <cstdio>
#include "util/SleepWakePolicy.h"
using BootResume = SleepWakePolicy::Resume;
namespace HalDisplay { enum RefreshMode { FAST_REFRESH, HALF_REFRESH }; }
struct { bool deviceIsX4() const { return x4; } bool x4 = true; } gpio;
bool x3Panel = false;
bool deviceHasX3Panel() { return x3Panel; }
''' + predicate + r'''
auto firstHome(BootResume resume, bool x3WakeNeedsRefresh, bool x4WakeCanFastPaint) {
''' + choice + r'''
  return homeRefreshMode;
}
int main() {
  x3Panel = PANEL_X3;
  assert(shouldClearX4WakeGhosting() == EXPECT_CLEAN);
  // A normal sleep screen supplies no valid differential baseline after reset.
  assert(firstHome(BootResume::SplashlessWake, false, false) ==
         (EXPECT_CLEAN ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH));
  // A restored Quick Resume baseline permits the existing fast first paint.
  assert(firstHome(BootResume::SplashlessWake, false, true) == HalDisplay::FAST_REFRESH);
  // Existing X3 recovery remains clean, irrespective of the X4/Silkscreen predicate.
  assert(firstHome(BootResume::SplashlessWake, true, false) == HalDisplay::HALF_REFRESH);
  assert(firstHome(BootResume::Splash, false, false) == HalDisplay::FAST_REFRESH);
#if FREEINK_DEVICE_X4
  gpio.x4 = false;
  assert(!shouldClearX4WakeGhosting());
#endif
  std::puts("PASS: first Home paint, valid Quick Resume, X3 recovery and ordinary boot");
}
'''

with tempfile.TemporaryDirectory(prefix="crossink-wake-refresh-") as directory:
    work = Path(directory)
    cpp = work / "wake.cpp"
    cpp.write_text(harness, encoding="utf-8")
    for name, flags, panel_x3, clean in [
        ("x4", ["-DFREEINK_DEVICE_X4=1"], 0, 1),
        ("silkscreen-426", ["-DFREEINK_DEVICE_SILKSCREEN=1"], 0, 1),
        ("silkscreen-368", ["-DFREEINK_DEVICE_SILKSCREEN=1"], 1, 0),
        ("other", [], 0, 0),
    ]:
        binary = work / name
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        *flags, f"-DPANEL_X3={panel_x3}", f"-DEXPECT_CLEAN={clean}",
                        "-I" + str(ROOT / "src"), str(cpp), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
        print(name, "passed", flush=True)
