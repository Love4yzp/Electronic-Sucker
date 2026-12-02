#pragma once

#include <stdint.h>

#include "sucker/config_store.h"

namespace sucker_app {

struct WifiCredentials {
  bool configured   = false;  // true 表示已配置有效 STA SSID（可尝试连接 STA）
  char ssid[33]     = "";
  char password[65] = "";
  char hostname[33] = "";     // 为空时由外层回退到 sucker-xxxx
};

class NvsStore final : public sucker::ConfigStore {
public:
  bool init();

  // sucker::ConfigStore
  bool load(sucker::PersistedConfig& out) override;
  bool save(const sucker::PersistedConfig& cfg) override;

  // Wi-Fi 凭证管理（包含编译期默认 STA 回退 + 重置防回退标记）
  bool loadWifi(WifiCredentials& out);
  bool saveWifi(const WifiCredentials& creds);
  bool clearWifi();

private:
  bool ready_ = false;
};

}  // namespace sucker_app
