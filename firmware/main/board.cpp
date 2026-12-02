#include "board.h"

#include <stdio.h>

#include "driver/gpio.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

bool     g_btnPressed    = false;
bool     g_btnTriggered  = false;
uint32_t g_btnPressedAt  = 0;

void readStaMac(uint8_t mac[6]) {
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
    for (int i = 0; i < 6; ++i) mac[i] = 0;
  }
}

}  // namespace

void board_init() {
#if CONFIG_SUCKER_STATUS_LED_GPIO >= 0
  gpio_config_t ledCfg = {};
  ledCfg.pin_bit_mask = 1ULL << CONFIG_SUCKER_STATUS_LED_GPIO;
  ledCfg.mode         = GPIO_MODE_OUTPUT;
  ledCfg.pull_up_en   = GPIO_PULLUP_DISABLE;
  ledCfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  ledCfg.intr_type    = GPIO_INTR_DISABLE;
  gpio_config(&ledCfg);
  board_set_status_led(false);
#endif

#if CONFIG_SUCKER_BOOT_BTN_GPIO >= 0
  gpio_config_t btnCfg = {};
  btnCfg.pin_bit_mask = 1ULL << CONFIG_SUCKER_BOOT_BTN_GPIO;
  btnCfg.mode         = GPIO_MODE_INPUT;
  btnCfg.pull_up_en   = GPIO_PULLUP_ENABLE;
  btnCfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  btnCfg.intr_type    = GPIO_INTR_DISABLE;
  gpio_config(&btnCfg);
#endif

#if CONFIG_SUCKER_HAS_C6_RF_SWITCH
  // XIAO ESP32C6 板载 RF 天线开关：
  // GPIO3 = LOW 使能 RF 开关电源；GPIO14 = LOW 选板载陶瓷天线，HIGH 选外置 U.FL 天线
  gpio_config_t rfCfg = {};
  rfCfg.pin_bit_mask = (1ULL << 3) | (1ULL << 14);
  rfCfg.mode         = GPIO_MODE_OUTPUT;
  rfCfg.pull_up_en   = GPIO_PULLUP_DISABLE;
  rfCfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  rfCfg.intr_type    = GPIO_INTR_DISABLE;
  gpio_config(&rfCfg);
  gpio_set_level(GPIO_NUM_3, 0);
#if CONFIG_SUCKER_C6_USE_EXTERNAL_ANTENNA
  gpio_set_level(GPIO_NUM_14, 1);
#else
  gpio_set_level(GPIO_NUM_14, 0);
#endif
#endif
}

void board_set_status_led(bool on) {
#if CONFIG_SUCKER_STATUS_LED_GPIO >= 0
  // XIAO ESP32S3 (GPIO21) 与 ESP32C6 (GPIO15) 用户 LED 均为低电平点亮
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
  const bool low = (gpio_get_level(static_cast<gpio_num_t>(CONFIG_SUCKER_BOOT_BTN_GPIO)) == 0);
  if (!low) {
    g_btnPressed   = false;
    g_btnTriggered = false;
    return false;
  }

  if (!g_btnPressed) {
    g_btnPressed   = true;
    g_btnPressedAt = nowMs;
    return false;
  }

  if (!g_btnTriggered &&
      static_cast<int32_t>(nowMs - g_btnPressedAt) >= static_cast<int32_t>(CONFIG_SUCKER_BOOT_HOLD_MS)) {
    g_btnTriggered = true;
    return true;
  }
  return false;
#endif
}

void board_get_device_id(char* out, size_t outSize) {
  uint8_t mac[6];
  readStaMac(mac);
  snprintf(out, outSize, "sucker-%02x%02x", mac[4], mac[5]);
}

void board_get_ap_ssid(char* out, size_t outSize) {
  uint8_t mac[6];
  readStaMac(mac);
  snprintf(out, outSize, "%s%02X%02X", CONFIG_SUCKER_AP_SSID_PREFIX, mac[4], mac[5]);
}

uint32_t board_now_ms() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

}  // namespace sucker_app
