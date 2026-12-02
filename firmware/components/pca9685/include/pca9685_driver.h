#pragma once

#include <stdint.h>

#include "driver/i2c_master.h"
#include "sucker/output_driver.h"

namespace sucker {

using StatusLedFn = void (*)(bool on, void* ctx);

// 纯 ESP-IDF (driver/i2c_master) Grove PCA9685 16 通道 PWM 驱动
class Pca9685Driver final : public OutputDriver {
public:
  Pca9685Driver(int         sdaGpio,
                int         sclGpio,
                uint8_t     i2cAddr,
                bool        useExtClk,
                uint32_t    oscFreqHz,
                StatusLedFn ledFn  = nullptr,
                void*       ledCtx = nullptr);
  ~Pca9685Driver() override;

  bool begin() override;
  void setMode(OutMode mode) override;
  void writeChannel(uint8_t channel, bool on) override;
  void allOff() override;
  void setStatusLed(bool on) override;
  bool isReady() const override { return ready_; }

private:
  bool writeReg8(uint8_t reg, uint8_t val);
  bool readReg8(uint8_t reg, uint8_t& val);
  bool writePwmRaw(uint8_t regBase, uint16_t onVal, uint16_t offVal);

  int         sdaGpio_;
  int         sclGpio_;
  uint8_t     i2cAddr_;
  bool        useExtClk_;
  uint32_t    oscFreqHz_;
  StatusLedFn ledFn_;
  void*       ledCtx_;

  i2c_master_bus_handle_t bus_   = nullptr;
  i2c_master_dev_handle_t dev_   = nullptr;
  OutMode                 mode_  = OutMode::Servo;
  bool                    ready_ = false;
};

}  // namespace sucker
