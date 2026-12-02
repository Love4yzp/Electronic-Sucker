#pragma once

#include <stddef.h>
#include <stdint.h>

namespace sucker_app {

void board_init();
void board_set_status_led(bool on);

// 在 Control Task 主循环周期调用；检测到 BOOT 键连续按下 >= CONFIG_SUCKER_BOOT_HOLD_MS 时
// 触发一次 true（松开前不会重复触发）。
bool board_poll_boot_reset(uint32_t nowMs);

// 输出设备标识，例如 "sucker-d6a8"
void board_get_device_id(char* out, size_t outSize);

// 输出 AP 热点名称，例如 "Sucker-D6A8"
void board_get_ap_ssid(char* out, size_t outSize);

uint32_t board_now_ms();

}  // namespace sucker_app
