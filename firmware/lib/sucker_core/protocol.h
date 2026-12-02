#pragma once

#include <stdint.h>
#include "controller.h"

namespace sucker {

using WriteLineFn = void (*)(const char* line, void* ctx);

// 串口文本行协议处理器（无 Arduino Serial 依赖，可在 native 宿主机直接测试）
class Protocol {
public:
  Protocol(Controller& ctrl, WriteLineFn writeLine, void* writeCtx = nullptr);

  void emitBoot(uint32_t now);
  void emitState(uint32_t now, bool force);
  void emitWatchdog(uint32_t now);
  void emitError(const char* why);

  // 原地解析并执行一行命令（不含 \r\n）
  void handleLine(char* line, uint32_t now);

private:
  void writeLine(const char* line);
  void emitAck(const char* what);

  Controller& ctrl_;
  WriteLineFn writeLine_;
  void*       writeCtx_;
};

}  // namespace sucker
