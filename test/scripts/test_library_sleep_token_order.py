"""Keep a clean Library token through early re-sleep, until a committed wake."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument('--main-source', type=Path, default=ROOT / 'src/main.cpp')
args = parser.parse_args()
main = args.main_source.read_text('utf-8')
setup = main[main.index('void setup() {'):main.index('\nvoid loop()')]
consume = 'libraryScanSleepToken.consume('
assert setup.count(consume) == 1, 'The Library sleep token must have one consume owner'
late = setup.index(consume)
assert setup.index('sleepIfBatteryEmptyAtBoot();') < late
assert setup.index('switch (wakeupReason)') < late
assert late < setup.index('if (!cablePreparation && !Storage.begin())')
assert consume not in setup[:setup.index('sleepIfBatteryEmptyAtBoot();')]

harness = r'''
#include <cassert>
#include <cstdio>
#include "LibraryScanSleepToken.h"
int main() {
  library::ScanSleepToken token{};
  token.save(true);
  // Rejected/release wakes return before setup's sole delayed consume.
  // RTC storage is unchanged through any number of those sleep cycles.
  for (int wake = 0; wake < 4; ++wake) {
    assert(token.magic == token.MAGIC && token.check == ~token.MAGIC);
  }
  assert(token.consume(true));
  assert(!token.consume(true));
  token.save(true);
  assert(!token.consume(false));
  assert(!token.consume(true));
  token.save(false);
  assert(!token.consume(true));
  std::puts("PASS: early re-sleep retains token, deliberate wake consumes once, cold/dirty scans reconcile");
}
'''
with tempfile.TemporaryDirectory(prefix='crossink-library-wake-') as directory:
    work = Path(directory)
    cpp, binary = work / 'token.cpp', work / 'token'
    cpp.write_text(harness, encoding='utf-8')
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-I' + str(ROOT / 'lib/LibraryIndex'), str(cpp), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
