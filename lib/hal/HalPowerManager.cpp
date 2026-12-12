#include "HalPowerManager.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <PowerManager.h>
#include <SharedI2c.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <soc/soc_caps.h>

#include <algorithm>
#include <cassert>

#include "HalFrontlight.h"
#if FREEINK_DEVICE_SILKSCREEN
#include <Preferences.h>
#include <esp_rtc_time.h>

#include "HalDisplay.h"
#endif
#include "HalGPIO.h"

#if SILKSCREEN_BATLOG
#include <BatteryLog.h>

#include "HalStorage.h"
#endif

#if FREEINK_DEVICE_PICCO
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_rtc_time.h>

#include "BatteryEstimateRetention.h"

namespace {
RTC_NOINIT_ATTR BatteryEstimateRetention retainedBattery;

// Main-loop charging polls and render-task status bars share this estimate.
// Reuse the already-created power mutex; no extra heap allocation or task.
class BatterySampleLock {
 public:
  explicit BatterySampleLock(SemaphoreHandle_t mutex) : mutex_(mutex) {
    if (mutex_) xSemaphoreTake(mutex_, portMAX_DELAY);
  }
  ~BatterySampleLock() {
    if (mutex_) xSemaphoreGive(mutex_);
  }
  BatterySampleLock(const BatterySampleLock&) = delete;
  BatterySampleLock& operator=(const BatterySampleLock&) = delete;

 private:
  SemaphoreHandle_t mutex_;
};
}  // namespace
#endif

HalPowerManager powerManager;  // Singleton instance

namespace {
#if FREEINK_DEVICE_SILKSCREEN
// RTC RAM, not flash: retain the last trusted display estimate through normal
// sleep and maintenance restarts, including wakes while a cable is attached.
struct RetainedBatteryDisplay {
  uint32_t magic;
  freeink::battery::BatteryChargeEstimator::Saved state;
};
RTC_NOINIT_ATTR volatile RetainedBatteryDisplay retainedBatteryDisplay;
constexpr uint32_t BATTERY_DISPLAY_MAGIC = 0x42445032;  // BDP2
#endif

#if FREEINK_CAP_POWER_POLICY
// HalPowerManager::carryAwakeClocks(). RTC_NOINIT survives ESP.restart() (and
// deep sleep) but not power loss; the magic marks a carry the next boot has not
// taken back yet.
RTC_NOINIT_ATTR uint32_t awakeCarryMagic;
RTC_NOINIT_ATTR uint32_t awakeCarrySinceInputMs;
RTC_NOINIT_ATTR uint32_t awakeCarrySinceTrafficMs;
RTC_NOINIT_ATTR uint32_t awakeCarryWakeNoInputArmed;
RTC_NOINIT_ATTR uint32_t awakeCarryUsbConnected;
constexpr uint32_t AWAKE_CARRY_MAGIC = 0x41574B43;  // "AWKC"
#endif

void disableWiFiBeforeDeepSleep() {
  const wifi_mode_t wifiMode = WiFi.getMode();
  if (wifiMode == WIFI_MODE_NULL) {
    return;
  }

  LOG_DBG("PWR", "Disabling WiFi before deep sleep (mode=%d)", static_cast<int>(wifiMode));
  if (wifiMode & WIFI_MODE_AP) {
    WiFi.softAPdisconnect(true);
  }
  if (wifiMode & WIFI_MODE_STA) {
    WiFi.disconnect(true);
  }
  delay(30);
  WiFi.mode(WIFI_OFF);
  delay(30);
}

void setPowerLatchesForSleep() {
#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  // Release every configured battery latch. BoardConfig owns the pin mapping;
  // the collision guard prevents a stale/mismatched profile from driving a
  // display or SD bus pin low and holding it through sleep.
  for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
    if (pin < 0 || BoardConfig::latchConflictsWithBus(pin)) continue;
    const auto latch = static_cast<gpio_num_t>(pin);
    gpio_set_direction(latch, GPIO_MODE_OUTPUT);
    gpio_set_level(latch, 0);
    gpio_hold_en(latch);
  }
#else
  // Keep configured power latches asserted through deep sleep. The SDK isolates
  // GPIO pads before sleeping, so an unheld latch can float LOW once external
  // power is removed and turn a fast wake into a cold boot. This is deliberately
  // complementary to the C3 path above, where the battery latch must go LOW.
  for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
    if (pin < 0 || BoardConfig::latchConflictsWithBus(pin)) continue;
    const auto latch = static_cast<gpio_num_t>(pin);
    gpio_hold_dis(latch);
    gpio_set_direction(latch, GPIO_MODE_OUTPUT);
    gpio_set_level(latch, 1);
    gpio_hold_en(latch);
  }
#endif
}
}  // namespace

void HalPowerManager::begin() {
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
#if FREEINK_DEVICE_PICCO
  if (BatteryMonitor::configureCharger()) {
    LOG_INF("PWR", "Charger configured");
  } else {
    LOG_ERR("PWR", "Charger configuration failed");
  }
#endif

#if FREEINK_DEVICE_SILKSCREEN
  if (BoardConfig::isSilkscreen()) {
    Preferences preferences;
    if (preferences.begin("silkbat", true)) {
      const uint32_t packed = preferences.getUInt("cal", 0);
      if ((packed >> 24) == 1)
        batteryDisplay.setCalibration({static_cast<uint16_t>(packed), static_cast<uint8_t>(packed >> 16)});
      preferences.end();
    }
    const auto reason = esp_reset_reason();
    if ((reason == ESP_RST_DEEPSLEEP || reason == ESP_RST_SW) &&
        retainedBatteryDisplay.magic == BATTERY_DISPLAY_MAGIC) {
      freeink::battery::BatteryChargeEstimator::Saved saved{};
      const auto* source = reinterpret_cast<const volatile uint8_t*>(&retainedBatteryDisplay.state);
      auto* target = reinterpret_cast<uint8_t*>(&saved);
      for (size_t i = 0; i < sizeof(saved); ++i) target[i] = source[i];
      batteryDisplay.restore(saved);
      batteryDisplayPercent.store(batteryDisplay.shown(), std::memory_order_release);
#if SILKSCREEN_BATLOG
      batteryDisplayTenths.store(batteryDisplay.save().tenths, std::memory_order_release);
#endif
    } else {
      retainedBatteryDisplay.magic = 0;
    }
  }
#endif
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

bool HalPowerManager::updateBatteryCalibration() {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::XteinkX3 &&
      BoardConfig::ACTIVE.board != BoardConfig::Board::XteinkX3Uc8279)
    return false;

  // The SDK performs one best-effort attempt per boot. False is terminal,
  // including I2C failure; an interrupted/failed load is retried next boot.
  const bool wasPending = batteryCalibrationPending;
  batteryCalibrationPending = BatteryMonitor::loadDesignCapacity();
  if (wasPending && !batteryCalibrationPending) {
    _batteryPollStarted = false;  // Sample the corrected gauge on the next battery read.
    LOG_INF("PWR", "X3 battery capacity check finished");
  }
  return batteryCalibrationPending;
}

void HalPowerManager::setPowerSaving(bool enabled) {
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  if (modeMutex != nullptr) {
    xSemaphoreTake(modeMutex, portMAX_DELAY);
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active, force disabling power saving
    enabled = false;
  }

  const bool locked = lockCount > 0;

  if (!locked && enabled && !isLowPower) {
    LOG_DBG("PWR", "Going to low-power mode");
    if (!setCpuFrequencyMhz(LOW_POWER_FREQ)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", LOW_POWER_FREQ);
      if (modeMutex != nullptr) {
        xSemaphoreGive(modeMutex);
      }
      return;
    }
    isLowPower = true;

  } else if ((!enabled || locked) && isLowPower) {
    LOG_DBG("PWR", "Restoring normal CPU frequency");
    if (!setCpuFrequencyMhz(normalFreq)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", normalFreq);
      if (modeMutex != nullptr) {
        xSemaphoreGive(modeMutex);
      }
      return;
    }
    isLowPower = false;
  }

  if (modeMutex != nullptr) {
    xSemaphoreGive(modeMutex);
  }

  // Otherwise, no change needed
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio) const {
#if FREEINK_CAP_POWER_POLICY
  sleepImpl(gpio, /*sleepCommands=*/true);
#else
  // CrossInk's own sleep sequence. scripts/check_sleep_wake_sources.py allows
  // its direct wake and sleep calls only here, outside the SDK power-policy path.
#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO
  // The light and touch share I2C. Turn the light off before touch releases it.
  Frontlight.setOn(false);
  if (!gpio.prepareForDeepSleep()) LOG_ERR("PWR", "Touch sleep preparation failed");
#endif
  // Once started, let the SDK exit configuration mode and seal the gauge.
  // Sleep runs on the main task after rendering has stopped. The SDK bounds
  // every wait; ordinary sleep has no delay once the startup check is done.
  while (batteryCalibrationPending && BatteryMonitor::loadDesignCapacity()) {
    delay(20);
  }
  disableWiFiBeforeDeepSleep();

#ifdef ENABLE_SERIAL_LOG
  // Tear down HWCDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw HWCDC reference; Serial is the MySerialImpl proxy
  // (which doesn't expose end()).
  logSerial.end();
#endif

  setPowerLatchesForSleep();

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  freeink::PowerManager::powerDownRailsForSleep();

  // The SDK convenience helper currently isolates every GPIO after arming the
  // wake source. On the ESP32-C3 that overwrites the power pin's sleep input
  // configuration, so short presses can be missed. Isolate first, then restore
  // and arm the board-configured power pin immediately before sleeping.
  freeink::PowerManager::waitForPowerButtonRelease();
  esp_sleep_config_gpio_isolate();
  freeink::PowerManager::armPowerButtonWakeup();
  gpio_deep_sleep_hold_en();
  esp_deep_sleep_start();
#endif
}

void HalPowerManager::startDeepSleepMinimal(HalGPIO& gpio) const {
#if FREEINK_CAP_POWER_POLICY
  sleepImpl(gpio, /*sleepCommands=*/false);
#else
  startDeepSleep(gpio);
#endif
}

#if FREEINK_CAP_POWER_POLICY
void HalPowerManager::sleepImpl(HalGPIO& gpio, const bool sleepCommands) const {
  if (sleepCommands) disableWiFiBeforeDeepSleep();

  // A touch controller on an always-on rail goes to sleep, then the shared I2C
  // bus is released with nothing in flight. Both before the serial teardown
  // below, so their logs still reach the host. The bus release is GPIO-level
  // only (it frees a line a slave holds LOW), so even a minimal sleep entry runs
  // it, and a minimal entry still re-holds the pins a sleeping touch controller
  // needs.
  if (sleepCommands) {
    gpio.prepareForSleep();
  } else {
    gpio.prepareForMinimalSleep();
  }
  if (!freeink::i2c::releaseSensorBusForSleep()) {
    LOG_ERR("PWR", "I2C SDA still held LOW after bus recovery");
#if SILKSCREEN_BATLOG
    freeink::batterylog::noteFlag(freeink::batterylog::Flag::SdaStuck);
#endif
  }

#ifdef ENABLE_SERIAL_LOG
  // Tear down HWCDC so the host sees a clean disconnect (as on other boards).
  logSerial.end();
#endif

  setPowerLatchesForSleep();

  // An enable-gated front light goes dark and releases its LEDC channel first, so
  // the parked-pin holds below take pads no peripheral is driving. No-op on a
  // light that was never begun (an early re-sleep) or already handed over.
  Frontlight.prepareForSleep();

  // Display, SD, touch and parked pins to their sleep levels and held there:
  // after display.deepSleep() (enterDeepSleep() orders that), and with the SDMMC
  // bus parked LOW and the card's power gated off.
  freeink::PowerManager::powerDownRailsForSleep();

  // PowerConfig::releaseWaitMaxMs: the bounded release wait below may last
  // seconds, and nothing from here on needs full speed.
  if (BoardConfig::powerPolicy().releaseWaitMaxMs != 0) setCpuFrequencyMhz(LOW_POWER_FREQ);

  // Waits (bounded) for the power button to be released, then arms its wake and
  // sleeps. A button still held after PowerConfig::releaseWaitMaxMs arms the wake
  // on its release instead, and that boot sleeps again at once
  // (PowerManager::takeReleaseWake()).
  freeink::PowerManager::deepSleepUntilPowerButton();
}
#endif

bool HalPowerManager::takeReleaseWake() {
  return BoardConfig::powerPolicy().releaseWaitMaxMs != 0 && freeink::PowerManager::takeReleaseWake();
}

bool HalPowerManager::abnormalResetLimitReached() {
  const uint8_t limit = BoardConfig::powerPolicy().abnormalResetLimit;
  if (limit == 0) return false;
  const auto aborted = freeink::PowerManager::takeAbortedSleepInfo();
  if (aborted.aborted) {
    LOG_ERR("PWR", "The last deep-sleep entry aborted (wake cause %d, power pin %d)", aborted.wakeupCause,
            aborted.wakePinLevel);
  }
  const uint8_t count = freeink::PowerManager::countAbnormalResets(aborted.aborted);
  if (count < limit) {
    if (count > 0) LOG_INF("PWR", "Abnormal reset %u in a row (limit %u)", count, limit);
    return false;
  }
  LOG_ERR("PWR", "%u abnormal resets in a row; sleeping until the power button", count);
  freeink::PowerManager::clearAbnormalResets();
  return true;
}

void HalPowerManager::endAbnormalResetRunWhenHealthy() {
  if (BoardConfig::powerPolicy().abnormalResetLimit == 0) return;
  static bool runEnded = false;
  if (runEnded || millis() < HEALTHY_UPTIME_MS) return;
  runEnded = true;
  freeink::PowerManager::clearAbnormalResets();
}

bool HalPowerManager::batteryEmptyAtBoot() {
  const uint16_t cutoffMv = BoardConfig::powerPolicy().lowBatteryCutoffMv;
  if (cutoffMv == 0) return false;
  constexpr uint16_t QUICK_CHECK_MARGIN_MV = 100;
  const BatteryMonitor battery;
  const uint16_t quickMv = battery.readMillivoltsAveraged(16);
  if (quickMv >= cutoffMv + QUICK_CHECK_MARGIN_MV) return false;

  // After a cold power-on the divider's reservoir capacitor is still charging,
  // and the charge-status ladder needs its settle time before a first sample.
  const unsigned long dividerSettledAt = esp_reset_reason() == ESP_RST_POWERON ? 2500 : 0;
  const unsigned long ladderSettledAt =
      BoardConfig::hasChargeStatusLadder() ? BoardConfig::ACTIVE.chargeLadder.settleAfterBootMs : 0;
  const unsigned long waitUntil = std::max(dividerSettledAt, ladderSettledAt);
  LOG_INF("PWR", "Battery reads %u mV at boot; checking it against the %u mV cutoff", quickMv, cutoffMv);
  while (millis() < waitUntil) delay(10);

  bool below = false;
  for (uint8_t i = 0; i < BatteryMonitor::CUTOFF_SAMPLES; ++i) {
    if (i > 0) delay(1010);  // BatteryMonitor takes at most one reading per second
    BatteryMonitor::pollChargeStatus();
    bool known = false;
    uint16_t mv = 0;
    below = battery.isBelowCutoff(&known, &mv);
    if (!known || mv > cutoffMv) break;  // external power, no chargeable cell, or above the cutoff
  }
  if (!below) return false;
  LOG_ERR("PWR", "Battery below the %u mV cutoff at boot; sleeping", cutoffMv);
  return true;
}

void HalPowerManager::waitWhileOnExternalPower(const unsigned long undecodedMaxMs) {
  const BatteryMonitor battery;
  const unsigned long since = millis();
  for (;;) {
    BatteryMonitor::pollChargeStatus();
    bool known = false;
    const bool external = battery.isExternalPowerPresent(&known);
    if (known ? !external : millis() - since >= undecodedMaxMs) return;
    delay(100);
  }
}

bool HalPowerManager::lowBatteryCutoffTripped() {
  if (cutoffTripped) return true;
  const uint16_t cutoffMv = BoardConfig::powerPolicy().lowBatteryCutoffMv;
  if (cutoffMv == 0) return false;
  static const BatteryMonitor cutoffBattery;
  const bool radioOn = WiFi.getMode() != WIFI_MODE_NULL;
  uint16_t mv = 0;
  if (!cutoffBattery.isBelowCutoff(nullptr, &mv, radioOn)) return false;
  cutoffTripped = true;
  LOG_ERR("PWR", "Battery at %u mV%s, below the %u mV cutoff; sleeping", mv, radioOn ? " with Wi-Fi on" : "", cutoffMv);
  return true;
}

void HalPowerManager::carryAwakeClocks(const bool wakeNoInputArmed) const {
#if FREEINK_CAP_POWER_POLICY
  awakeCarrySinceInputMs = msSinceInput();
  awakeCarrySinceTrafficMs = msSinceClientTraffic();
  awakeCarryWakeNoInputArmed = wakeNoInputArmed ? 1 : 0;
  awakeCarryUsbConnected = gpio.isUsbConnected() ? 1 : 0;
  awakeCarryMagic = AWAKE_CARRY_MAGIC;
#else
  (void)wakeNoInputArmed;
#endif
}

bool HalPowerManager::resumeAwakeClocks() {
  const unsigned long now = millis();
  lastInputMs = now;
  lastClientTrafficMs = now;
#if FREEINK_CAP_POWER_POLICY
  // Only the software reset that carryAwakeClocks() preceded takes a carry back;
  // any later boot finds it cleared.
  const bool carried = awakeCarryMagic == AWAKE_CARRY_MAGIC && esp_reset_reason() == ESP_RST_SW;
  awakeCarryMagic = 0;
  if (!carried) return false;
  // Unsigned wrap keeps msSinceInput() = now - lastInputMs right when the carried
  // time is longer than this boot's uptime.
  lastInputMs = now - awakeCarrySinceInputMs;
  lastClientTrafficMs = now - awakeCarrySinceTrafficMs;
  // The battery limits run from the first loop() pass, before the charge-status
  // ladder has decoded (about 1.5 s, or about 9.5 s for Complete), while
  // isUsbConnected() still says "not connected". Restarted on external power,
  // it says "connected" until then, so carried clocks cannot sleep the board
  // on the cable.
  if (awakeCarryUsbConnected == 1) gpio.seedUsbConnected(true);
  LOG_DBG("PWR", "Awake clocks resumed after a restart: input %lu s ago, client traffic %lu s ago",
          static_cast<unsigned long>(awakeCarrySinceInputMs / 1000U),
          static_cast<unsigned long>(awakeCarrySinceTrafficMs / 1000U));
  return awakeCarryWakeNoInputArmed == 1;
#else
  return false;
#endif
}

unsigned long HalPowerManager::awakeCeilingMs(const unsigned long sleepTimeoutMs) {
  const unsigned long profileMs = BoardConfig::powerPolicy().awakeCeilingMin * 60UL * 1000UL;
  if (profileMs == 0) return 0;
  return std::max(profileMs, sleepTimeoutMs);
}

bool HalPowerManager::awakeCeilingPassed(const unsigned long sleepTimeoutMs) const {
  const unsigned long ceilingMs = awakeCeilingMs(sleepTimeoutMs);
  return ceilingMs > 0 && msSinceInput() >= ceilingMs && msSinceClientTraffic() >= ceilingMs && !gpio.isUsbConnected();
}

bool HalPowerManager::awakeInputCapPassed() const {
  const unsigned long capMs = BoardConfig::powerPolicy().awakeInputCapMin * 60UL * 1000UL;
  return capMs > 0 && msSinceInput() >= capMs && !gpio.isUsbConnected();
}

bool HalPowerManager::backgroundNetworkMustStop(const unsigned long sleepTimeoutMs) {
  return lowBatteryCutoffTripped() || awakeCeilingPassed(sleepTimeoutMs) || awakeInputCapPassed();
}

bool HalPowerManager::radioOffWhenIdle() { return BoardConfig::powerPolicy().radioOffWhenIdle; }

bool HalPowerManager::releaseIdleRadio(const char* tag) {
  if (!radioOffWhenIdle() || WiFi.getMode() == WIFI_MODE_NULL) return false;
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  LOG_DBG(tag, "Work done; Wi-Fi off");
  return true;
}

bool HalPowerManager::radioStartBlockedByBattery() {
  const uint16_t cutoffMv = BoardConfig::powerPolicy().lowBatteryCutoffMv;
  if (cutoffMv == 0) return false;
  if (lowBatteryCutoffTripped()) return true;
  // lowBatteryCutoffTripped() has just taken a reading, or repeats the last one
  // within the second; this asks for that reading and judges it against the
  // cutoff itself, without the radio allowance, since the radio would add load.
  static const BatteryMonitor battery;
  bool known = false;
  uint16_t mv = 0;
  (void)battery.isBelowCutoff(&known, &mv, WiFi.getMode() != WIFI_MODE_NULL);
  if (!known || mv > cutoffMv) return false;
  LOG_INF("PWR", "Battery at %u mV, at or below the %u mV cutoff; not starting the radio", mv, cutoffMv);
  return true;
}

bool HalPowerManager::firmwareUpdateBlockedByBattery() const {
  const uint16_t minMv = BoardConfig::powerPolicy().firmwareUpdateMinMv;
  if (minMv == 0) return false;
  const BatteryMonitor battery;
#if FREEINK_DEVICE_SILKSCREEN
  if (BoardConfig::isSilkscreen()) {
    BatteryMonitor::pollChargeStatus();
    if (BatteryMonitor::confirmedExternalIdle(true)) return false;
    const uint16_t mv = battery.readMillivoltsAveraged(16);
    if (!bq21040::blocksWrite(mv, minMv)) return false;
    LOG_ERR("PWR", "P+ %u mV outside firmware-write range %u to %u mV", mv, minMv, bq21040::MAX_EXPECTED_MV);
    return true;
  }
#endif
  bool known = false;
  if (battery.isExternalPowerPresent(&known) && known) return false;  // USB carries the write
  const uint16_t mv = battery.readMillivoltsAveraged(16);
  if (mv < BatteryMonitor::CELL_PRESENT_MIN_MV) return false;  // no cell: USB powers the board
  const uint16_t allowanceMv = WiFi.getMode() != WIFI_MODE_NULL ? BoardConfig::powerPolicy().cutoffRadioAllowanceMv : 0;
  if (mv + allowanceMv >= minMv) return false;
  LOG_ERR("PWR", "Battery at %u mV (+%u mV radio allowance), below the %u mV a firmware write needs", mv, allowanceMv,
          minMv);
  return true;
}

bool HalPowerManager::noChargeableCell() const {
  if (!BoardConfig::powerPolicy().noChargeableCellNotice) return false;
  const unsigned long now = millis();
  if (_noCellPolledMs != 0 && now - _noCellPolledMs < (BoardConfig::isSilkscreen() ? 1500UL : BATTERY_POLL_MS))
    return _noCellCached;
  _noCellPolledMs = now != 0 ? now : 1;
  const auto state = BatteryMonitor::chargeStatus();
  bool noCell = state == BoardConfig::ChargeState::NoBattery;
  if (!noCell && BatteryMonitor::confirmedExternalIdle() && gpio.isUsbConnected()) {
    const BatteryMonitor battery;
    const uint16_t mv = battery.readMillivoltsAveraged(4);
    noCell = bq21040::evidence(state, mv) == bq21040::Evidence::LowNode;
    if (noCell && !_noCellCached) LOG_INF("PWR", "External power, P+ %u mV: no chargeable voltage", mv);
  }
  _noCellCached = noCell;
  return _noCellCached;
}

#if FREEINK_DEVICE_SILKSCREEN && !SILKSCREEN_BATLOG
namespace {
// What Silkscreen shows for a whole-percent reading: truncated down to a multiple of 5, and 100 from 98 up, so a full
// cell resting off the charger (about 4.18 V, 98-99%) reads 100 and not 95. Only the shown value changes: the
// average, the cutoff and the gates keep the raw reading.
constexpr int silkscreenShownPercent(const int percent) {
  return freeink::battery::BatteryDisplayFilter::quantize(percent);
}

constexpr bool silkscreenShownPercentHolds() {
  int previous = 0;
  for (int p = 0; p <= 100; p++) {
    const int shown = silkscreenShownPercent(p);
    const bool pinned = p >= 98;
    if (shown % 5 != 0) return false;
    if (pinned ? shown != 100 : (shown > p || p - shown >= 5)) return false;
    if (shown < previous) return false;
    previous = shown;
  }
  return true;
}

static_assert(silkscreenShownPercent(0) == 0 && silkscreenShownPercent(1) == 0 && silkscreenShownPercent(4) == 0,
              "0-4% shows 0");
static_assert(silkscreenShownPercent(5) == 5 && silkscreenShownPercent(9) == 5, "5-9% shows 5");
static_assert(silkscreenShownPercent(83) == 80 && silkscreenShownPercent(94) == 90, "truncates down");
static_assert(silkscreenShownPercent(95) == 95 && silkscreenShownPercent(97) == 95, "95-97% shows 95");
static_assert(silkscreenShownPercent(98) == 100 && silkscreenShownPercent(99) == 100 &&
                  silkscreenShownPercent(100) == 100,
              "98% and up shows 100");
static_assert(silkscreenShownPercentHolds(), "multiples of 5, truncating, 100 from 98, monotonic");
}  // namespace
#endif

#if FREEINK_DEVICE_PICCO && !FREEINK_DEVICE_SILKSCREEN
bool HalPowerManager::holdWhileUsbPowered(HalGPIO& gpio, void (*onStatus)(void*, bool, uint16_t), void* context,
                                          void (*afterPoll)(void*, const ChargerStatus&)) const {
  if (!gpio.isUsbConnected()) return false;
  disableWiFiBeforeDeepSleep();
  const auto powerPin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.input.power);
  // Input capture has stopped, but its GPIO handler remains installed. Wake
  // setup changes this pin from edge to level triggering; mask the normal CPU
  // interrupt first so a held wake press cannot trap us in an interrupt storm.
  // GPIO/RTC wake detection is independent of this runtime interrupt mask.
  const bool canLightSleep = gpio_intr_disable(powerPin) == ESP_OK;
  if (!canLightSleep) LOG_ERR("PWR", "Could not mask Power interrupt; using USB sleep polling");
  // Ignore the press that requested sleep. Picco Power is active-low.
  while (digitalRead(powerPin) == LOW) delay(10);
  LOG_INF("PWR", "USB power present, holding sleep screen");
  unsigned long lastStatusMs = 0;
  bool firstPoll = true;
  int lastPercent = -1;
  bool lastCharging = false;
  const BatteryMonitor battery;
  while (gpio.isUsbConnected()) {
    const auto now = millis();
    if ((onStatus || afterPoll) && (firstPoll || now - lastStatusMs >= BATTERY_POLL_MS)) {
      firstPoll = false;
      lastStatusMs = now;
      const uint16_t percent = onStatus ? getBatteryPercentage() : 0;
      const auto status = battery.readStatus();
      // USB presence is not active charging; omit the bolt on unknown status.
      const bool charging = status.chargingKnown && status.charging;
      if (onStatus && (percent != lastPercent || charging != lastCharging)) {
        lastPercent = percent;
        lastCharging = charging;
        onStatus(context, charging, percent);
      }
      if (afterPoll) afterPoll(context, status);
    }
    if (canLightSleep) {
      esp_sleep_enable_timer_wakeup(30ULL * 1000 * 1000);
      gpio_wakeup_enable(powerPin, GPIO_INTR_LOW_LEVEL);
      esp_sleep_enable_gpio_wakeup();
      esp_light_sleep_start();
      gpio_wakeup_disable(powerPin);
      // Do not leave the level interrupt armed when input is initialized on wake.
      gpio_set_intr_type(powerPin, GPIO_INTR_DISABLE);
      esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    } else {
      delay(50);
    }
    if (digitalRead(powerPin) == LOW) return true;
  }
  return false;
}
#endif

#if FREEINK_DEVICE_PICCO
void HalPowerManager::restoreBatteryAfterSleep(bool usbSleepWake) {
  const uint64_t nowMs = esp_rtc_get_time_us() / 1000;
  const bool sleepWake = esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_UNDEFINED;
  _batteryResumed = (sleepWake || usbSleepWake) && retainedBattery.restore(_batteryEstimate, nowMs);
  if (_batteryResumed) {
    _batterySampleRtcMs = retainedBattery.sampledAtMs;
  } else {
    retainedBattery.marker = 0;
  }
}

uint16_t HalPowerManager::getPiccoBatteryPercentage() const {
  const BatterySampleLock lock(modeMutex);
  const unsigned long now = millis();
  if (_batteryPollStarted && now - _batteryLastPollMs < BATTERY_POLL_MS) return _batteryEstimate.percentage();
  _batteryLastPollMs = now;
  _batteryPollStarted = true;

  static const BatteryMonitor battery;
  const BatteryMonitor::Status sample = battery.readStatus();
  if (!sample.percentageKnown || !sample.millivoltsKnown) {
    LOG_ERR("PWR", "Battery voltage unavailable; keeping previous estimate");
    return _batteryEstimate.percentage();
  }
  const uint64_t nowRtcMs = esp_rtc_get_time_us() / 1000;
  const uint64_t elapsedMs = nowRtcMs >= _batterySampleRtcMs ? nowRtcMs - _batterySampleRtcMs : 0;
  _batteryEstimate.update(sample, static_cast<uint32_t>(std::min<uint64_t>(elapsedMs, UINT32_MAX)));
  _batterySampleRtcMs = nowRtcMs;
  // RTC RAM only: no SD/NVS writes and no additional sleep-time power domains.
  retainedBattery.save(_batteryEstimate, nowRtcMs);
  return _batteryEstimate.percentage();
}
#endif

#if FREEINK_DEVICE_SILKSCREEN
bool HalPowerManager::updateBatteryDisplay() {
  if (!BoardConfig::isSilkscreen()) return false;
  using Estimator = freeink::battery::BatteryChargeEstimator;
  using Supply = Estimator::Supply;
  const uint16_t previous = batteryDisplay.shown();
  const auto context = [&] {
    Supply supply = Supply::Unknown;
    switch (BatteryMonitor::chargeStatus()) {
      case BoardConfig::ChargeState::Unknown:
        break;
      case BoardConfig::ChargeState::OnBattery:
        supply = Supply::Battery;
        break;
      case BoardConfig::ChargeState::Charging:
        supply = Supply::Charging;
        break;
      case BoardConfig::ChargeState::Complete:
        supply = Supply::Complete;
        break;
      case BoardConfig::ChargeState::ExternalIdle:
        supply = Supply::ExternalIdle;
        break;
      case BoardConfig::ChargeState::NoBattery:
        supply = Supply::NoBattery;
        break;
    }
    bool radioOn = WiFi.getMode() != WIFI_MODE_NULL;

    const bool lit = Frontlight.isOn() && Frontlight.brightness() > 0;
    const uint16_t light = lit ? 1 + Frontlight.brightness() + (static_cast<uint16_t>(Frontlight.warmth()) << 7) : 0;
    const bool ready = !lit || (!Frontlight.switchOnPending() && !Frontlight.fault() && !Frontlight.startupBlocked());
    return Estimator::Context{supply, light, radioOn || display.batteryRefreshActive(),
                              display.batteryRefreshRecent(millis(), Estimator::QUIET_MS), ready};
  };
  // RTC time survives normal sleep, so the unplug relaxation is not restarted
  // at every wake. Boot divider settling still uses the new boot's uptime.
  const auto now = [] { return static_cast<uint32_t>(esp_rtc_get_time_us() / 1000); };
  batteryDisplay.observe(now(), context());
#if SILKSCREEN_BATLOG
  if (batteryDisplay.takeCompleteReference()) appendBatteryChargeRow(now(), "complete_ref");
#endif
  if (millis() >= 2500 && batteryDisplay.sampleDue(now())) {
    if (batteryDisplay.canSample()) {
      static const BatteryMonitor battery;
      const auto before = context();
      const uint16_t mv = battery.readMillivoltsAveraged(16);
      const auto after = context();
      // A render or light change can start on the other core during conversion.
      batteryDisplay.observe(now(), after);
      if (before.light == after.light && before.supply == after.supply && batteryDisplay.canSample()) {
        if (batteryDisplay.sample(now(), mv, after)) {
#if SILKSCREEN_BATLOG
          appendBatteryChargeRow(now(), "sample");
          if (previous == Estimator::UNKNOWN && batteryDisplay.shown() != Estimator::UNKNOWN)
            freeink::batterylog::noteUiSeed(batteryDisplay.tenths());
#endif
        }
      } else
        batteryDisplay.skip();
    } else
      batteryDisplay.skip();
  }
  Estimator::Calibration calibration{};
  if (batteryDisplay.takeCalibration(calibration)) {
    Preferences preferences;
    const uint32_t packed = (1UL << 24) | (static_cast<uint32_t>(calibration.count) << 16) | calibration.stepMv;
    const bool opened = preferences.begin("silkbat", false);
    const bool stored = opened && preferences.putUInt("cal", packed) == sizeof(packed);
    if (opened) preferences.end();
    LOG_INF("PWR", "Charge step %u mV (%u edges), NVS %s", calibration.stepMv, calibration.count,
            stored ? "saved" : "failed");
  }
  const auto saved = batteryDisplay.save();
  retainedBatteryDisplay.magic = 0;
  const auto* source = reinterpret_cast<const uint8_t*>(&saved);
  auto* target = reinterpret_cast<volatile uint8_t*>(&retainedBatteryDisplay.state);
  for (size_t i = 0; i < sizeof(saved); ++i) target[i] = source[i];
  std::atomic_thread_fence(std::memory_order_release);
  retainedBatteryDisplay.magic = BATTERY_DISPLAY_MAGIC;
#if SILKSCREEN_BATLOG
  batteryDisplayTenths.store(saved.tenths, std::memory_order_release);
#endif
  batteryDisplayPercent.store(batteryDisplay.shown(), std::memory_order_release);
  return previous != batteryDisplay.shown();
}
#endif
bool HalPowerManager::readBatteryPercentage(uint16_t& percent) const {
#if FREEINK_DEVICE_SILKSCREEN
  if (BoardConfig::isSilkscreen()) {
    const uint16_t cached = getBatteryPercentage();
    if (cached > 100) return false;
    percent = cached;
    return true;
  }
#endif
#if FREEINK_DEVICE_PICCO
  const BatterySampleLock lock(modeMutex);
#endif
  static const BatteryMonitor battery;
  return battery.readPercentageChecked(percent);
}

uint16_t HalPowerManager::getBatteryPercentage() const {
#if FREEINK_DEVICE_PICCO && !FREEINK_DEVICE_SILKSCREEN
  return getPiccoBatteryPercentage();
#endif
#if FREEINK_DEVICE_SILKSCREEN
  if (BoardConfig::isSilkscreen()) return batteryDisplayPercent.load(std::memory_order_acquire);
#endif
  static const BatteryMonitor battery;
  const bool hasGauge = BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0;
  const unsigned long now = millis();
  if (_batteryPollStarted && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
    return hasGauge ? _batteryCachedPercent : _batteryCachedPercent / 10;
  }

  _batteryLastPollMs = now;
  if (hasGauge) {
    _batteryPollStarted = true;
    uint16_t percent = 0;
    if (!battery.readPercentageChecked(percent)) {
      return _batteryCachedPercent;
    }
    _batteryCachedPercent = percent;
    return _batteryCachedPercent;
  }

  // Smooth once per poll, independent of how many times the UI measures or draws it.
  const uint16_t percent = battery.readPercentage();
  if (!_batteryPollStarted) {
    _batteryCachedPercent = 10 * percent;
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + percent * 10) / 10;
  }
  _batteryPollStarted = true;
  return _batteryCachedPercent / 10;
}

#if CROSSINK_BATTERY_DIAG_LOG
bool HalPowerManager::getBatteryDiagnostics(BatteryDiagnostics& out, const ChargerStatus* observed) const {
#if FREEINK_DEVICE_PICCO
  const BatterySampleLock lock(modeMutex);
#endif
  // Function-local like getBatteryPercentage()'s: BoardConfig::ACTIVE is only
  // resolved once HalGPIO::begin() has run the X3/X4 probe, so a file-scope
  // instance could be constructed against an unresolved profile.
  static const BatteryMonitor battery;
  const auto status = observed ? *observed : battery.readStatus();
  if (!status.supported) {
    LOG_ERR("PWR", "Battery diagnostics unsupported on this board");
    return false;
  }
  out.soc = status.percentage;
  out.millivolts = status.millivolts;
  out.charging = status.charging;
  out.socKnown = status.percentageKnown;
  out.millivoltsKnown = status.millivoltsKnown;
  out.chargingKnown = status.chargingKnown;
  out.externalPower = status.externalPower;
  out.externalPowerKnown = status.externalPowerKnown;
  out.chargeComplete = status.chargeComplete;
  out.chargeCompleteKnown = status.chargeCompleteKnown;
  out.chargerStatus = status.chargerStatus;
#if FREEINK_DEVICE_PICCO
  out.displayedKnown = _batteryEstimate.known();
  out.displayedPercent = _batteryEstimate.percentage();
  out.estimateState = static_cast<int16_t>(_batteryEstimate.state().power);
  out.settlingMs = _batteryEstimate.state().settlingMs;
  const uint64_t nowMs = esp_rtc_get_time_us() / 1000;
  out.sampleAgeMs = static_cast<uint32_t>(
      std::min<uint64_t>(nowMs >= _batterySampleRtcMs ? nowMs - _batterySampleRtcMs : 0, UINT32_MAX));
  out.resumed = _batteryResumed;
#else
  out.displayedKnown = _batteryPollStarted;
  out.displayedPercent =
      BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0 ? _batteryCachedPercent : _batteryCachedPercent / 10;
  out.sampleAgeMs = millis() - _batteryLastPollMs;
#endif
  return true;
}
#endif

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  ++powerManager.lockCount;
  xSemaphoreGive(powerManager.modeMutex);
  // Immediately restore normal CPU frequency if currently in low-power mode.
  powerManager.setPowerSaving(false);
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  --powerManager.lockCount;
  xSemaphoreGive(powerManager.modeMutex);
}

#if FREEINK_DEVICE_SILKSCREEN && SILKSCREEN_BATLOG
namespace {
// Main-loop only. One bounded batch, no file kept open between samples.
char chargeLogBuffer[1024];
size_t chargeLogUsed = 0;
constexpr char CHARGE_LOG_PATH[] = "/silkscreen-battery/charge.csv";
constexpr char CHARGE_LOG_HEADER[] =
    "rtc_ms,uptime_ms,event,raw_mv,ladder,phase,step_mv,light_mv,comp_mv,tenths,shown,flags,cal_count,reference_ms,"
    "reference_mv\n";
}  // namespace

void HalPowerManager::flushBatteryChargeLog() {
  if (!BoardConfig::isSilkscreen() || !chargeLogUsed) return;
  if (Storage.ready() && Storage.ensureDirectoryExists("/silkscreen-battery")) {
    HalFile file = Storage.open(CHARGE_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND);
    if (file) {
      // Bound diagnostic storage to 32 MiB; a full charge trace is much smaller.
      bool ok = file.fileSize() < 32UL * 1024 * 1024;
      if (ok && file.fileSize() == 0)
        ok = file.write(CHARGE_LOG_HEADER, sizeof(CHARGE_LOG_HEADER) - 1) == sizeof(CHARGE_LOG_HEADER) - 1;
      if (ok) ok = file.write(chargeLogBuffer, chargeLogUsed) == chargeLogUsed;
      const bool closed = file.close();
      if (!ok || !closed) LOG_ERR("BATLOG", "Charge sample log write failed or limit reached");
    } else
      LOG_ERR("BATLOG", "Charge sample log open failed");
  }
  // Best effort: never retain stale batches indefinitely or retry in a loop.
  chargeLogUsed = 0;
}

void HalPowerManager::appendBatteryChargeRow(uint32_t now, const char* event) {
  char row[192];
  const auto saved = batteryDisplay.save();
  const int length =
      snprintf(row, sizeof(row), "%lu,%lu,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%lu,%u\n", static_cast<unsigned long>(now),
               static_cast<unsigned long>(millis()), event, batteryDisplay.rawMv(),
               static_cast<unsigned>(BatteryMonitor::chargeStatus()), static_cast<unsigned>(batteryDisplay.phase()),
               batteryDisplay.stepMv(), batteryDisplay.lightCorrectionMv(), batteryDisplay.compensatedMv(),
               saved.tenths, saved.shown, batteryDisplay.flags(), batteryDisplay.calibration().count,
               static_cast<unsigned long>(batteryDisplay.completeReferenceAt()), batteryDisplay.completeReferenceMv());
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(row)) return;
  if (chargeLogUsed + length > sizeof(chargeLogBuffer)) flushBatteryChargeLog();
  memcpy(chargeLogBuffer + chargeLogUsed, row, length);
  chargeLogUsed += length;
}
#endif
