#include <string.h>

#include "board.h"
#include "command_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "http_server.h"
#include "net_manager.h"
#include "nvs_store.h"
#include "pca9685_driver.h"
#include "sdkconfig.h"
#include "serial_io.h"
#include "sucker/controller.h"
#include "sucker/protocol.h"

namespace {

using namespace sucker_app;

void statusLedBridge(bool on, void*) {
  board_set_status_led(on);
}

void broadcastAll(const char* line, void*) {
  serial_io_broadcast_line(line);
  http_server_ws_broadcast(line);
}

bool wifiCommandBridge(const sucker::WifiCommand& cmd, char* errBuf, size_t errCap, void*) {
  return net_manager_apply_command(cmd, errBuf, errCap);
}

struct ReplyTarget {
  CmdSource source   = CmdSource::Usb;
  int       wsFd     = -1;
  char*     httpBuf  = nullptr;
  size_t    httpCap  = 0;
};

void unicastReply(const char* line, void* ctx) {
  auto* t = static_cast<ReplyTarget*>(ctx);
  if (!t || !line) return;

  switch (t->source) {
    case CmdSource::Usb:
    case CmdSource::Uart1:
      serial_io_write_line(t->source, line);
      break;
    case CmdSource::WebSocket:
      http_server_ws_send_one(t->wsFd, line);
      break;
    case CmdSource::Http:
      if (t->httpBuf && t->httpCap > 0) {
        strncpy(t->httpBuf, line, t->httpCap - 1);
        t->httpBuf[t->httpCap - 1] = '\0';
      }
      break;
  }
}

NvsStore              g_nvs;
sucker::Pca9685Driver g_driver(CONFIG_SUCKER_I2C_SDA_GPIO,
                               CONFIG_SUCKER_I2C_SCL_GPIO,
                               CONFIG_SUCKER_PCA9685_ADDR,
                               CONFIG_SUCKER_PCA9685_USE_EXTCLK,
                               CONFIG_SUCKER_PCA9685_OSC_HZ,
                               statusLedBridge,
                               nullptr);
sucker::Controller    g_ctrl(g_driver, &g_nvs);
sucker::Protocol      g_proto(g_ctrl, broadcastAll, nullptr, wifiCommandBridge, nullptr);
QueueHandle_t         g_cmdQueue = nullptr;

void executeRequest(const CmdRequest& req) {
  ReplyTarget target;
  target.source = req.source;
  target.wsFd   = req.wsFd;
  if (req.httpCtx != nullptr) {
    target.httpBuf = req.httpCtx->replyBuf;
    target.httpCap = sizeof(req.httpCtx->replyBuf);
  }

  // 在消费每条命令前刷新网络状态快照，保证 status 返回最新 IP/RSSI/WS 计数
  sucker::NetStatus net;
  net_manager_get_status(net, http_server_ws_client_count());
  g_proto.setNetStatus(net);

  const uint32_t cmdNow = board_now_ms();
  if (req.isRest) {
    const int code = g_proto.handleRest(req.restCmd, req.payload, cmdNow, unicastReply, &target);
    if (req.httpCtx != nullptr) {
      req.httpCtx->httpStatus = code;
      if (req.httpCtx->sem != nullptr) {
        xSemaphoreGive(req.httpCtx->sem);
      }
      http_reply_ctx_release(req.httpCtx);
    }
  } else {
    g_proto.handleLine(req.payload, cmdNow, unicastReply, &target);
  }
}

void controlTask(void*) {
  CmdRequest req;
  uint32_t   lastNetPollAt = 0;

  for (;;) {
    // ① 阻塞等待命令（10 ms 周期保底 tick），收到后一次性排空队列
    if (xQueueReceive(g_cmdQueue, &req, pdMS_TO_TICKS(10)) == pdTRUE) {
      executeRequest(req);
      while (xQueueReceive(g_cmdQueue, &req, 0) == pdTRUE) {
        executeRequest(req);
      }
    }

    // ② 取当前时间 —— 必须在 ① 消费完命令之后，避免 now 早于刚写入的 lastCmdAt！
    const uint32_t now = board_now_ms();

    // ③ 定时关断与看门狗兜底（int32_t 有符号差值比较）
    const sucker::TickResult res = g_ctrl.tick(now);
    if (res.watchdogTriggered) {
      g_proto.emitWatchdog(now);
    } else if (res.stateChanged) {
      g_proto.emitState(now, true);
    }

    // ④ 板载 BOOT 键长按 3 秒重置 Wi-Fi（安全第一：先急停全部泵阀）
    if (board_poll_boot_reset(now)) {
      g_ctrl.stop(now);
      net_manager_reset_wifi();
      sucker::NetStatus net;
      net_manager_get_status(net, http_server_ws_client_count());
      g_proto.setNetStatus(net);
      g_proto.emitWifiReset(now);
    }

    // ⑤ 每 200 ms 轮询一次网络状态机（超时回落 APSTA / 空闲重连 / 收敛回 STA）
    if (static_cast<int32_t>(now - lastNetPollAt) >= 200) {
      lastNetPollAt = now;
      if (net_manager_poll(now, g_ctrl.anyOutputActive())) {
        sucker::NetStatus net;
        net_manager_get_status(net, http_server_ws_client_count());
        g_proto.setNetStatus(net);
        g_proto.emitState(now, true);
      }
    }

    // ⑥ 状态脏标记兜底广播
    g_proto.emitState(now, false);
  }
}

}  // namespace

extern "C" void app_main(void) {
  // 1. 板级硬件初始化（LED / BOOT 键 / C6 RF 天线开关）
  board_init();

  // 2. NVS 初始化（必须在 Controller::begin 读取配置前就绪）
  g_nvs.init();

  // 3. 安全第一防线：在启动串口与网络之前，先通过 I2C 将 PCA9685 16 路全部硬件清零！
  g_ctrl.begin(board_now_ms());

  char devId[32];
  board_get_device_id(devId, sizeof(devId));
  g_proto.setDeviceId(devId);
  g_proto.setBoardName(CONFIG_SUCKER_BOARD_NAME);

  // 4. 创建跨任务命令队列与串口收发任务（USB Serial/JTAG + UART1）
  g_cmdQueue = xQueueCreate(16, sizeof(CmdRequest));
  serial_io_init(g_cmdQueue);

  // 5. 非阻塞初始化 Wi-Fi 状态机与原生 HTTP/WS 服务器
  net_manager_init(&g_nvs);
  http_server_start(g_cmdQueue);

  sucker::NetStatus net;
  net_manager_get_status(net, http_server_ws_client_count());
  g_proto.setNetStatus(net);
  g_proto.emitBoot(board_now_ms());

  // 6. 启动高优先级 Control Task（唯一独占 I2C 总线与 Controller 状态机）
  xTaskCreate(controlTask, "sucker_ctrl", 6144, nullptr, 10, nullptr);
}
