#include "nvs_store.h"

#include <string.h>

#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

constexpr char NS_CFG[]  = "sucker_cfg";
constexpr char NS_WIFI[] = "sucker_wifi";

void copyStr(char* dst, size_t cap, const char* src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  strncpy(dst, src, cap - 1);
  dst[cap - 1] = '\0';
}

bool readStrKey(nvs_handle_t h, const char* key, char* out, size_t cap) {
  size_t len = cap;
  if (nvs_get_str(h, key, out, &len) == ESP_OK) {
    return true;
  }
  out[0] = '\0';
  return false;
}

}  // namespace

bool NvsStore::init() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    if (nvs_flash_erase() != ESP_OK) {
      ready_ = false;
      return false;
    }
    err = nvs_flash_init();
  }
  ready_ = (err == ESP_OK);
  return ready_;
}

bool NvsStore::load(sucker::PersistedConfig& out) {
  if (!ready_) return false;
  nvs_handle_t h = 0;
  if (nvs_open(NS_CFG, NVS_READONLY, &h) != ESP_OK) {
    return false;
  }

  sucker::PersistedConfig tmp;
  uint32_t v = 0;
  uint8_t m  = 0;
  bool any   = false;
  if (nvs_get_u32(h, "pick_ms", &v) == ESP_OK) {
    tmp.pickMs = v;
    any        = true;
  }
  if (nvs_get_u32(h, "drop_ms", &v) == ESP_OK) {
    tmp.dropMs = v;
    any        = true;
  }
  if (nvs_get_u32(h, "watchdog_ms", &v) == ESP_OK) {
    tmp.watchdogMs = v;
    any            = true;
  }
  if (nvs_get_u8(h, "mode", &m) == ESP_OK) {
    tmp.mode = (m == 1) ? sucker::OutMode::Digital : sucker::OutMode::Servo;
    any      = true;
  }

  nvs_close(h);
  if (!any) return false;
  out = tmp;
  return true;
}

bool NvsStore::save(const sucker::PersistedConfig& cfg) {
  if (!ready_) return false;

  // 写入前再做一次脏检查，防止不必要擦写 Flash
  sucker::PersistedConfig existing;
  if (load(existing) && existing == cfg) {
    return true;
  }

  nvs_handle_t h = 0;
  if (nvs_open(NS_CFG, NVS_READWRITE, &h) != ESP_OK) {
    return false;
  }

  const bool ok =
      nvs_set_u32(h, "pick_ms", cfg.pickMs) == ESP_OK &&
      nvs_set_u32(h, "drop_ms", cfg.dropMs) == ESP_OK &&
      nvs_set_u32(h, "watchdog_ms", cfg.watchdogMs) == ESP_OK &&
      nvs_set_u8(h, "mode", cfg.mode == sucker::OutMode::Digital ? 1 : 0) == ESP_OK &&
      nvs_commit(h) == ESP_OK;

  nvs_close(h);
  return ok;
}

bool NvsStore::loadWifi(WifiCredentials& out) {
  out = WifiCredentials{};
  if (!ready_) return false;

  nvs_handle_t h = 0;
  if (nvs_open(NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
    uint8_t cleared = 0;
    const bool hasCleared = (nvs_get_u8(h, "cleared", &cleared) == ESP_OK);
    readStrKey(h, "hostname", out.hostname, sizeof(out.hostname));

    if (hasCleared && cleared == 1) {
      // 用户显式通过 BOOT 键或 WIFI RESET 清空过凭证，绝不回退到编译期默认 SSID
      nvs_close(h);
      out.configured = false;
      return true;
    }

    if (readStrKey(h, "ssid", out.ssid, sizeof(out.ssid)) && out.ssid[0] != '\0') {
      readStrKey(h, "pass", out.password, sizeof(out.password));
      out.configured = true;
      nvs_close(h);
      return true;
    }
    nvs_close(h);
  }

  // NVS 中无历史记录时，若本地编译注入了默认 STA 凭证（sdkconfig.local.defaults），使用之
  if (CONFIG_SUCKER_DEFAULT_STA_SSID[0] != '\0') {
    copyStr(out.ssid, sizeof(out.ssid), CONFIG_SUCKER_DEFAULT_STA_SSID);
    copyStr(out.password, sizeof(out.password), CONFIG_SUCKER_DEFAULT_STA_PASSWORD);
    out.configured = true;
  }
  return true;
}

bool NvsStore::saveWifi(const WifiCredentials& creds) {
  if (!ready_) return false;

  nvs_handle_t h = 0;
  if (nvs_open(NS_WIFI, NVS_READWRITE, &h) != ESP_OK) {
    return false;
  }

  const bool ok =
      nvs_set_u8(h, "cleared", 0) == ESP_OK &&
      nvs_set_str(h, "ssid", creds.ssid) == ESP_OK &&
      nvs_set_str(h, "pass", creds.password) == ESP_OK &&
      (creds.hostname[0] == '\0' ? true : (nvs_set_str(h, "hostname", creds.hostname) == ESP_OK)) &&
      nvs_commit(h) == ESP_OK;

  nvs_close(h);
  return ok;
}

bool NvsStore::clearWifi() {
  if (!ready_) return false;

  nvs_handle_t h = 0;
  if (nvs_open(NS_WIFI, NVS_READWRITE, &h) != ESP_OK) {
    return false;
  }

  const bool ok =
      nvs_set_u8(h, "cleared", 1) == ESP_OK &&
      nvs_set_str(h, "ssid", "") == ESP_OK &&
      nvs_set_str(h, "pass", "") == ESP_OK &&
      nvs_commit(h) == ESP_OK;

  nvs_close(h);
  return ok;
}

}  // namespace sucker_app
