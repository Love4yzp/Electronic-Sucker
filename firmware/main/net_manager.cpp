#include "app.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

enum class NetMode : uint8_t { Offline = 0, StaOnly, ApOnly, ApSta };

NvsStore*         g_store        = nullptr;
SemaphoreHandle_t g_lock         = nullptr;
esp_netif_t*      g_staNetif     = nullptr;
WifiCredentials   g_creds;
char              g_apSsid[33]   = "", g_hostname[33] = "", g_staIp[16] = "";
NetMode           g_mode         = NetMode::Offline;
bool              g_staConnected = false, g_mdnsStarted = false, g_statusDirty = true;
uint8_t           g_apClients    = 0;
uint32_t          g_staStartedAt = 0, g_lastRetryAt = 0;

// ------------------------------ AP 态极简 Captive Portal DNS ------------------------------

volatile bool g_dnsRun = false, g_dnsActive = false;

int buildDnsReply(const uint8_t* req, int reqLen, uint8_t* resp, int cap) {
  if (reqLen < 12 || (req[2] & 0x80U) != 0) return 0;
  int pos = 12;
  while (pos < reqLen && req[pos] != 0) {
    if ((req[pos] & 0xC0U) != 0) return 0;
    pos += 1 + req[pos];
  }
  const int qEnd = pos + 5;
  if (qEnd > reqLen || qEnd + 16 > cap) return 0;

  memcpy(resp, req, static_cast<size_t>(qEnd));
  static constexpr uint8_t kHdr[10] = {0x81, 0x80, 0, 1, 0, 1, 0, 0, 0, 0};
  static constexpr uint8_t kAns[16] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 0x1E, 0, 4, 192, 168, 4, 1};
  memcpy(resp + 2, kHdr, sizeof(kHdr));
  memcpy(resp + qEnd, kAns, sizeof(kAns));
  return qEnd + 16;
}

void dnsTask(void*) {
  const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s >= 0) {
    int reuse = 1;
    struct timeval tv = {0, 200000};
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET; addr.sin_port = htons(53); addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
      uint8_t rx[256], tx[280];
      while (g_dnsRun) {
        struct sockaddr_in peer = {}; socklen_t plen = sizeof(peer);
        const int n = recvfrom(s, rx, sizeof(rx), 0, reinterpret_cast<struct sockaddr*>(&peer), &plen);
        const int out = (n > 0) ? buildDnsReply(rx, n, tx, sizeof(tx)) : 0;
        if (out > 0) sendto(s, tx, static_cast<size_t>(out), 0, reinterpret_cast<struct sockaddr*>(&peer), plen);
      }
    }
    close(s);
  }
  g_dnsRun = false;
  g_dnsActive = false;
  vTaskDelete(nullptr);
}

void dnsStart() {
  if (g_dnsRun || g_dnsActive) return;
  g_dnsRun = true;
  g_dnsActive = true;
  if (xTaskCreate(dnsTask, "captive_dns", 3072, nullptr, 3, nullptr) != pdPASS) {
    g_dnsRun = false;
    g_dnsActive = false;
  }
}

void dnsStop() {
  if (!g_dnsRun && !g_dnsActive) return;
  g_dnsRun = false;
  for (int i = 0; i < 20 && g_dnsActive; ++i) vTaskDelay(pdMS_TO_TICKS(20));
}

// ------------------------------ Wi-Fi 状态机 ------------------------------

void applyApCfg() {
  wifi_config_t cfg = {};
  sucker::copyStr(reinterpret_cast<char*>(cfg.ap.ssid), sizeof(cfg.ap.ssid), g_apSsid);
  cfg.ap.ssid_len = static_cast<uint8_t>(strlen(g_apSsid));
  cfg.ap.channel = 1; cfg.ap.max_connection = 4;
  if (strlen(CONFIG_SUCKER_AP_PASSWORD) >= 8) {
    sucker::copyStr(reinterpret_cast<char*>(cfg.ap.password), sizeof(cfg.ap.password), CONFIG_SUCKER_AP_PASSWORD);
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
  } else {
    cfg.ap.authmode = WIFI_AUTH_OPEN;
  }
  esp_wifi_set_config(WIFI_IF_AP, &cfg);
}

void applyStaCfg() {
  wifi_config_t cfg = {};
  sucker::copyStr(reinterpret_cast<char*>(cfg.sta.ssid), sizeof(cfg.sta.ssid), g_creds.ssid);
  sucker::copyStr(reinterpret_cast<char*>(cfg.sta.password), sizeof(cfg.sta.password), g_creds.password);
  cfg.sta.threshold.authmode = g_creds.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  cfg.sta.pmf_cfg.capable    = true;
  esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

void wifiEventHandler(void*, esp_event_base_t base, int32_t id, void* data) {
  if (!g_lock) return;
  MutexLock lk(g_lock);
  if (base == WIFI_EVENT) {
    if (id == WIFI_EVENT_STA_DISCONNECTED) {
      if (g_staConnected) g_staStartedAt = board_now_ms();
      g_staConnected = false; g_staIp[0] = '\0'; g_statusDirty = true;
      if (g_mode == NetMode::StaOnly && g_creds.configured) esp_wifi_connect();
    } else if (id == WIFI_EVENT_AP_STACONNECTED)  { if (g_apClients < 255) ++g_apClients; g_statusDirty = true; }
    else if (id == WIFI_EVENT_AP_STADISCONNECTED) { if (g_apClients > 0) --g_apClients; g_statusDirty = true; }
    else if (id == WIFI_EVENT_AP_STOP)            { g_apClients = 0; g_statusDirty = true; }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    const auto* ev = static_cast<const ip_event_got_ip_t*>(data);
    snprintf(g_staIp, sizeof(g_staIp), IPSTR, IP2STR(&ev->ip_info.ip));
    g_staConnected = true; g_statusDirty = true;
    esp_wifi_set_ps(WIFI_PS_NONE);
    if (!g_mdnsStarted && mdns_init() == ESP_OK) {
      g_mdnsStarted = true;
      mdns_service_add("Electronic-Sucker", "_http", "_tcp", 80, nullptr, 0);
    }
    if (g_mdnsStarted) { mdns_hostname_set(g_hostname); mdns_instance_name_set("Electronic-Sucker"); }
  }
}

}  // namespace

bool net_manager_init(NvsStore* store) {
  g_store = store;
  g_lock  = xSemaphoreCreateMutex();
  board_get_ap_ssid(g_apSsid, sizeof(g_apSsid));
  board_get_device_id(g_hostname, sizeof(g_hostname));
  if (g_store) {
    g_store->loadWifi(g_creds);
    if (g_creds.hostname[0]) sucker::copyStr(g_hostname, sizeof(g_hostname), g_creds.hostname);
  }

  const esp_err_t evErr = esp_event_loop_create_default();
  if (esp_netif_init() != ESP_OK || (evErr != ESP_OK && evErr != ESP_ERR_INVALID_STATE)) return false;
  g_staNetif = esp_netif_create_default_wifi_sta();
  esp_netif_create_default_wifi_ap();
  if (g_staNetif) esp_netif_set_hostname(g_staNetif, g_hostname);

  wifi_init_config_t initCfg = WIFI_INIT_CONFIG_DEFAULT();
  if (esp_wifi_init(&initCfg) != ESP_OK) return false;
  esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifiEventHandler, nullptr);
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifiEventHandler, nullptr);
  esp_wifi_set_storage(WIFI_STORAGE_RAM);

  {
    MutexLock lk(g_lock);
    if (g_creds.configured) {
      esp_wifi_set_mode(WIFI_MODE_STA); applyStaCfg();
      g_mode = NetMode::StaOnly; g_staStartedAt = g_lastRetryAt = board_now_ms();
    } else {
      esp_wifi_set_mode(WIFI_MODE_AP); applyApCfg();
      g_mode = NetMode::ApOnly;
    }
  }
  if (esp_wifi_start() != ESP_OK) return false;
  MutexLock lk(g_lock);
  if (g_mode == NetMode::StaOnly) esp_wifi_connect(); else dnsStart();
  return true;
}

bool net_manager_poll(uint32_t nowMs, bool outputsActive) {
  if (!g_lock) return false;
  MutexLock lk(g_lock);
  if (g_mode == NetMode::StaOnly && !g_staConnected && g_creds.configured) {
    if (static_cast<int32_t>(nowMs - g_staStartedAt) >= static_cast<int32_t>(CONFIG_SUCKER_STA_CONNECT_TIMEOUT_MS)) {
      esp_wifi_set_mode(WIFI_MODE_APSTA); applyApCfg(); applyStaCfg();
      g_mode = NetMode::ApSta; g_lastRetryAt = nowMs; g_statusDirty = true; dnsStart();
    }
  } else if (g_mode == NetMode::ApSta && g_apClients == 0 && !outputsActive) {
    if (g_staConnected) {
      dnsStop(); esp_wifi_set_mode(WIFI_MODE_STA); g_mode = NetMode::StaOnly; g_statusDirty = true;
    } else if (g_creds.configured &&
               static_cast<int32_t>(nowMs - g_lastRetryAt) >= static_cast<int32_t>(CONFIG_SUCKER_STA_RETRY_INTERVAL_MS)) {
      g_lastRetryAt = nowMs; esp_wifi_connect();
    }
  }
  const bool dirty = g_statusDirty; g_statusDirty = false;
  return dirty;
}

bool net_manager_apply_command(const sucker::WifiCommand& cmd, char* errBuf, size_t errCap) {
  if (!g_lock || !g_store) { sucker::copyStr(errBuf, errCap, "net manager not initialized"); return false; }
  MutexLock lk(g_lock);
  if (cmd.action == sucker::WifiAction::Reset) {
    g_store->clearWifi();
    g_creds.configured = false; g_creds.ssid[0] = g_creds.password[0] = '\0';
    esp_wifi_disconnect(); esp_wifi_set_mode(WIFI_MODE_AP); applyApCfg();
    g_mode = NetMode::ApOnly; g_staConnected = false; g_staIp[0] = '\0'; g_statusDirty = true; dnsStart();
    return true;
  }

  WifiCredentials next = g_creds;
  next.configured = true;
  sucker::copyStr(next.ssid, sizeof(next.ssid), cmd.ssid);
  sucker::copyStr(next.password, sizeof(next.password), cmd.hasPassword ? cmd.password : "");
  if (cmd.hasHostname && cmd.hostname[0]) {
    sucker::copyStr(next.hostname, sizeof(next.hostname), cmd.hostname);
    sucker::copyStr(g_hostname, sizeof(g_hostname), cmd.hostname);
    if (g_staNetif) esp_netif_set_hostname(g_staNetif, g_hostname);
  }
  if (!g_store->saveWifi(next)) { sucker::copyStr(errBuf, errCap, "failed to save wifi to NVS"); return false; }

  g_creds = next;
  dnsStop(); esp_wifi_set_mode(WIFI_MODE_STA); applyStaCfg();
  g_mode = NetMode::StaOnly; g_staConnected = false; g_apClients = 0; g_staIp[0] = '\0';
  g_staStartedAt = g_lastRetryAt = board_now_ms(); g_statusDirty = true;
  esp_wifi_connect();
  return true;
}

void net_manager_reset_wifi() {
  char dummy[16] = ""; sucker::WifiCommand cmd; cmd.action = sucker::WifiAction::Reset;
  net_manager_apply_command(cmd, dummy, sizeof(dummy));
}

bool net_manager_is_ap_active() {
  if (!g_lock) return false;
  MutexLock lk(g_lock);
  return g_mode == NetMode::ApOnly || g_mode == NetMode::ApSta;
}

void net_manager_get_status(sucker::NetStatus& out, bool wsControl, uint8_t wsViews) {
  out = sucker::NetStatus{};
  out.wsControl = wsControl; out.wsViews = wsViews;
  out.wsClients = static_cast<uint8_t>((wsControl ? 1U : 0U) + wsViews);
  if (!g_lock) return;

  MutexLock lk(g_lock);
  static constexpr const char* kModes[] = {"offline", "sta", "ap", "apsta"};
  sucker::copyStr(out.mode, sizeof(out.mode), kModes[static_cast<uint8_t>(g_mode)]);
  if (g_staConnected) {
    sucker::copyStr(out.ssid, sizeof(out.ssid), g_creds.ssid);
    sucker::copyStr(out.ip, sizeof(out.ip), g_staIp);
    wifi_ap_record_t apRec = {};
    if (esp_wifi_sta_get_ap_info(&apRec) == ESP_OK) { out.hasRssi = true; out.rssi = apRec.rssi; }
  } else if (g_mode == NetMode::ApOnly || g_mode == NetMode::ApSta) {
    sucker::copyStr(out.ssid, sizeof(out.ssid), g_apSsid);
    sucker::copyStr(out.ip, sizeof(out.ip), "192.168.4.1");
  } else {
    sucker::copyStr(out.ssid, sizeof(out.ssid), g_creds.ssid);
  }
  if (g_hostname[0]) snprintf(out.mdns, sizeof(out.mdns), "%s.local", g_hostname);
}

}  // namespace sucker_app
