#pragma once

#include <stdint.h>
#include "config.h"
#include "output_driver.h"

namespace sucker {

struct TickResult {
  bool stateChanged = false;
  bool watchdogTriggered = false;
};

class Controller {
public:
  explicit Controller(OutputDriver& driver);

  // 初始化控制器并确保所有通道关闭；返回底层驱动是否就绪
  bool begin(uint32_t now);

  // 每次收到有效串口命令时刷新看门狗喂狗时间
  void touch(uint32_t now);

  void pick(uint32_t ms, uint32_t now);
  void drop(uint32_t ms, uint32_t now);
  void stop(uint32_t now);

  // 单路点动测试：kind 0 = 泵，1 = 阀；idx = 0..N-1。返回实际生效时长（已限幅）
  uint32_t testChannel(uint8_t kind, uint8_t idx, uint32_t ms, uint32_t now);

  void setMode(OutMode mode, uint32_t now);
  void setPickMs(uint32_t ms);
  void setDropMs(uint32_t ms);

  // 0 = 关闭看门狗；非 0 值强制不低于 MIN_WATCHDOG_MS（6000 ms）
  uint32_t setWatchdogMs(uint32_t ms);

  // 必须在串口处理完成后调用，防止 now 早于刚写入的 lastCmdAt
  TickResult tick(uint32_t now);

  bool     pumpOn() const { return pumpOn_; }
  bool     valveOn() const { return valveOn_; }
  OutMode  outMode() const { return outMode_; }
  uint32_t pickMs() const { return pickMs_; }
  uint32_t dropMs() const { return dropMs_; }
  uint32_t watchdogMs() const { return watchdogMs_; }
  bool     testActive() const { return testActive_; }
  uint8_t  testKind() const { return testKind_; }
  uint8_t  testIdx() const { return testIdx_; }
  bool     driverReady() const { return driver_.isReady(); }

  bool consumeStateDirty(bool force);

private:
  void writeOne(uint8_t kind, uint8_t idx, bool on);
  void writeAllPumps(bool on);
  void writeAllValves(bool on);
  void applyOutputs();
  void cancelTest();
  void setPump(bool on);
  void setValve(bool on);
  void stopAll(uint32_t now);

  OutputDriver& driver_;

  OutMode  outMode_    = OutMode::Servo;
  bool     pumpOn_     = false;
  bool     valveOn_    = false;

  uint32_t pickMs_     = DEFAULT_PICK_MS;
  uint32_t dropMs_     = DEFAULT_DROP_MS;
  uint32_t watchdogMs_ = DEFAULT_WATCHDOG_MS;

  bool     pumpTimerActive_  = false;
  bool     valveTimerActive_ = false;
  uint32_t pumpOffAt_        = 0;
  uint32_t valveOffAt_       = 0;
  uint32_t lastCmdAt_        = 0;

  bool     testActive_ = false;
  uint8_t  testKind_   = 0;
  uint8_t  testIdx_    = 0;
  uint32_t testOffAt_  = 0;

  bool lastReportedPump_  = false;
  bool lastReportedValve_ = false;
  bool stateDirty_        = true;
};

}  // namespace sucker
