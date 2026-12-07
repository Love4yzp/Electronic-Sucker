#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace sucker {

constexpr char FW_VERSION[] = "sucker-3.1.1";

#ifndef BOARD_NAME
#define BOARD_NAME "XIAO-ESP32"
#endif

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

constexpr uint8_t calcPca9685Prescale(uint32_t oscHz, float freqHz) {
  if (freqHz <= 0.0f) return 255;
  const float raw = (static_cast<float>(oscHz) / (freqHz * 4096.0f)) - 0.5f;
  return raw < 3.0f ? 3 : (raw > 255.0f ? 255 : static_cast<uint8_t>(raw));
}

#ifndef SERVO_US_OFF
#define SERVO_US_OFF 544
#endif
#ifndef SERVO_US_ON
#define SERVO_US_ON 2400
#endif

constexpr uint8_t MAX_ZONES = 8;
constexpr uint8_t N_ZONES   = 2;
static_assert(N_ZONES >= 1 && N_ZONES <= MAX_ZONES, "N_ZONES must be in [1, 8]");

constexpr uint8_t CH_PUMP[N_ZONES]  = {0, 1};
constexpr uint8_t CH_VALVE[N_ZONES] = {2, 3};
constexpr uint8_t ZONE_MASK_ALL     = static_cast<uint8_t>((1U << N_ZONES) - 1U);

constexpr uint32_t DEFAULT_PICK_MS     = 0;
constexpr uint32_t DEFAULT_DROP_MS     = 800;
constexpr uint32_t DEFAULT_WATCHDOG_MS = 15000;
constexpr uint32_t MIN_WATCHDOG_MS     = 6000;
constexpr uint32_t TEST_DEFAULT_MS     = 800;
constexpr uint32_t TEST_MAX_MS         = 10000;
constexpr uint16_t SERIAL_LINE_BUF_LEN = 256;

inline void copyStr(char* dst, size_t cap, const char* src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  strncpy(dst, src, cap - 1);
  dst[cap - 1] = '\0';
}

}  // namespace sucker
