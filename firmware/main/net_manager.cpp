#include "net_manager.h"

#include <stdio.h>
#include <string.h>

#include "board.h"
#include "captive_dns.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mdns.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

enum class NetMode : uint8_t {
  Offline = 0,
  StaOnly,
  ApOnly,
  ApSta,
};

NvsStore*         g_store       = nullptr;
SemaphoreHandle_t g_lock        = nullptr;
esp_netif_t*      g_staNetif    = nullptr;
esp_netif_t*      g_apNetif     = nullptr;

WifiCredentials g_creds;
char            g_apSsid[33]    = "";
char            g_hostname[33]  = "";
char            g_staIp[16]     = "";

NetMode         g_mode          = NetMode::Offline;
bool            g_staConnected  = false;
uint8_t         g_apClients     = 0;
bool            g_mdnsStarted   = false;
bool            g_statusDirty   = true;

uint32_t        g_staStartedAt  = 0;
uint32_t        g_lastRetryAt   = 0;

void copyStr(char* dst, size_t cap, const char* src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  strncpy(dst, src, cap - 1);
  dst[cap - 1] = '\0';
}

void ensureMdns() {
  if (!g_mdnsStarted) {
    if (mdns_init() != ESP_OK) return;
    g_mdnsStarted = true;
    mdns_service_add("Electronic-Sucker", "_http", "_tcp", 80, nullptr, 0);
  }
  mdns_hostname_set(g_hostname);
  mdns_instance_name_set("Electronic-Sucker");
}

void configureApSettings() {
  wifi_config_t apCfg = {};
  copyStr(reinterpret_cast<char*>(apCfg.ap.ssid), sizeof(apCfg.ap.ssid), g_apSsid);
  apCfg.ap.ssid_len       = static_cast<uint8_t>(strlen(g_apSsid));
  apCfg.ap.channel        = 1;
  apCfg.ap.max_connection = 4;

  const size_t passLen = strlen(CONFIG_SUCKER_AP_PASSWORD);
  if (passLen >= 8) {
    copyStr(reinterpret_cast<char*>(apCfg.ap.password), sizeof(apCfg.ap.password),
            CONFIG_SUCKER_AP_PASSWORD);
    apCfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
  } else {
    apCfg.ap.password[0] = '\0';
    apCfg.ap.authmode    = WIFI_AUTH_OPEN;
  }
  esp_wifi_set_config(WIFI_IF_AP, &apCfg);
}

void configureStaSettings() {
  wifi_config_t staCfg = {};
  copyStr(reinterpret_cast<char*>(staCfg.sta.ssid), sizeof(staCfg.sta.ssid), g_creds.ssid);
  copyStr(reinterpret_cast<char*>(staCfg.sta.password), sizeof(staCfg.sta.password),
          g_creds.password);
  staCfg.sta.threshold.authmode =
      (g_creds.password[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
  staCfg.sta.pmf_cfg.capable  = true;
  staCfg.sta.pmf_cfg.required = false;
  esp_wifi_set_config(WIFI_IF_STA, &staCfg);
}

void enterApOnlyLocked() {
  esp_wifi_disconnect();
  esp_wifi_set_mode(WIFI_MODE_AP);
  configureApSettings();
  g_mode         = NetMode::ApOnly;
  g_staConnected = false;
  g_staIp[0]     = '\0';
  g_statusDirty  = true;
  captive_dns_start();
}

void enterStaConnectLocked(uint32_t nowMs) {
  captive_dns_stop();
  esp_wifi_set_mode(WIFI_MODE_STA);
  configureStaSettings();
  g_mode         = NetMode::StaOnly;
  g_staConnected = false;
  g_apClients    = 0;
  g_staIp[0]     = '\0';
  g_staStartedAt = nowMs;
  g_lastRetryAt  = nowMs;
  g_statusDirty  = true;
  esp_wifi_connect();
}

void enterApStaFallbackLocked(uint32_t nowMs) {
  esp_wifi_set_mode(WIFI_MODE_APSTA);
  configureApSettings();
  configureStaSettings();
  g_mode        = NetMode::ApSta;
  g_lastRetryAt = nowMs;
  g_statusDirty = true;
  captive_dns_start();
}

void wifiEventHandler(void*, esp_event_base_t base, int32_t id, void* data) {
  if (g_lock == nullptr) return;
  xSemaphoreTake(g_lock, portMAX_DELAY);

  if (base == WIFI_EVENT) {
    if (id == WIFI_EVENT_STA_DISCONNECTED) {
      const bool wasConnected = g_staConnected;
      g_staConnected          = false;
      g_staIp[0]              = '\0';
      g_statusDirty           = true;
      // 已连上的 STA 断线时刷新起始计时，给路由器瞬断 10s 重连窗口，并避免 24.8 天运行后计时回绕
      if (wasConnected) {
        g_staStartedAt = board_now_ms();
      }
      // 仅在纯 STA 初始连接窗口内快速重连；在 APSTA 态严禁自动扫网踢掉 AP 客户端
      if (g_mode == NetMode::StaOnly && g_creds.configured) {
        esp_wifi_connect();
      }
    } else if (id == WIFI_EVENT_AP_STACONNECTED) {
      if (g_apClients < 255) ++g_apClients;
      g_statusDirty = true;
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
      if (g_apClients > 0) --g_apClients;
      g_statusDirty = true;
    } else if (id == WIFI_EVENT_AP_STOP) {
      g_apClients   = 0;
      g_statusDirty = true;
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    const auto* ev = static_cast<const ip_event_got_ip_t*>(data);
    snprintf(g_staIp, sizeof(g_staIp), IPSTR, IP2STR(&ev->ip_info.ip));
    g_staConnected = true;
    g_statusDirty  = true;
    // 关闭 Modem-sleep 省电模式，消除 100~300 ms Wi-Fi 延迟抖动
    esp_wifi_set_ps(WIFI_PS_NONE);
    ensureMdns();
  }

  xSemaphoreGive(g_lock);
}

}  // namespace

bool net_manager_init(NvsStore* store) {
  g_store = store;
  g_lock  = xSemaphoreCreateMutex();

  board_get_ap_ssid(g_apSsid, sizeof(g_apSsid));
  board_get_device_id(g_hostname, sizeof(g_hostname));

  if (g_store != nullptr) {
    g_store->loadWifi(g_creds);
    if (g_creds.hostname[0] != '\0') {
      copyStr(g_hostname, sizeof(g_hostname), g_creds.hostname);
    }
  }

  if (esp_netif_init() != ESP_OK) return false;
  esp_err_t evErr = esp_event_loop_create_default();
  if (evErr != ESP_OK && evErr != ESP_ERR_INVALID_STATE) return false;

  g_staNetif = esp_netif_create_default_wifi_sta();
  g_apNetif  = esp_netif_create_default_wifi_ap();
  if (g_staNetif) {
    esp_netif_set_hostname(g_staNetif, g_hostname);
  }

  wifi_init_config_t initCfg = WIFI_INIT_CONFIG_DEFAULT();
  if (esp_wifi_init(&initCfg) != ESP_OK) return false;

  esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifiEventHandler, nullptr);
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifiEventHandler, nullptr);

  esp_wifi_set_storage(WIFI_STORAGE_RAM);  // 凭证由 NvsStore 统一管控，不依赖 Wi-Fi 隐式 NVS

  xSemaphoreTake(g_lock, portMAX_DELAY);
  if (g_creds.configured) {
    esp_wifi_set_mode(WIFI_MODE_STA);
    configureStaSettings();
    g_mode         = NetMode::StaOnly;
    g_staStartedAt = board_now_ms();
    g_lastRetryAt  = g_staStartedAt;
  } else {
    esp_wifi_set_mode(WIFI_MODE_AP);
    configureApSettings();
    g_mode = NetMode::ApOnly;
  }
  xSemaphoreGive(g_lock);

  if (esp_wifi_start() != ESP_OK) return false;

  xSemaphoreTake(g_lock, portMAX_DELAY);
  if (g_mode == NetMode::StaOnly) {
    esp_wifi_connect();
  } else {
    captive_dns_start();
  }
  xSemaphoreGive(g_lock);
  return true;
}

bool net_manager_poll(uint32_t nowMs, bool outputsActive) {
  if (g_lock == nullptr) return false;
  xSemaphoreTake(g_lock, portMAX_DELAY);

  if (g_mode == NetMode::StaOnly && !g_staConnected && g_creds.configured) {
    // 上电/切网 10s 连不上路由器 -> 自动拉起 AP+STA 救援热点
    if (static_cast<int32_t>(nowMs - g_staStartedAt) >=
        static_cast<int32_t>(CONFIG_SUCKER_STA_CONNECT_TIMEOUT_MS)) {
      enterApStaFallbackLocked(nowMs);
    }
  } else if (g_mode == NetMode::ApSta) {
    // 防踢线硬规则：仅在 AP 无客户端连接 且 所有泵阀均关闭空闲时，才允许后台扫网或关闭 AP
    if (g_apClients == 0 && !outputsActive) {
      if (g_staConnected) {
        // STA 已恢复连上且无人连 AP -> 收敛回纯 STA，释放 AP 与 DNS 内存
        captive_dns_stop();
        esp_wifi_set_mode(WIFI_MODE_STA);
        g_mode        = NetMode::StaOnly;
        g_statusDirty = true;
      } else if (g_creds.configured &&
                 static_cast<int32_t>(nowMs - g_lastRetryAt) >=
                     static_cast<int32_t>(CONFIG_SUCKER_STA_RETRY_INTERVAL_MS)) {
        g_lastRetryAt = nowMs;
        esp_wifi_connect();
      }
    }
  }

  const bool dirty = g_statusDirty;
  g_statusDirty    = false;
  xSemaphoreGive(g_lock);
  return dirty;
}

bool net_manager_apply_command(const sucker::WifiCommand& cmd, char* errBuf, size_t errCap) {
  if (g_lock == nullptr || g_store == nullptr) {
    copyStr(errBuf, errCap, "net manager not initialized");
    return false;
  }

  xSemaphoreTake(g_lock, portMAX_DELAY);
  if (cmd.action == sucker::WifiAction::Reset) {
    g_store->clearWifi();
    g_creds.configured  = false;
    g_creds.ssid[0]     = '\0';
    g_creds.password[0] = '\0';
    enterApOnlyLocked();
    xSemaphoreGive(g_lock);
    return true;
  }

  WifiCredentials next = g_creds;
  next.configured      = true;
  copyStr(next.ssid, sizeof(next.ssid), cmd.ssid);
  if (cmd.hasPassword) {
    copyStr(next.password, sizeof(next.password), cmd.password);
  } else {
    next.password[0] = '\0';
  }
  if (cmd.hasHostname && cmd.hostname[0] != '\0') {
    copyStr(next.hostname, sizeof(next.hostname), cmd.hostname);
    copyStr(g_hostname, sizeof(g_hostname), cmd.hostname);
    if (g_staNetif) esp_netif_set_hostname(g_staNetif, g_hostname);
  }

  if (!g_store->saveWifi(next)) {
    xSemaphoreGive(g_lock);
    copyStr(errBuf, errCap, "failed to save wifi to NVS");
    return false;
  }

  g_creds = next;
  enterStaConnectLocked(board_now_ms());
  xSemaphoreGive(g_lock);
  return true;
}

void net_manager_reset_wifi() {
  char dummy[16] = "";
  sucker::WifiCommand cmd;
  cmd.action = sucker::WifiAction::Reset;
  net_manager_apply_command(cmd, dummy, sizeof(dummy));
}

bool net_manager_is_ap_active() {
  if (g_lock == nullptr) return false;
  xSemaphoreTake(g_lock, portMAX_DELAY);
  const bool ap = (g_mode == NetMode::ApOnly || g_mode == NetMode::ApSta);
  xSemaphoreGive(g_lock);
  return ap;
}

void net_manager_get_status(sucker::NetStatus& out, bool wsControl, uint8_t wsViews) {
  out           = sucker::NetStatus{};
  out.wsControl = wsControl;
  out.wsViews   = wsViews;
  out.wsClients = static_cast<uint8_t>((wsControl ? 1U : 0U) + wsViews);
  if (g_lock == nullptr) return;

  xSemaphoreTake(g_lock, portMAX_DELAY);
  switch (g_mode) {
    case NetMode::StaOnly: copyStr(out.mode, sizeof(out.mode), "sta"); break;
    case NetMode::ApOnly:  copyStr(out.mode, sizeof(out.mode), "ap"); break;
    case NetMode::ApSta:   copyStr(out.mode, sizeof(out.mode), "apsta"); break;
    default:               copyStr(out.mode, sizeof(out.mode), "offline"); break;
  }

  if (g_staConnected) {
    copyStr(out.ssid, sizeof(out.ssid), g_creds.ssid);
    copyStr(out.ip, sizeof(out.ip), g_staIp);
    wifi_ap_record_t apRec = {};
    if (esp_wifi_sta_get_ap_info(&apRec) == ESP_OK) {
      out.hasRssi = true;
      out.rssi    = apRec.rssi;
    }
  } else if (g_mode == NetMode::ApOnly || g_mode == NetMode::ApSta) {
    copyStr(out.ssid, sizeof(out.ssid), g_apSsid);
    copyStr(out.ip, sizeof(out.ip), "192.168.4.1");
  } else {
    copyStr(out.ssid, sizeof(out.ssid), g_creds.ssid);
  }

  if (g_hostname[0] != '\0') {
    snprintf(out.mdns, sizeof(out.mdns), "%s.local", g_hostname);
  }
  xSemaphoreGive(g_lock);
}

}  // namespace sucker_app
