#pragma once

#include <stdint.h>

#include "sucker/config.h"
#include "sucker/config_store.h"
#include "sucker/output_driver.h"

namespace sucker {

struct TickResult { bool stateChanged = false, watchdogTriggered = false; };

struct VacuumReading {
  bool present = false, hasVacuum = false, hasGripped = false, gripped = false;
  float vacuumKpa = 0.0f;
};

struct ConfigPatch {
  bool     hasPickMs = false, hasDropMs = false, hasWatchdogMs = false, hasMode = false;
  uint32_t pickMs = 0, dropMs = 0, watchdogMs = 0;
  OutMode  mode = OutMode::Servo;
};

class Controller {
public:
  explicit Controller(OutputDriver& driver, ConfigStore* store = nullptr)
      : driver_(driver), store_(store) {}

  bool       begin(uint32_t now);
  void       touch(uint32_t now) { lastCmdAt_ = now; }
  bool       pick(uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now) { return activate(0, zoneMask, ms, hasMs, now); }
  bool       drop(uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now) { return activate(1, zoneMask, ms, hasMs, now); }
  void       stop(uint32_t now) { lastCmdAt_ = now; stopAll(); }
  uint32_t   testChannel(uint8_t kind, uint8_t idx, uint32_t ms, uint32_t now);
  void       applyConfig(const ConfigPatch& patch, uint32_t now);
  void       setMode(OutMode mode, uint32_t now) { ConfigPatch p; p.hasMode = true; p.mode = mode; applyConfig(p, now); }
  void       setPickMs(uint32_t ms) { cfg_.pickMs = ms; stateDirty_ = true; persistIfChanged(); }
  void       setDropMs(uint32_t ms) { cfg_.dropMs = ms; stateDirty_ = true; persistIfChanged(); }
  uint32_t   setWatchdogMs(uint32_t ms) { cfg_.watchdogMs = clampWatchdog(ms); stateDirty_ = true; persistIfChanged(); return cfg_.watchdogMs; }
  TickResult tick(uint32_t now);
  void       setVacuumReading(const VacuumReading& r) { vacuum_ = r; stateDirty_ = true; }

  bool                   pumpOn(uint8_t idx) const { return idx < N_ZONES && ch_[0][idx].on; }
  bool                   valveOn(uint8_t idx) const { return idx < N_ZONES && ch_[1][idx].on; }
  bool                   anyPumpOn() const { return anyOn(0); }
  bool                   anyValveOn() const { return anyOn(1); }
  bool                   anyOutputActive() const { return anyOn(0) || anyOn(1) || testActive_; }
  OutMode                outMode() const { return cfg_.mode; }
  uint32_t               pickMs() const { return cfg_.pickMs; }
  uint32_t               dropMs() const { return cfg_.dropMs; }
  uint32_t               watchdogMs() const { return cfg_.watchdogMs; }
  const PersistedConfig& config() const { return cfg_; }
  const VacuumReading&   vacuum() const { return vacuum_; }
  bool                   testActive() const { return testActive_; }
  uint8_t                testKind() const { return testKind_; }
  uint8_t                testIdx() const { return testIdx_; }
  bool                   driverReady() const { return driver_.isReady(); }
  bool                   consumeStateDirty(bool force);

  static uint32_t clampWatchdog(uint32_t ms) { return (ms > 0 && ms < MIN_WATCHDOG_MS) ? MIN_WATCHDOG_MS : ms; }

private:
  struct Chan { bool on = false, timed = false; uint32_t offAt = 0; };

  void writeOne(uint8_t kind, uint8_t idx, bool on) {
    if (idx < N_ZONES) driver_.writeChannel(kind == 0 ? CH_PUMP[idx] : CH_VALVE[idx], on);
  }
  bool anyOn(uint8_t kind) const;
  void setChan(uint8_t kind, uint8_t idx, bool on);
  bool activate(uint8_t kind, uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now);
  void clearState();
  void applyOutputs();
  void cancelTest();
  void stopAll();
  void persistIfChanged();

  OutputDriver&   driver_;
  ConfigStore*    store_       = nullptr;
  PersistedConfig cfg_, savedCfg_;
  bool            hasSavedCfg_ = false;
  Chan            ch_[2][N_ZONES]           = {};
  bool            lastReported_[2][N_ZONES] = {};
  uint32_t        lastCmdAt_                = 0;
  bool            testActive_               = false;
  uint8_t         testKind_ = 0, testIdx_   = 0;
  uint32_t        testOffAt_                = 0;
  VacuumReading   vacuum_;
  bool            stateDirty_               = true;
};

}  // namespace sucker
