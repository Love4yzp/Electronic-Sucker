#pragma once

#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "sucker/config.h"
#include "sucker/protocol.h"

namespace sucker_app {

enum class CmdSource : uint8_t {
  Usb       = 0,
  Uart1     = 1,
  Http      = 2,
  WebSocket = 3,
};

constexpr size_t HTTP_REPLY_CAP = 640;

// 引用计数的 HTTP 同步回包上下文：避免 httpd 超时返回后 Control Task 踩踏已销毁的调用方栈帧
struct HttpReplyCtx {
  StaticSemaphore_t semMem{};
  SemaphoreHandle_t sem                      = nullptr;
  int               httpStatus               = 500;
  char              replyBuf[HTTP_REPLY_CAP] = "";
  uint8_t           refCount                 = 2;
};

HttpReplyCtx* http_reply_ctx_create();
void          http_reply_ctx_release(HttpReplyCtx* ctx);

// 所有通道向 Control Task 投递命令的统一消息体，保证 I2C / Controller 严格单线程访问。
// 对于 HTTP 同步请求，caller 传入引用计数 httpCtx 并阻塞等待真实执行结果。
struct CmdRequest {
  CmdSource          source                             = CmdSource::Usb;
  sucker::AccessRole role                               = sucker::AccessRole::Full;
  bool               isRest                             = false;
  char               restCmd[16]                        = "";
  char               payload[sucker::SERIAL_LINE_BUF_LEN] = "";
  int                wsFd                               = -1;
  HttpReplyCtx*      httpCtx                            = nullptr;
};

}  // namespace sucker_app
