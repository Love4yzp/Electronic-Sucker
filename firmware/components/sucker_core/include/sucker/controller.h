#pragma once

#include <stdint.h>

#include "sucker/config.h"
#include "sucker/config_store.h"
#include "sucker/output_driver.h"

namespace sucker {

struct TickResult {
  bool stateChanged      = false;
  bool watchdogTriggered = false;
};

// 远期负压传感器读数预留结构（Backlog A，协议提前固定字段）
struct VacuumReading {
  bool  present    = false;
  bool  hasVacuum  = false;
  float vacuumKpa  = 0.0f;
  bool  hasGripped = false;
  bool  gripped    = false;
};

// 局部配置更新补丁（用于 config 命令，未置 hasXxx 的字段保持不变）
struct ConfigPatch {
  bool     hasPickMs     = false;
  uint32_t pickMs        = 0;
  bool     hasDropMs     = false;
  uint32_t dropMs        = 0;
  bool     hasWatchdogMs = false;
  uint32_t watchdogMs    = 0;
  bool     hasMode       = false;
  OutMode  mode          = OutMode::Servo;
};

class Controller {
public:
  explicit Controller(OutputDriver& driver, ConfigStore* store = nullptr);

  // 上电初始化：先硬件全关 PCA9685，再加载 NVS 配置并校验看门狗安全下限
  bool begin(uint32_t now);

  // 仅由合法控制/保活命令调用，刷新看门狗喂狗时间；只读查询绝不调用
  void touch(uint32_t now);

  // 多区吸取：zoneMask 按位选中 Zone（bit0=Zone1, bit1=Zone2）。
  // hasMs=false 使用默认 pick_ms；hasMs=true && ms==0 强制持续保持。
  bool pick(uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now);

  // 多区放下：先关选中区气泵，再开选中区电磁阀脉冲。
  bool drop(uint8_t zoneMask, uint32_t ms, bool hasMs, uint32_t now);

  // 急停：立即关闭全部通道并取消全部定时器
  void stop(uint32_t now);

  // 单路隔离点动：kind 0=泵, 1=阀；idx=0..N_ZONES-1。返回实际生效时长（已限幅）
  uint32_t testChannel(uint8_t kind, uint8_t idx, uint32_t ms, uint32_t now);

  // 局部更新配置并在值实际变化时持久化（脏检查）
  void applyConfig(const ConfigPatch& patch, uint32_t now);

  // 单独参数设置快捷接口
  void     setMode(OutMode mode, uint32_t now);
  void     setPickMs(uint32_t ms);
  void     setDropMs(uint32_t ms);
  uint32_t setWatchdogMs(uint32_t ms);

  // 必须在命令消费完成后调用，防止 now 早于刚写入的 lastCmdAt
  TickResult tick(uint32_t now);

  // 注入传感器读数（远期负压闭环预留）
  void setVacuumReading(const VacuumReading& reading);

  // 状态查询
  bool pumpOn(uint8_t idx) const { return idx < N_ZONES && pumpOn_[idx]; }
  bool valveOn(uint8_t idx) const { return idx < N_ZONES && valveOn_[idx]; }
  bool anyPumpOn() const;
  bool anyValveOn() const;
  bool anyOutputActive() const;

  OutMode              outMode() const { return cfg_.mode; }
  uint32_t             pickMs() const { return cfg_.pickMs; }
  uint32_t             dropMs() const { return cfg_.dropMs; }
  uint32_t             watchdogMs() const { return cfg_.watchdogMs; }
  const PersistedConfig& config() const { return cfg_; }
  const VacuumReading& vacuum() const { return vacuum_; }

  bool    testActive() const { return testActive_; }
  uint8_t testKind() const { return testKind_; }
  uint8_t testIdx() const { return testIdx_; }
  bool    driverReady() const { return driver_.isReady(); }

  bool consumeStateDirty(bool force);

  static uint32_t clampWatchdog(uint32_t ms);

private:
  void writeOne(uint8_t kind, uint8_t idx, bool on);
  void applyOutputs();
  void cancelTest();
  void setZonePump(uint8_t idx, bool on);
  void setZoneValve(uint8_t idx, bool on);
  void stopAll(uint32_t now);
  void persistIfChanged();

  OutputDriver&   driver_;
  ConfigStore*    store_ = nullptr;
  PersistedConfig cfg_;
  PersistedConfig savedCfg_;
  bool            hasSavedCfg_ = false;

  bool     pumpOn_[N_ZONES]           = {};
  bool     valveOn_[N_ZONES]          = {};
  bool     pumpTimerActive_[N_ZONES]  = {};
  bool     valveTimerActive_[N_ZONES] = {};
  uint32_t pumpOffAt_[N_ZONES]        = {};
  uint32_t valveOffAt_[N_ZONES]       = {};

  uint32_t lastCmdAt_ = 0;

  bool     testActive_ = false;
  uint8_t  testKind_   = 0;
  uint8_t  testIdx_    = 0;
  uint32_t testOffAt_  = 0;

  VacuumReading vacuum_;

  bool lastReportedPump_[N_ZONES]  = {};
  bool lastReportedValve_[N_ZONES] = {};
  bool stateDirty_                 = true;
};

}  // namespace sucker
