#pragma once

#include <Adafruit_PWMServoDriver.h>
#include <stdint.h>
#include "config.h"
#include "output_driver.h"

namespace sucker {

class Pca9685Driver : public OutputDriver {
public:
  explicit Pca9685Driver(uint8_t i2cAddr = PCA9685_I2C_ADDR);

  bool begin() override;
  void setMode(OutMode mode) override;
  void writeChannel(uint8_t channel, bool on) override;
  void allOff() override;
  void setStatusLed(bool on) override;
  bool isReady() const override { return ready_; }

private:
  uint8_t                 i2cAddr_;
  Adafruit_PWMServoDriver pwm_;
  OutMode                 mode_  = OutMode::Servo;
  bool                    ready_ = false;
};

}  // namespace sucker
