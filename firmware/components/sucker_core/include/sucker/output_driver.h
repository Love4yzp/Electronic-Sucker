#pragma once

#include <stdint.h>

namespace sucker {

enum class OutMode : uint8_t { Servo = 0, Digital = 1 };

class OutputDriver {
public:
  virtual ~OutputDriver() = default;
  virtual bool begin() = 0;
  virtual void setMode(OutMode mode) = 0;
  virtual void writeChannel(uint8_t channel, bool on) = 0;
  virtual void allOff() = 0;
  virtual void setStatusLed(bool on) { (void)on; }
  virtual bool isReady() const { return true; }
};

}  // namespace sucker
