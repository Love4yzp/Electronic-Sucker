#include "app.h"

#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

constexpr char NS_CFG[]  = "sucker_cfg";
constexpr char NS_WIFI[] = "sucker_wifi";

struct NvsHandle {
  nvs_handle_t h = 0;
  bool         ok;
  NvsHandle(const char* ns, nvs_open_mode_t mode) : ok(nvs_open(ns, mode, &h) == ESP_OK) {}
  ~NvsHandle() { if (ok) nvs_close(h); }
};

bool readStr(nvs_handle_t h, const char* key, char* out, size_t cap) {
  size_t len = cap;
  if (nvs_get_str(h, key, out, &len) == ESP_OK) return true;
  out[0] = '\0';
  return false;
}

}  // namespace

bool NvsStore::init() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    if (nvs_flash_erase() != ESP_OK) return ready_ = false;
    err = nvs_flash_init();
  }
  return ready_ = (err == ESP_OK);
}

bool NvsStore::load(sucker::PersistedConfig& out) {
  if (!ready_) return false;
  NvsHandle n(NS_CFG, NVS_READONLY);
  if (!n.ok) return false;

  sucker::PersistedConfig tmp;
  uint32_t v = 0; uint8_t m = 0; bool any = false;
  if (nvs_get_u32(n.h, "pick_ms", &v) == ESP_OK)     { tmp.pickMs = v; any = true; }
  if (nvs_get_u32(n.h, "drop_ms", &v) == ESP_OK)     { tmp.dropMs = v; any = true; }
  if (nvs_get_u32(n.h, "watchdog_ms", &v) == ESP_OK) { tmp.watchdogMs = v; any = true; }
  if (nvs_get_u8(n.h, "mode", &m) == ESP_OK) {
    tmp.mode = (m == 1) ? sucker::OutMode::Digital : sucker::OutMode::Servo;
    any = true;
  }
  if (!any) return false;
  out = tmp;
  return true;
}

bool NvsStore::save(const sucker::PersistedConfig& cfg) {
  if (!ready_) return false;
  sucker::PersistedConfig existing;
  if (load(existing) && existing == cfg) return true;  // 脏检查防擦写 Flash

  NvsHandle n(NS_CFG, NVS_READWRITE);
  return n.ok &&
         nvs_set_u32(n.h, "pick_ms", cfg.pickMs) == ESP_OK &&
         nvs_set_u32(n.h, "drop_ms", cfg.dropMs) == ESP_OK &&
         nvs_set_u32(n.h, "watchdog_ms", cfg.watchdogMs) == ESP_OK &&
         nvs_set_u8(n.h, "mode", cfg.mode == sucker::OutMode::Digital ? 1 : 0) == ESP_OK &&
         nvs_commit(n.h) == ESP_OK;
}

bool NvsStore::loadWifi(WifiCredentials& out) {
  out = WifiCredentials{};
  if (!ready_) return false;
  {
    NvsHandle n(NS_WIFI, NVS_READONLY);
    if (n.ok) {
      uint8_t cleared = 0;
      const bool hasCleared = (nvs_get_u8(n.h, "cleared", &cleared) == ESP_OK);
      readStr(n.h, "hostname", out.hostname, sizeof(out.hostname));
      if (hasCleared && cleared == 1) return true;  // 用户显式清空，绝不回退默认 SSID
      if (readStr(n.h, "ssid", out.ssid, sizeof(out.ssid)) && out.ssid[0]) {
        readStr(n.h, "pass", out.password, sizeof(out.password));
        out.configured = true;
        return true;
      }
    }
  }
  if (CONFIG_SUCKER_DEFAULT_STA_SSID[0]) {
    sucker::copyStr(out.ssid, sizeof(out.ssid), CONFIG_SUCKER_DEFAULT_STA_SSID);
    sucker::copyStr(out.password, sizeof(out.password), CONFIG_SUCKER_DEFAULT_STA_PASSWORD);
    out.configured = true;
  }
  return true;
}

bool NvsStore::saveWifi(const WifiCredentials& creds) {
  if (!ready_) return false;
  NvsHandle n(NS_WIFI, NVS_READWRITE);
  return n.ok &&
         nvs_set_u8(n.h, "cleared", 0) == ESP_OK &&
         nvs_set_str(n.h, "ssid", creds.ssid) == ESP_OK &&
         nvs_set_str(n.h, "pass", creds.password) == ESP_OK &&
         (!creds.hostname[0] || nvs_set_str(n.h, "hostname", creds.hostname) == ESP_OK) &&
         nvs_commit(n.h) == ESP_OK;
}

bool NvsStore::clearWifi() {
  if (!ready_) return false;
  NvsHandle n(NS_WIFI, NVS_READWRITE);
  return n.ok &&
         nvs_set_u8(n.h, "cleared", 1) == ESP_OK &&
         nvs_set_str(n.h, "ssid", "") == ESP_OK &&
         nvs_set_str(n.h, "pass", "") == ESP_OK &&
         nvs_commit(n.h) == ESP_OK;
}

}  // namespace sucker_app
