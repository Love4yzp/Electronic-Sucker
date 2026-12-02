#pragma once

#include <stdint.h>

// =====================================================================
//  电子吸盘控制器 —— 硬件与默认参数单一配置源
//  平台：Seeed Studio XIAO ESP32 系列 + Grove 16-Channel PWM Driver (PCA9685)
// =====================================================================

namespace sucker {

constexpr char FW_VERSION[] = "sucker-2.0";

#ifndef BOARD_NAME
#define BOARD_NAME "XIAO-ESP32"
#endif

// Grove - 16-Channel PWM Driver (PCA9685) 默认 I2C 地址为 0x7F，且板载 25.000 MHz 外部有源晶振（接 EXTCLK）
// （若使用通用 0x40 无外部晶振 PCA9685 模块，可在 platformio.ini 追加：
//   -DPCA9685_I2C_ADDR=0x40 -DPCA9685_USE_EXTCLK=0）
#ifndef PCA9685_I2C_ADDR
#define PCA9685_I2C_ADDR 0x7F
#endif

#ifndef PCA9685_USE_EXTCLK
#define PCA9685_USE_EXTCLK 1
#endif

// PCA9685 参考时钟频率（Hz）与舵机 PWM 频率（50 Hz = 20 ms 周期）
// 启用板载外部晶振时精确为 25.000 MHz；内部 RC 模式沿用 27 MHz 经验值（可覆写）
#ifndef PCA9685_OSC_FREQ_HZ
#if PCA9685_USE_EXTCLK
#define PCA9685_OSC_FREQ_HZ 25000000UL
#else
#define PCA9685_OSC_FREQ_HZ 27000000UL
#endif
#endif

constexpr float   PCA9685_PWM_FREQ_HZ  = 50.0f;
constexpr uint8_t PCA9685_NUM_CHANNELS = 16;

// 按 PCA9685 手册 §7.3.5 计算 PRE_SCALE 寄存器值（钳位在合法范围 [3, 255]，兼容 C++11 constexpr）
constexpr uint8_t calcPca9685Prescale(uint32_t oscHz, float freqHz) {
  return (freqHz <= 0.0f)
             ? 255
             : (((static_cast<float>(oscHz) / (freqHz * 4096.0f)) - 0.5f) < 3.0f
                    ? 3
                    : (((static_cast<float>(oscHz) / (freqHz * 4096.0f)) - 0.5f) > 255.0f
                           ? 255
                           : static_cast<uint8_t>((static_cast<float>(oscHz) / (freqHz * 4096.0f)) - 0.5f)));
}

// 舵机脉宽（微秒）：与原 Arduino Servo.h 的 0° (544 us) / 180° (2400 us) 一致
// 若实测模块方向相反，对调这两个常量即可
#ifndef SERVO_US_OFF
#define SERVO_US_OFF 544
#endif

#ifndef SERVO_US_ON
#define SERVO_US_ON 2400
#endif

// ------------------------------- 通道映射 -------------------------------
// 软件通道 0~15（0-based）对应 Grove PCA9685 PCB 丝印 P1~P16（1-based，即 CH0=P1）。
// 顺序即 TEST 命令里的 P1/P2、V1/V2；加装更多路同步设备时只需加长数组，其余代码无需改动。
constexpr uint8_t N_PUMP  = 2;
constexpr uint8_t N_VALVE = 2;

constexpr uint8_t CH_PUMP[N_PUMP]   = {0, 1};  // 吸盘（气泵）两路：CH0 (丝印 P1)、CH1 (丝印 P2)
constexpr uint8_t CH_VALVE[N_VALVE] = {2, 3};  // 电磁阀两路：      CH2 (丝印 P3)、CH3 (丝印 P4)

// ------------------------------- 默认参数 -------------------------------
constexpr uint32_t DEFAULT_PICK_MS     = 0;      // 0 = 一直吸到 DROP
constexpr uint32_t DEFAULT_DROP_MS     = 800;    // 放气脉冲时长（与厂家参考代码一致）
constexpr uint32_t DEFAULT_WATCHDOG_MS = 15000;  // 0 = 关闭看门狗
constexpr uint32_t MIN_WATCHDOG_MS     = 6000;   // 安全下限：心跳 1500 ms 的 4 倍

constexpr uint32_t TEST_DEFAULT_MS     = 800;
constexpr uint32_t TEST_MAX_MS         = 10000;  // 单路点动上限，防止测试时长时间通电

constexpr uint8_t  SERIAL_LINE_BUF_LEN = 64;

}  // namespace sucker
