#pragma once

#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "sucker/config.h"

namespace sucker_app {

enum class CmdSource : uint8_t {
  Usb       = 0,
  Uart1     = 1,
  Http      = 2,
  WebSocket = 3,
};

// 所有通道向 Control Task 投递命令的统一消息体，保证 I2C / Controller 严格单线程访问。
// 对于 HTTP 同步请求，caller 传入 replySem / replyBuf / httpStatus 并阻塞等待真实执行结果。
struct CmdRequest {
  CmdSource         source                         = CmdSource::Usb;
  bool              isRest                         = false;
  char              restCmd[16]                    = "";
  char              payload[sucker::SERIAL_LINE_BUF_LEN] = "";
  int               wsFd                           = -1;
  char*             replyBuf                       = nullptr;
  size_t            replyCap                       = 0;
  int*              httpStatus                     = nullptr;
  SemaphoreHandle_t replySem                       = nullptr;
};

}  // namespace sucker_app
