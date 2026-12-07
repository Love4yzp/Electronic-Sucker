#include "app.h"

#include <stdio.h>

#include "driver/gpio.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

bool     g_btnPressed   = false;
bool     g_btnTriggered = false;
uint32_t g_btnPressedAt = 0;

void cfgGpio(uint64_t mask, gpio_mode_t mode, bool pullup = false) {
  gpio_config_t cfg = {};
  cfg.pin_bit_mask = mask;
  cfg.mode         = mode;
  cfg.pull_up_en   = pullup ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
  gpio_config(&cfg);
}

void readStaMac(uint8_t mac[6]) {
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) memset(mac, 0, 6);
}

}  // namespace

void board_init() {
#if CONFIG_SUCKER_STATUS_LED_GPIO >= 0
  cfgGpio(1ULL << CONFIG_SUCKER_STATUS_LED_GPIO, GPIO_MODE_OUTPUT);
  board_set_status_led(false);
#endif
#if CONFIG_SUCKER_BOOT_BTN_GPIO >= 0
  cfgGpio(1ULL << CONFIG_SUCKER_BOOT_BTN_GPIO, GPIO_MODE_INPUT, true);
#endif
#if CONFIG_SUCKER_HAS_C6_RF_SWITCH
  cfgGpio((1ULL << 3) | (1ULL << 14), GPIO_MODE_OUTPUT);
  gpio_set_level(GPIO_NUM_3, 0);
#ifdef CONFIG_SUCKER_C6_USE_EXTERNAL_ANTENNA
  gpio_set_level(GPIO_NUM_14, 1);
#else
  gpio_set_level(GPIO_NUM_14, 0);
#endif
#endif
}

void board_set_status_led(bool on) {
#if CONFIG_SUCKER_STATUS_LED_GPIO >= 0
  gpio_set_level(static_cast<gpio_num_t>(CONFIG_SUCKER_STATUS_LED_GPIO), on ? 0 : 1);
#else
  (void)on;
#endif
}

bool board_poll_boot_reset(uint32_t nowMs) {
#if CONFIG_SUCKER_BOOT_BTN_GPIO < 0
  (void)nowMs;
  return false;
#else
  if (gpio_get_level(static_cast<gpio_num_t>(CONFIG_SUCKER_BOOT_BTN_GPIO)) != 0) {
    g_btnPressed = g_btnTriggered = false;
    return false;
  }
  if (!g_btnPressed) { g_btnPressed = true; g_btnPressedAt = nowMs; return false; }
  if (!g_btnTriggered &&
      static_cast<int32_t>(nowMs - g_btnPressedAt) >= static_cast<int32_t>(CONFIG_SUCKER_BOOT_HOLD_MS)) {
    g_btnTriggered = true;
    return true;
  }
  return false;
#endif
}

void board_get_device_id(char* out, size_t outSize) {
  uint8_t mac[6]; readStaMac(mac);
  snprintf(out, outSize, "sucker-%02x%02x", mac[4], mac[5]);
}

void board_get_ap_ssid(char* out, size_t outSize) {
  uint8_t mac[6]; readStaMac(mac);
  snprintf(out, outSize, "%s%02X%02X", CONFIG_SUCKER_AP_SSID_PREFIX, mac[4], mac[5]);
}

uint32_t board_now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL); }

}  // namespace sucker_app
