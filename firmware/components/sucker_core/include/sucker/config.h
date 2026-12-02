#pragma once

#include <stdint.h>

// =====================================================================
//  Electronic-Sucker v3.0 —— 核心硬件与协议默认常量
//  平台无关纯 C++17 头文件（ESP-IDF 固件与宿主机 CMake 单测共用）
// =====================================================================

namespace sucker {

constexpr char FW_VERSION[] = "sucker-3.1.1";

#ifndef BOARD_NAME
#define BOARD_NAME "XIAO-ESP32"
#endif

// Grove - 16-Channel PWM Driver (PCA9685) 默认 I2C 地址 0x7F，板载 25.000 MHz 外部有源晶振
#ifndef PCA9685_I2C_ADDR
#define PCA9685_I2C_ADDR 0x7F
#endif

#ifndef PCA9685_USE_EXTCLK
#define PCA9685_USE_EXTCLK 1
#endif

#ifndef PCA9685_OSC_FREQ_HZ
#if PCA9685_USE_EXTCLK
#define PCA9685_OSC_FREQ_HZ 25000000UL
#else
#define PCA9685_OSC_FREQ_HZ 27000000UL
#endif
#endif

constexpr float   PCA9685_PWM_FREQ_HZ  = 50.0f;
constexpr uint8_t PCA9685_NUM_CHANNELS = 16;

// 按 PCA9685 手册 §7.3.5 计算 PRE_SCALE 寄存器值（钳位在 [3, 255]）
constexpr uint8_t calcPca9685Prescale(uint32_t oscHz, float freqHz) {
  return (freqHz <= 0.0f)
             ? 255
             : (((static_cast<float>(oscHz) / (freqHz * 4096.0f)) - 0.5f) < 3.0f
                    ? 3
                    : (((static_cast<float>(oscHz) / (freqHz * 4096.0f)) - 0.5f) > 255.0f
                           ? 255
                           : static_cast<uint8_t>((static_cast<float>(oscHz) / (freqHz * 4096.0f)) - 0.5f)));
}

// 舵机脉宽（微秒）：50 Hz 周期，544 us = 关，2400 us = 开
#ifndef SERVO_US_OFF
#define SERVO_US_OFF 544
#endif

#ifndef SERVO_US_ON
#define SERVO_US_ON 2400
#endif

// ------------------------------- 分区通道映射 -------------------------------
// 0-based 软件通道对应 Grove PCA9685 丝印 P1~P16（CH0=P1）。
// 默认按功能分组：CH0/CH1 接气泵 1/2，CH2/CH3 接电磁阀 1/2，与 v2.0 物理接线 100% 兼容。
constexpr uint8_t MAX_ZONES = 8;
constexpr uint8_t N_ZONES   = 2;

static_assert(N_ZONES >= 1 && N_ZONES <= MAX_ZONES, "N_ZONES must be in [1, 8]");

constexpr uint8_t CH_PUMP[N_ZONES]  = {0, 1};  // Zone 1/2 气泵：CH0 (P1), CH1 (P2)
constexpr uint8_t CH_VALVE[N_ZONES] = {2, 3};  // Zone 1/2 电磁阀：CH2 (P3), CH3 (P4)

constexpr uint8_t ZONE_MASK_ALL = static_cast<uint8_t>((1U << N_ZONES) - 1U);

// 兼容旧常量名
constexpr uint8_t N_PUMP  = N_ZONES;
constexpr uint8_t N_VALVE = N_ZONES;

// ------------------------------- 默认时序与缓冲 -------------------------------
constexpr uint32_t DEFAULT_PICK_MS     = 0;      // 0 = 持续保持到 DROP
constexpr uint32_t DEFAULT_DROP_MS     = 800;    // 放气脉冲时长（ms）
constexpr uint32_t DEFAULT_WATCHDOG_MS = 15000;  // 0 = 显式关闭看门狗
constexpr uint32_t MIN_WATCHDOG_MS     = 6000;   // 非零看门狗安全下限（ms）

constexpr uint32_t TEST_DEFAULT_MS = 800;
constexpr uint32_t TEST_MAX_MS     = 10000;  // 单路点动上限（ms）

// 单行命令缓冲区（支持单行 JSON 指令与长 Wi-Fi 凭证）
constexpr uint16_t SERIAL_LINE_BUF_LEN = 256;

}  // namespace sucker
