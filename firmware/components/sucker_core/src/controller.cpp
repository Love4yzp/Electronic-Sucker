#include "sucker/controller.h"

namespace sucker {

bool Controller::begin(uint32_t now) {
  const bool ok = driver_.begin();
  driver_.allOff();  // 安全第一：在加载配置前先硬件全关所有通道

  cfg_ = PersistedConfig{};
  if (store_) {
    PersistedConfig loaded;
    if (store_->load(loaded)) {
      loaded.watchdogMs = clampWatchdog(loaded.watchdogMs);
      if (loaded.mode != OutMode::Servo && loaded.mode != OutMode::Digital) loaded.mode = OutMode::Servo;
      cfg_ = savedCfg_ = loaded;
      hasSavedCfg_     = true;
    }
  }
  driver_.setMode(cfg_.mode);
  stopAll();
  lastCmdAt_ = now;
  return ok;
}

bool Controller::anyOn(uint8_t kind) const {
  for (uint8_t i = 0; i < N_ZONES; ++i) if (ch_[kind][i].on) return true;
  return false;
}

void Controller::applyOutputs() {
  for (uint8_t i = 0; i < N_ZONES; ++i) { writeOne(0, i, ch_[0][i].on); writeOne(1, i, ch_[1][i].on); }
  driver_.setStatusLed(anyOn(0));
  stateDirty_ = true;
}

void Controller::cancelTest() {
  if (!testActive_) return;
  testActive_ = false;
  writeOne(testKind_, testIdx_, false);
  stateDirty_ = true;
}

void Controller::setChan(uint8_t kind, uint8_t idx, bool on) {
  if (idx >= N_ZONES || ch_[kind][idx].on == on) return;
  ch_[kind][idx].on = on;
  writeOne(kind, idx, on);
  if (kind == 0) driver_.setStatusLed(anyOn(0));
  stateDirty_ = true;
}

void Controller::clearState() {
  for (uint8_t k = 0; k < 2; ++k) for (uint8_t i = 0; i < N_ZONES; ++i) ch_[k][i] = Chan{};
}

void Controller::stopAll() { cancelTest(); clearState(); driver_.allOff(); applyOutputs(); }

void Controller::persistIfChanged() {
  if (!store_ || (hasSavedCfg_ && cfg_ == savedCfg_)) return;
  if (store_->save(cfg_)) { savedCfg_ = cfg_; hasSavedCfg_ = true; }
}

bool Controller::activate(uint8_t kind, uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now) {
  const uint8_t mask = static_cast<uint8_t>(zoneMask & ZONE_MASK_ALL);
  if (!mask) return false;
  lastCmdAt_ = now;
  cancelTest();

  const uint8_t other = static_cast<uint8_t>(1U - kind);
  uint32_t effMs      = hasMs ? ms : (kind == 0 ? cfg_.pickMs : cfg_.dropMs);
  if (kind == 1 && effMs == 0) effMs = 1U;

  // 第一阶段先关对侧通道（吸取先关阀，放气先关泵），第二阶段再开目标通道
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (mask & (1U << i)) { ch_[other][i].timed = false; ch_[other][i].offAt = 0; setChan(other, i, false); }
  }
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (mask & (1U << i)) {
      setChan(kind, i, true);
      ch_[kind][i].timed = (effMs > 0);
      ch_[kind][i].offAt = (effMs > 0) ? (now + effMs) : 0;
    }
  }
  return true;
}

uint32_t Controller::testChannel(uint8_t kind, uint8_t idx, uint32_t ms, uint32_t now) {
  if (kind > 1 || idx >= N_ZONES) return 0;
  lastCmdAt_ = now;
  stopAll();
  if (ms == 0) ms = TEST_DEFAULT_MS;
  if (ms > TEST_MAX_MS) ms = TEST_MAX_MS;
  testActive_ = true; testKind_ = kind; testIdx_ = idx; testOffAt_ = now + ms;
  writeOne(kind, idx, true);
  stateDirty_ = true;
  return ms;
}

void Controller::applyConfig(const ConfigPatch& patch, uint32_t now) {
  lastCmdAt_ = now;
  if (patch.hasPickMs) { cfg_.pickMs = patch.pickMs; stateDirty_ = true; }
  if (patch.hasDropMs) { cfg_.dropMs = patch.dropMs; stateDirty_ = true; }
  if (patch.hasWatchdogMs) { cfg_.watchdogMs = clampWatchdog(patch.watchdogMs); stateDirty_ = true; }
  if (patch.hasMode && patch.mode != cfg_.mode) {
    // 切换输出模式前强制全关所有输出，防止电平突变
    cfg_.mode = patch.mode; testActive_ = false;
    clearState(); driver_.allOff(); driver_.setMode(cfg_.mode); applyOutputs();
  }
  persistIfChanged();
}

TickResult Controller::tick(uint32_t now) {
  TickResult res;
  if (testActive_ && static_cast<int32_t>(now - testOffAt_) >= 0) {
    testActive_ = false; stopAll(); res.stateChanged = true;
  }
  for (uint8_t k = 0; k < 2; ++k) {
    for (uint8_t i = 0; i < N_ZONES; ++i) {
      if (ch_[k][i].timed && ch_[k][i].on && static_cast<int32_t>(now - ch_[k][i].offAt) >= 0) {
        ch_[k][i].timed = false; ch_[k][i].offAt = 0; setChan(k, i, false); res.stateChanged = true;
      }
    }
  }
  // 有符号时间差比较：兼容 uint32_t 回绕并防 lastCmdAt 晚于 now 时误触发
  if (cfg_.watchdogMs > 0 && anyOutputActive() &&
      static_cast<int32_t>(now - lastCmdAt_) > static_cast<int32_t>(cfg_.watchdogMs)) {
    stopAll(); lastCmdAt_ = now; res.watchdogTriggered = true; res.stateChanged = true;
  }
  return res;
}

bool Controller::consumeStateDirty(bool force) {
  bool changed = false;
  for (uint8_t k = 0; k < 2; ++k) for (uint8_t i = 0; i < N_ZONES; ++i) if (ch_[k][i].on != lastReported_[k][i]) changed = true;
  if (!force && !stateDirty_ && !changed) return false;
  for (uint8_t k = 0; k < 2; ++k) for (uint8_t i = 0; i < N_ZONES; ++i) lastReported_[k][i] = ch_[k][i].on;
  stateDirty_ = false;
  return true;
}

}  // namespace sucker
