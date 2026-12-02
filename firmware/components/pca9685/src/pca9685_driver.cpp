#include "pca9685_driver.h"

#include "esp_rom_sys.h"
#include "sucker/config.h"

namespace sucker {
namespace {

constexpr uint8_t REG_MODE1        = 0x00;
constexpr uint8_t REG_MODE2        = 0x01;
constexpr uint8_t REG_LED0_ON_L    = 0x06;
constexpr uint8_t REG_ALLLED_ON_L  = 0xFA;
constexpr uint8_t REG_ALLLED_ON_H  = 0xFB;
constexpr uint8_t REG_ALLLED_OFF_H = 0xFD;
constexpr uint8_t REG_PRESCALE     = 0xFE;

constexpr uint8_t MODE1_RESTART = 0x80;
constexpr uint8_t MODE1_EXTCLK  = 0x40;
constexpr uint8_t MODE1_AI      = 0x20;
constexpr uint8_t MODE1_SLEEP   = 0x10;
constexpr uint8_t MODE2_OUTDRV  = 0x04;

constexpr int I2C_XFER_TIMEOUT_MS = 50;

uint16_t usToServoTicks(uint32_t us) {
  // 50 Hz = 20000 us 周期，4096 计数（四舍五入）
  uint32_t ticks = (us * 4096UL + 10000UL) / 20000UL;
  if (ticks > 4095UL) ticks = 4095UL;
  return static_cast<uint16_t>(ticks);
}

}  // namespace

Pca9685Driver::Pca9685Driver(int         sdaGpio,
                             int         sclGpio,
                             uint8_t     i2cAddr,
                             bool        useExtClk,
                             uint32_t    oscFreqHz,
                             StatusLedFn ledFn,
                             void*       ledCtx)
    : sdaGpio_(sdaGpio),
      sclGpio_(sclGpio),
      i2cAddr_(i2cAddr),
      useExtClk_(useExtClk),
      oscFreqHz_(oscFreqHz),
      ledFn_(ledFn),
      ledCtx_(ledCtx) {}

Pca9685Driver::~Pca9685Driver() {
  if (dev_ != nullptr) {
    i2c_master_bus_rm_device(dev_);
    dev_ = nullptr;
  }
  if (bus_ != nullptr) {
    i2c_del_master_bus(bus_);
    bus_ = nullptr;
  }
}

bool Pca9685Driver::writeReg8(uint8_t reg, uint8_t val) {
  if (dev_ == nullptr) return false;
  const uint8_t buf[2] = {reg, val};
  return i2c_master_transmit(dev_, buf, sizeof(buf), I2C_XFER_TIMEOUT_MS) == ESP_OK;
}

bool Pca9685Driver::readReg8(uint8_t reg, uint8_t& val) {
  if (dev_ == nullptr) return false;
  return i2c_master_transmit_receive(dev_, &reg, 1, &val, 1, I2C_XFER_TIMEOUT_MS) == ESP_OK;
}

bool Pca9685Driver::writePwmRaw(uint8_t regBase, uint16_t onVal, uint16_t offVal) {
  if (dev_ == nullptr) return false;
  const uint8_t buf[5] = {
      regBase,
      static_cast<uint8_t>(onVal & 0xFFU),
      static_cast<uint8_t>((onVal >> 8) & 0x1FU),
      static_cast<uint8_t>(offVal & 0xFFU),
      static_cast<uint8_t>((offVal >> 8) & 0x1FU),
  };
  return i2c_master_transmit(dev_, buf, sizeof(buf), I2C_XFER_TIMEOUT_MS) == ESP_OK;
}

bool Pca9685Driver::begin() {
  if (bus_ == nullptr) {
    i2c_master_bus_config_t busCfg = {};
    busCfg.i2c_port                   = I2C_NUM_0;
    busCfg.sda_io_num                 = static_cast<gpio_num_t>(sdaGpio_);
    busCfg.scl_io_num                 = static_cast<gpio_num_t>(sclGpio_);
    busCfg.clk_source                 = I2C_CLK_SRC_DEFAULT;
    busCfg.glitch_ignore_cnt          = 7;
    busCfg.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&busCfg, &bus_) != ESP_OK) {
      ready_ = false;
      return false;
    }
  }

  if (i2c_master_probe(bus_, i2cAddr_, I2C_XFER_TIMEOUT_MS) != ESP_OK) {
    ready_ = false;
    return false;
  }

  if (dev_ == nullptr) {
    i2c_device_config_t devCfg = {};
    devCfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    devCfg.device_address  = i2cAddr_;
    devCfg.scl_speed_hz    = 400000;
    if (i2c_master_bus_add_device(bus_, &devCfg, &dev_) != ESP_OK) {
      ready_ = false;
      return false;
    }
  }

  // 安全防线 1：在唤醒或改频前，不依赖 MODE1.AI，单字节立即把全部 16 路置为硬件 FULL-OFF，
  // 消除 MCU 复位后 PCA9685 保持旧寄存器输出的残留脉冲窗口。
  if (!writeReg8(REG_ALLLED_ON_H, 0x00) || !writeReg8(REG_ALLLED_OFF_H, 0x10)) {
    ready_ = false;
    return false;
  }

  uint8_t oldMode = 0;
  if (!readReg8(REG_MODE1, oldMode)) {
    ready_ = false;
    return false;
  }

  // 按 PCA9685 手册 §7.3.1：先 SLEEP -> 可选置 EXTCLK -> 写 PRE_SCALE -> 清 SLEEP 置 AI -> RESTART
  const uint8_t sleepMode = static_cast<uint8_t>((oldMode & ~MODE1_RESTART) | MODE1_SLEEP);
  if (!writeReg8(REG_MODE1, sleepMode)) {
    ready_ = false;
    return false;
  }

  uint8_t clkMode = sleepMode;
  if (useExtClk_) {
    clkMode = static_cast<uint8_t>(sleepMode | MODE1_EXTCLK);
    if (!writeReg8(REG_MODE1, clkMode)) {
      ready_ = false;
      return false;
    }
  }

  const uint8_t prescale = calcPca9685Prescale(oscFreqHz_, PCA9685_PWM_FREQ_HZ);
  if (!writeReg8(REG_PRESCALE, prescale)) {
    ready_ = false;
    return false;
  }

  const uint8_t wakeMode = static_cast<uint8_t>((clkMode & ~MODE1_SLEEP) | MODE1_AI);
  if (!writeReg8(REG_MODE1, wakeMode)) {
    ready_ = false;
    return false;
  }
  esp_rom_delay_us(1000);  // 等待时钟稳定（手册要求 >= 500 us）

  if (!writeReg8(REG_MODE1, static_cast<uint8_t>(wakeMode | MODE1_RESTART))) {
    ready_ = false;
    return false;
  }
  if (!writeReg8(REG_MODE2, MODE2_OUTDRV)) {
    ready_ = false;
    return false;
  }

  ready_ = true;
  allOff();
  return true;
}

void Pca9685Driver::setMode(OutMode mode) {
  mode_ = mode;
}

void Pca9685Driver::writeChannel(uint8_t channel, bool on) {
  if (!ready_ || channel >= PCA9685_NUM_CHANNELS) return;
  const uint8_t regBase = static_cast<uint8_t>(REG_LED0_ON_L + 4U * channel);

  if (mode_ == OutMode::Servo) {
    const uint16_t offTicks = usToServoTicks(on ? SERVO_US_ON : SERVO_US_OFF);
    writePwmRaw(regBase, 0, offTicks);
  } else {
    if (on) {
      writePwmRaw(regBase, 4096, 0);  // 硬件 FULL-ON
    } else {
      writePwmRaw(regBase, 0, 4096);  // 硬件 FULL-OFF
    }
  }
}

void Pca9685Driver::allOff() {
  if (!ready_) return;
  // AI 位已开启，单次事务将全部 16 路置为硬件 FULL-OFF
  writePwmRaw(REG_ALLLED_ON_L, 0, 4096);
}

void Pca9685Driver::setStatusLed(bool on) {
  if (ledFn_) {
    ledFn_(on, ledCtx_);
  }
}

}  // namespace sucker
