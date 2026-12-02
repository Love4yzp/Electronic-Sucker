#include "sucker/controller.h"

namespace sucker {

Controller::Controller(OutputDriver& driver, ConfigStore* store)
    : driver_(driver), store_(store) {}

uint32_t Controller::clampWatchdog(uint32_t ms) {
  if (ms > 0 && ms < MIN_WATCHDOG_MS) {
    return MIN_WATCHDOG_MS;
  }
  return ms;
}

bool Controller::begin(uint32_t now) {
  // 安全第一：在加载配置前先初始化驱动并全关所有通道
  const bool ok = driver_.begin();
  driver_.allOff();

  cfg_ = PersistedConfig{};
  if (store_ != nullptr) {
    PersistedConfig loaded;
    if (store_->load(loaded)) {
      loaded.watchdogMs = clampWatchdog(loaded.watchdogMs);
      if (loaded.mode != OutMode::Servo && loaded.mode != OutMode::Digital) {
        loaded.mode = OutMode::Servo;
      }
      cfg_         = loaded;
      savedCfg_    = loaded;
      hasSavedCfg_ = true;
    }
  }

  driver_.setMode(cfg_.mode);
  stopAll(now);
  lastCmdAt_ = now;
  return ok;
}

void Controller::touch(uint32_t now) {
  lastCmdAt_ = now;
}

void Controller::writeOne(uint8_t kind, uint8_t idx, bool on) {
  if (idx >= N_ZONES) return;
  const uint8_t ch = (kind == 0) ? CH_PUMP[idx] : CH_VALVE[idx];
  driver_.writeChannel(ch, on);
}

bool Controller::anyPumpOn() const {
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (pumpOn_[i]) return true;
  }
  return false;
}

bool Controller::anyValveOn() const {
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (valveOn_[i]) return true;
  }
  return false;
}

bool Controller::anyOutputActive() const {
  return anyPumpOn() || anyValveOn() || testActive_;
}

void Controller::applyOutputs() {
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    writeOne(0, i, pumpOn_[i]);
    writeOne(1, i, valveOn_[i]);
  }
  driver_.setStatusLed(anyPumpOn());
  stateDirty_ = true;
}

void Controller::cancelTest() {
  if (!testActive_) return;
  testActive_ = false;
  writeOne(testKind_, testIdx_, false);
  stateDirty_ = true;
}

void Controller::setZonePump(uint8_t idx, bool on) {
  if (idx >= N_ZONES) return;
  if (pumpOn_[idx] == on) return;
  pumpOn_[idx] = on;
  writeOne(0, idx, on);
  driver_.setStatusLed(anyPumpOn());
  stateDirty_ = true;
}

void Controller::setZoneValve(uint8_t idx, bool on) {
  if (idx >= N_ZONES) return;
  if (valveOn_[idx] == on) return;
  valveOn_[idx] = on;
  writeOne(1, idx, on);
  stateDirty_ = true;
}

void Controller::stopAll(uint32_t now) {
  (void)now;
  cancelTest();
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    pumpTimerActive_[i]  = false;
    valveTimerActive_[i] = false;
    pumpOffAt_[i]        = 0;
    valveOffAt_[i]       = 0;
    pumpOn_[i]           = false;
    valveOn_[i]          = false;
  }
  driver_.allOff();
  applyOutputs();
  stateDirty_ = true;
}

void Controller::persistIfChanged() {
  if (store_ == nullptr) return;
  if (hasSavedCfg_ && cfg_ == savedCfg_) {
    return;
  }
  if (store_->save(cfg_)) {
    savedCfg_    = cfg_;
    hasSavedCfg_ = true;
  }
}

bool Controller::pick(uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now) {
  const uint8_t mask = static_cast<uint8_t>(zoneMask & ZONE_MASK_ALL);
  if (mask == 0) {
    return false;
  }

  lastCmdAt_ = now;
  cancelTest();

  const uint32_t effectiveMs = hasMs ? ms : cfg_.pickMs;

  // 第一阶段：先关闭选中区全部电磁阀（否则真空被大气破坏）
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if ((mask & static_cast<uint8_t>(1U << i)) != 0) {
      valveTimerActive_[i] = false;
      valveOffAt_[i]       = 0;
      setZoneValve(i, false);
    }
  }

  // 第二阶段：再打开选中区全部气泵并配置独立定时
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if ((mask & static_cast<uint8_t>(1U << i)) != 0) {
      setZonePump(i, true);
      if (effectiveMs > 0) {
        pumpTimerActive_[i] = true;
        pumpOffAt_[i]       = now + effectiveMs;
      } else {
        pumpTimerActive_[i] = false;
        pumpOffAt_[i]       = 0;
      }
    }
  }

  return true;
}

bool Controller::drop(uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now) {
  const uint8_t mask = static_cast<uint8_t>(zoneMask & ZONE_MASK_ALL);
  if (mask == 0) {
    return false;
  }

  lastCmdAt_ = now;
  cancelTest();

  const uint32_t reqMs       = hasMs ? ms : cfg_.dropMs;
  const uint32_t effectiveMs = (reqMs > 0) ? reqMs : 1U;

  // 第一阶段：先关闭选中区全部气泵（避免边抽边放）
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if ((mask & static_cast<uint8_t>(1U << i)) != 0) {
      pumpTimerActive_[i] = false;
      pumpOffAt_[i]       = 0;
      setZonePump(i, false);
    }
  }

  // 第二阶段：再打开选中区电磁阀脉冲进气破真空
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if ((mask & static_cast<uint8_t>(1U << i)) != 0) {
      setZoneValve(i, true);
      valveTimerActive_[i] = true;
      valveOffAt_[i]       = now + effectiveMs;
    }
  }

  return true;
}

void Controller::stop(uint32_t now) {
  lastCmdAt_ = now;
  stopAll(now);
}

uint32_t Controller::testChannel(uint8_t kind, uint8_t idx, uint32_t ms, uint32_t now) {
  if (kind > 1 || idx >= N_ZONES) {
    return 0;
  }

  lastCmdAt_ = now;
  stopAll(now);  // 单路点动是隔离测试，先全停其余通道

  if (ms == 0) ms = TEST_DEFAULT_MS;
  if (ms > TEST_MAX_MS) ms = TEST_MAX_MS;

  testActive_ = true;
  testKind_   = kind;
  testIdx_    = idx;
  testOffAt_  = now + ms;
  writeOne(kind, idx, true);
  stateDirty_ = true;
  return ms;
}

void Controller::applyConfig(const ConfigPatch& patch, uint32_t now) {
  lastCmdAt_ = now;

  if (patch.hasPickMs) {
    cfg_.pickMs = patch.pickMs;
    stateDirty_ = true;
  }
  if (patch.hasDropMs) {
    cfg_.dropMs = patch.dropMs;
    stateDirty_ = true;
  }
  if (patch.hasWatchdogMs) {
    cfg_.watchdogMs = clampWatchdog(patch.watchdogMs);
    stateDirty_     = true;
  }
  if (patch.hasMode && patch.mode != cfg_.mode) {
    // 切换输出模式前强制全关所有输出，防止电平突变
    cfg_.mode = patch.mode;
    for (uint8_t i = 0; i < N_ZONES; ++i) {
      pumpTimerActive_[i]  = false;
      valveTimerActive_[i] = false;
      pumpOffAt_[i]        = 0;
      valveOffAt_[i]       = 0;
      pumpOn_[i]           = false;
      valveOn_[i]          = false;
    }
    testActive_ = false;
    driver_.allOff();
    driver_.setMode(cfg_.mode);
    applyOutputs();
  }

  persistIfChanged();
}

void Controller::setMode(OutMode mode, uint32_t now) {
  ConfigPatch patch;
  patch.hasMode = true;
  patch.mode    = mode;
  applyConfig(patch, now);
}

void Controller::setPickMs(uint32_t ms) {
  cfg_.pickMs = ms;
  stateDirty_ = true;
  persistIfChanged();
}

void Controller::setDropMs(uint32_t ms) {
  cfg_.dropMs = ms;
  stateDirty_ = true;
  persistIfChanged();
}

uint32_t Controller::setWatchdogMs(uint32_t ms) {
  cfg_.watchdogMs = clampWatchdog(ms);
  stateDirty_     = true;
  persistIfChanged();
  return cfg_.watchdogMs;
}

void Controller::setVacuumReading(const VacuumReading& reading) {
  vacuum_     = reading;
  stateDirty_ = true;
}

TickResult Controller::tick(uint32_t now) {
  TickResult res;

  // 1. 单路点动测试到期关闭
  if (testActive_ && static_cast<int32_t>(now - testOffAt_) >= 0) {
    testActive_ = false;
    stopAll(now);
    res.stateChanged = true;
  }

  // 2. 分区独立定时关闭（吸取定时 / 放气脉冲）
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (pumpTimerActive_[i] && pumpOn_[i] &&
        static_cast<int32_t>(now - pumpOffAt_[i]) >= 0) {
      pumpTimerActive_[i] = false;
      pumpOffAt_[i]       = 0;
      setZonePump(i, false);
      res.stateChanged = true;
    }
    if (valveTimerActive_[i] && valveOn_[i] &&
        static_cast<int32_t>(now - valveOffAt_[i]) >= 0) {
      valveTimerActive_[i] = false;
      valveOffAt_[i]       = 0;
      setZoneValve(i, false);
      res.stateChanged = true;
    }
  }

  // 3. 看门狗安全兜底
  // 使用 int32_t 有符号时间差：既兼容 uint32_t 回绕，也防 lastCmdAt 意外晚于 now 时误触发。
  if (cfg_.watchdogMs > 0 && anyOutputActive() &&
      static_cast<int32_t>(now - lastCmdAt_) > static_cast<int32_t>(cfg_.watchdogMs)) {
    stopAll(now);
    lastCmdAt_            = now;
    res.watchdogTriggered = true;
    res.stateChanged      = true;
  }

  return res;
}

bool Controller::consumeStateDirty(bool force) {
  bool outputChanged = false;
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (pumpOn_[i] != lastReportedPump_[i] || valveOn_[i] != lastReportedValve_[i]) {
      outputChanged = true;
      break;
    }
  }
  if (!force && !stateDirty_ && !outputChanged) {
    return false;
  }
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    lastReportedPump_[i]  = pumpOn_[i];
    lastReportedValve_[i] = valveOn_[i];
  }
  stateDirty_ = false;
  return true;
}

}  // namespace sucker
