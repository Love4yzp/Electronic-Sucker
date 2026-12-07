#include "pca9685_driver.h"

#include "esp_rom_sys.h"
#include "sucker/config.h"

namespace sucker {
namespace {

constexpr uint8_t REG_MODE1 = 0x00, REG_MODE2 = 0x01, REG_LED0_ON_L = 0x06;
constexpr uint8_t REG_ALLLED_ON_L = 0xFA, REG_ALLLED_ON_H = 0xFB, REG_ALLLED_OFF_H = 0xFD, REG_PRESCALE = 0xFE;
constexpr uint8_t MODE1_RESTART = 0x80, MODE1_EXTCLK = 0x40, MODE1_AI = 0x20, MODE1_SLEEP = 0x10;
constexpr uint8_t MODE2_OUTDRV  = 0x04;
constexpr int     I2C_TIMEOUT_MS = 50;

uint16_t usToServoTicks(uint32_t us) {
  const uint32_t ticks = (us * 4096UL + 10000UL) / 20000UL;
  return static_cast<uint16_t>(ticks > 4095UL ? 4095UL : ticks);
}

}  // namespace

Pca9685Driver::Pca9685Driver(int sdaGpio, int sclGpio, uint8_t i2cAddr, bool useExtClk,
                             uint32_t oscFreqHz, StatusLedFn ledFn, void* ledCtx)
    : sdaGpio_(sdaGpio), sclGpio_(sclGpio), i2cAddr_(i2cAddr), useExtClk_(useExtClk),
      oscFreqHz_(oscFreqHz), ledFn_(ledFn), ledCtx_(ledCtx) {}

Pca9685Driver::~Pca9685Driver() {
  if (dev_) i2c_master_bus_rm_device(dev_);
  if (bus_) i2c_del_master_bus(bus_);
}

bool Pca9685Driver::writeReg8(uint8_t reg, uint8_t val) {
  const uint8_t buf[2] = {reg, val};
  return dev_ && i2c_master_transmit(dev_, buf, sizeof(buf), I2C_TIMEOUT_MS) == ESP_OK;
}

bool Pca9685Driver::readReg8(uint8_t reg, uint8_t& val) {
  return dev_ && i2c_master_transmit_receive(dev_, &reg, 1, &val, 1, I2C_TIMEOUT_MS) == ESP_OK;
}

bool Pca9685Driver::writePwmRaw(uint8_t regBase, uint16_t onVal, uint16_t offVal) {
  const uint8_t buf[5] = {
      regBase,
      static_cast<uint8_t>(onVal & 0xFFU), static_cast<uint8_t>((onVal >> 8) & 0x1FU),
      static_cast<uint8_t>(offVal & 0xFFU), static_cast<uint8_t>((offVal >> 8) & 0x1FU),
  };
  return dev_ && i2c_master_transmit(dev_, buf, sizeof(buf), I2C_TIMEOUT_MS) == ESP_OK;
}

bool Pca9685Driver::begin() {
  ready_ = false;
  if (!bus_) {
    i2c_master_bus_config_t cfg = {};
    cfg.i2c_port                   = I2C_NUM_0;
    cfg.sda_io_num                 = static_cast<gpio_num_t>(sdaGpio_);
    cfg.scl_io_num                 = static_cast<gpio_num_t>(sclGpio_);
    cfg.clk_source                 = I2C_CLK_SRC_DEFAULT;
    cfg.glitch_ignore_cnt          = 7;
    cfg.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&cfg, &bus_) != ESP_OK) return false;
  }
  if (i2c_master_probe(bus_, i2cAddr_, I2C_TIMEOUT_MS) != ESP_OK) return false;

  if (!dev_) {
    i2c_device_config_t devCfg = {};
    devCfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    devCfg.device_address  = i2cAddr_;
    devCfg.scl_speed_hz    = 400000;
    if (i2c_master_bus_add_device(bus_, &devCfg, &dev_) != ESP_OK) return false;
  }

  // 安全防线 1：不依赖 MODE1.AI，单字节立即把全部 16 路置为硬件 FULL-OFF
  uint8_t oldMode = 0;
  if (!writeReg8(REG_ALLLED_ON_H, 0x00) || !writeReg8(REG_ALLLED_OFF_H, 0x10) ||
      !readReg8(REG_MODE1, oldMode)) return false;

  // 手册 §7.3.1：SLEEP -> 可选 EXTCLK -> PRE_SCALE -> WAKE+AI -> 1ms -> RESTART -> OUTDRV
  const uint8_t sleepMode = static_cast<uint8_t>((oldMode & ~MODE1_RESTART) | MODE1_SLEEP);
  const uint8_t clkMode   = useExtClk_ ? static_cast<uint8_t>(sleepMode | MODE1_EXTCLK) : sleepMode;
  const uint8_t wakeMode  = static_cast<uint8_t>((clkMode & ~MODE1_SLEEP) | MODE1_AI);

  if (!writeReg8(REG_MODE1, sleepMode) ||
      (useExtClk_ && !writeReg8(REG_MODE1, clkMode)) ||
      !writeReg8(REG_PRESCALE, calcPca9685Prescale(oscFreqHz_, PCA9685_PWM_FREQ_HZ)) ||
      !writeReg8(REG_MODE1, wakeMode)) return false;

  esp_rom_delay_us(1000);
  if (!writeReg8(REG_MODE1, static_cast<uint8_t>(wakeMode | MODE1_RESTART)) ||
      !writeReg8(REG_MODE2, MODE2_OUTDRV)) return false;

  ready_ = true;
  allOff();
  return true;
}

void Pca9685Driver::writeChannel(uint8_t channel, bool on) {
  if (!ready_ || channel >= PCA9685_NUM_CHANNELS) return;
  const uint8_t regBase = static_cast<uint8_t>(REG_LED0_ON_L + 4U * channel);
  if (mode_ == OutMode::Servo) writePwmRaw(regBase, 0, usToServoTicks(on ? SERVO_US_ON : SERVO_US_OFF));
  else writePwmRaw(regBase, on ? 4096 : 0, on ? 0 : 4096);
}

void Pca9685Driver::allOff() {
  if (ready_) writePwmRaw(REG_ALLLED_ON_L, 0, 4096);
}

}  // namespace sucker
