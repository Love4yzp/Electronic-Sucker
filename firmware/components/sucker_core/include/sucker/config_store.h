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
    return pickMs == o.pickMs && dropMs == o.dropMs && watchdogMs == o.watchdogMs && mode == o.mode;
  }
  bool operator!=(const PersistedConfig& o) const { return !(*this == o); }
};

class ConfigStore {
public:
  virtual ~ConfigStore() = default;
  virtual bool load(PersistedConfig& out) = 0;
  virtual bool save(const PersistedConfig& cfg) = 0;
};

}  // namespace sucker
