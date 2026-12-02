#include "pca9685_driver.h"

#include <Arduino.h>
#include <Wire.h>

namespace sucker {

Pca9685Driver::Pca9685Driver(uint8_t i2cAddr)
    : i2cAddr_(i2cAddr), pwm_(i2cAddr, Wire) {}

bool Pca9685Driver::begin() {
#ifdef LED_BUILTIN
  pinMode(LED_BUILTIN, OUTPUT);
  setStatusLed(false);
#endif

#if defined(I2C_SDA_PIN) && defined(I2C_SCL_PIN)
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
#else
  Wire.begin();
#endif
  Wire.setClock(400000);

  // PCA9685 是外部独立芯片，MCU 复位时不会自动清零其寄存器。
  // 在唤醒或改频前先通过单字节寄存器写（不依赖 MODE1.AI 位）将全部 16 路置为硬件 FULL-OFF，
  // 同时探测设备是否在线，消除上电到 allOff() 之间的残留脉冲窗口。
  Wire.beginTransmission(i2cAddr_);
  Wire.write(PCA9685_ALLLED_ON_H);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) {
    ready_ = false;
    return false;
  }
  Wire.beginTransmission(i2cAddr_);
  Wire.write(PCA9685_ALLLED_OFF_H);
  Wire.write(0x10);  // bit 4 = FULL-OFF
  if (Wire.endTransmission() != 0) {
    ready_ = false;
    return false;
  }

#if PCA9685_USE_EXTCLK
  // Grove - 16-Channel PWM Driver 板载 25.000 MHz 外部有源晶振（接 EXTCLK）：
  // 传非零 prescale 会直接调用 setExtClk() 切换到外部晶振并设为 50 Hz（跳过默认 1 kHz）。
  constexpr uint8_t prescale = calcPca9685Prescale(PCA9685_OSC_FREQ_HZ, PCA9685_PWM_FREQ_HZ);
  ready_ = pwm_.begin(prescale);
  if (!ready_) {
    return false;
  }
  pwm_.setOscillatorFrequency(PCA9685_OSC_FREQ_HZ);
#else
  ready_ = pwm_.begin();
  if (!ready_) {
    return false;
  }
  pwm_.setOscillatorFrequency(PCA9685_OSC_FREQ_HZ);
  pwm_.setPWMFreq(PCA9685_PWM_FREQ_HZ);
#endif
  allOff();
  return true;
}

void Pca9685Driver::setMode(OutMode mode) {
  mode_ = mode;
}

void Pca9685Driver::writeChannel(uint8_t channel, bool on) {
  if (!ready_ || channel >= PCA9685_NUM_CHANNELS) {
    return;
  }
  if (mode_ == OutMode::Servo) {
    pwm_.writeMicroseconds(channel, on ? SERVO_US_ON : SERVO_US_OFF);
  } else {
    // PCA9685 硬件 FULL-ON (4096, 0) / FULL-OFF (0, 4096)
    if (on) {
      pwm_.setPWM(channel, 4096, 0);
    } else {
      pwm_.setPWM(channel, 0, 4096);
    }
  }
}

void Pca9685Driver::allOff() {
  if (!ready_) {
    return;
  }
  for (uint8_t ch = 0; ch < PCA9685_NUM_CHANNELS; ++ch) {
    pwm_.setPWM(ch, 0, 4096);
  }
}

void Pca9685Driver::setStatusLed(bool on) {
#ifdef LED_BUILTIN
  // XIAO ESP32S3 / C6 板载用户 LED 为低电平点亮
  digitalWrite(LED_BUILTIN, on ? LOW : HIGH);
#else
  (void)on;
#endif
}

}  // namespace sucker
