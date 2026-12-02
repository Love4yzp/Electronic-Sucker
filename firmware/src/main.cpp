#include <Arduino.h>

#include "config.h"
#include "controller.h"
#include "pca9685_driver.h"
#include "protocol.h"

namespace {

void serialWriteLine(const char* line, void*) {
  Serial.println(line);
}

sucker::Pca9685Driver g_driver(PCA9685_I2C_ADDR);
sucker::Controller    g_ctrl(g_driver);
sucker::Protocol      g_proto(g_ctrl, serialWriteLine, nullptr);

char    g_lineBuf[sucker::SERIAL_LINE_BUF_LEN];
uint8_t g_lineLen = 0;

}  // namespace

void setup() {
  // 安全第一：在初始化串口之前，先通过 I2C 把 PCA9685 全部通道拉关，
  // 绝不因等待 USB 串口而延迟关断气泵。
  g_ctrl.begin(millis());

  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
  // USB 断开时防止串口写缓冲长期阻塞 loop()，保证看门狗准时触发
  Serial.setTxTimeoutMs(10);
#endif

  g_proto.emitBoot(millis());
}

void loop() {
  // ① 串口收行（会刷新 lastCmdAt）
  while (Serial.available() > 0) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\r') continue;
    if (c == '\n') {
      g_lineBuf[g_lineLen] = '\0';
      if (g_lineLen > 0) {
        g_proto.handleLine(g_lineBuf, millis());
      }
      g_lineLen = 0;
    } else if (g_lineLen < sizeof(g_lineBuf) - 1) {
      g_lineBuf[g_lineLen++] = c;
    } else {
      g_lineLen = 0;
      g_proto.emitError("line too long");
    }
  }

  // ② 取当前时间 —— 必须在 ① 之后，避免 now 早于 handleLine() 刚写入的 lastCmdAt
  const uint32_t now = millis();

  // ③ 定时关断与看门狗兜底
  const sucker::TickResult res = g_ctrl.tick(now);
  if (res.watchdogTriggered) {
    g_proto.emitWatchdog(now);
  } else if (res.stateChanged) {
    g_proto.emitState(now, true);
  }

  // ④ 状态变化主动上报
  g_proto.emitState(now, false);
}
