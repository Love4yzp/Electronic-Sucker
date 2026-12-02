#pragma once

#include <stdint.h>

namespace sucker {

enum class OutMode : uint8_t {
  Servo = 0,
  Digital = 1,
};

// 底层 PWM/开关输出抽象，用于解耦核心状态机与 PCA9685 I2C 驱动，
// 同时让 native 宿主机单元测试能够直接 mock 硬件输出。
class OutputDriver {
public:
  virtual ~OutputDriver() = default;

  // 初始化硬件并确保全部物理通道处于安全关闭状态；返回是否检测到硬件
  virtual bool begin() = 0;

  // 切换输出模式（servo 舵机脉宽 / digital 满占空比开关）
  virtual void setMode(OutMode mode) = 0;

  // 写单个物理通道（PCA9685 CH0~CH15）
  virtual void writeChannel(uint8_t channel, bool on) = 0;

  // 强制将全部物理通道置为关闭（用于上电、急停、看门狗兜底）
  virtual void allOff() = 0;

  // 可选：状态指示灯（亮 = 气泵工作中）
  virtual void setStatusLed(bool on) { (void)on; }

  // 底层驱动是否就绪（例如 PCA9685 I2C 应答正常）
  virtual bool isReady() const { return true; }
};

}  // namespace sucker
