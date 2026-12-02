#pragma once

#include <stdint.h>

#include "sucker/config.h"
#include "sucker/output_driver.h"

namespace sucker {

struct PersistedConfig {
  uint32_t pickMs     = DEFAULT_PICK_MS;
  uint32_t dropMs     = DEFAULT_DROP_MS;
  uint32_t watchdogMs = DEFAULT_WATCHDOG_MS;
  OutMode  mode       = OutMode::Servo;

  bool operator==(const PersistedConfig& o) const {
    return pickMs == o.pickMs && dropMs == o.dropMs && watchdogMs == o.watchdogMs &&
           mode == o.mode;
  }

  bool operator!=(const PersistedConfig& o) const {
    return !(*this == o);
  }
};

// 持久化存储抽象（ESP-IDF 侧由 NVS 实现，宿主机单测由内存 mock 实现）
class ConfigStore {
public:
  virtual ~ConfigStore() = default;

  // 读取已保存配置；若尚未保存返回 false（保持默认值）
  virtual bool load(PersistedConfig& out) = 0;

  // 保存配置；调用方保证仅在配置变化时调用，避免磨损 Flash
  virtual bool save(const PersistedConfig& cfg) = 0;
};

class NullConfigStore final : public ConfigStore {
public:
  bool load(PersistedConfig&) override { return false; }
  bool save(const PersistedConfig&) override { return true; }
};

}  // namespace sucker
