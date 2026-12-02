#include "controller.h"

namespace sucker {

Controller::Controller(OutputDriver& driver) : driver_(driver) {}

bool Controller::begin(uint32_t now) {
  const bool ok = driver_.begin();
  driver_.allOff();
  outMode_ = OutMode::Servo;
  driver_.setMode(outMode_);
  stopAll(now);
  lastCmdAt_ = now;
  return ok;
}

void Controller::touch(uint32_t now) {
  lastCmdAt_ = now;
}

void Controller::writeOne(uint8_t kind, uint8_t idx, bool on) {
  const uint8_t ch = (kind == 0) ? CH_PUMP[idx] : CH_VALVE[idx];
  driver_.writeChannel(ch, on);
}

void Controller::writeAllPumps(bool on) {
  for (uint8_t i = 0; i < N_PUMP; ++i) {
    writeOne(0, i, on);
  }
}

void Controller::writeAllValves(bool on) {
  for (uint8_t i = 0; i < N_VALVE; ++i) {
    writeOne(1, i, on);
  }
}

void Controller::applyOutputs() {
  writeAllPumps(pumpOn_);
  writeAllValves(valveOn_);
  driver_.setStatusLed(pumpOn_);
  stateDirty_ = true;
}

void Controller::cancelTest() {
  if (!testActive_) return;
  testActive_ = false;
  writeOne(testKind_, testIdx_, false);
  stateDirty_ = true;
}

void Controller::setPump(bool on) {
  if (pumpOn_ == on) return;
  pumpOn_ = on;
  writeAllPumps(pumpOn_);
  driver_.setStatusLed(pumpOn_);
  stateDirty_ = true;
}

void Controller::setValve(bool on) {
  if (valveOn_ == on) return;
  valveOn_ = on;
  writeAllValves(valveOn_);
  stateDirty_ = true;
}

void Controller::stopAll(uint32_t now) {
  (void)now;
  pumpTimerActive_  = false;
  valveTimerActive_ = false;
  pumpOffAt_        = 0;
  valveOffAt_       = 0;
  cancelTest();

  const bool changed = pumpOn_ || valveOn_;
  pumpOn_  = false;
  valveOn_ = false;
  applyOutputs();
  if (!changed) {
    stateDirty_ = true;
  }
}

void Controller::pick(uint32_t ms, uint32_t now) {
  lastCmdAt_ = now;
  cancelTest();
  valveTimerActive_ = false;
  setValve(false);  // 吸取时电磁阀必须先关闭，否则真空被破坏
  setPump(true);
  if (ms > 0) {
    pumpTimerActive_ = true;
    pumpOffAt_ = now + ms;
  } else {
    pumpTimerActive_ = false;
    pumpOffAt_ = 0;
  }
}

void Controller::drop(uint32_t ms, uint32_t now) {
  lastCmdAt_ = now;
  cancelTest();
  pumpTimerActive_ = false;
  setPump(false);   // 先停泵
  setValve(true);   // 再开阀脉冲进气破除真空
  valveTimerActive_ = true;
  valveOffAt_ = now + (ms > 0 ? ms : 1U);
}

void Controller::stop(uint32_t now) {
  lastCmdAt_ = now;
  stopAll(now);
}

uint32_t Controller::testChannel(uint8_t kind, uint8_t idx, uint32_t ms, uint32_t now) {
  lastCmdAt_ = now;
  stopAll(now);  // 单路测试是隔离的，先把其他路全部关闭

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

void Controller::setMode(OutMode mode, uint32_t now) {
  lastCmdAt_ = now;
  // 切换模式前确保所有输出全部关闭，避免电平突变或冲突
  pumpTimerActive_  = false;
  valveTimerActive_ = false;
  pumpOffAt_        = 0;
  valveOffAt_       = 0;
  pumpOn_           = false;
  valveOn_          = false;
  testActive_       = false;

  outMode_ = mode;
  driver_.allOff();
  driver_.setMode(mode);
  applyOutputs();
}

void Controller::setPickMs(uint32_t ms) {
  pickMs_ = ms;
  stateDirty_ = true;
}

void Controller::setDropMs(uint32_t ms) {
  dropMs_ = ms;
  stateDirty_ = true;
}

uint32_t Controller::setWatchdogMs(uint32_t ms) {
  if (ms > 0 && ms < MIN_WATCHDOG_MS) {
    ms = MIN_WATCHDOG_MS;
  }
  watchdogMs_ = ms;
  stateDirty_ = true;
  return watchdogMs_;
}

TickResult Controller::tick(uint32_t now) {
  TickResult res;

  // 1. 单路测试到期关闭
  if (testActive_ && static_cast<int32_t>(now - testOffAt_) >= 0) {
    testActive_ = false;
    stopAll(now);
    res.stateChanged = true;
  }

  // 2. 定时关闭（吸取计时 / 放气脉冲计时）
  if (pumpTimerActive_ && pumpOn_ && static_cast<int32_t>(now - pumpOffAt_) >= 0) {
    pumpTimerActive_ = false;
    pumpOffAt_ = 0;
    setPump(false);
    res.stateChanged = true;
  }
  if (valveTimerActive_ && valveOn_ && static_cast<int32_t>(now - valveOffAt_) >= 0) {
    valveTimerActive_ = false;
    valveOffAt_ = 0;
    setValve(false);
    res.stateChanged = true;
  }

  // 3. 看门狗安全兜底
  // 使用有符号时间差：既兼容 uint32_t 49.7 天回绕，也确保即使 lastCmdAt 晚于 now 也绝不误触发。
  if (watchdogMs_ > 0 && (pumpOn_ || valveOn_ || testActive_) &&
      static_cast<int32_t>(now - lastCmdAt_) > static_cast<int32_t>(watchdogMs_)) {
    stopAll(now);
    lastCmdAt_ = now;
    res.watchdogTriggered = true;
    res.stateChanged = true;
  }

  return res;
}

bool Controller::consumeStateDirty(bool force) {
  if (!force && !stateDirty_ &&
      pumpOn_ == lastReportedPump_ &&
      valveOn_ == lastReportedValve_) {
    return false;
  }
  lastReportedPump_  = pumpOn_;
  lastReportedValve_ = valveOn_;
  stateDirty_        = false;
  return true;
}

}  // namespace sucker
