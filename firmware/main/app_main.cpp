#include "app.h"
#include "freertos/task.h"
#include "pca9685_driver.h"
#include "sdkconfig.h"

namespace {

using namespace sucker_app;

struct ReplyTarget {
  CmdSource source  = CmdSource::Usb;
  int       wsFd    = -1;
  char*     httpBuf = nullptr;
  size_t    httpCap = 0;
};

void unicastReply(const char* line, void* ctx) {
  auto* t = static_cast<ReplyTarget*>(ctx);
  if (!t || !line) return;
  if (t->source == CmdSource::WebSocket) http_server_ws_send_one(t->wsFd, line);
  else if (t->source == CmdSource::Http) sucker::copyStr(t->httpBuf, t->httpCap, line);
  else serial_io_write_line(t->source, line);
}

NvsStore              g_nvs;
sucker::Pca9685Driver g_driver(CONFIG_SUCKER_I2C_SDA_GPIO, CONFIG_SUCKER_I2C_SCL_GPIO,
                               CONFIG_SUCKER_PCA9685_ADDR, CONFIG_SUCKER_PCA9685_USE_EXTCLK,
                               CONFIG_SUCKER_PCA9685_OSC_HZ,
                               [](bool on, void*) { board_set_status_led(on); });
sucker::Controller    g_ctrl(g_driver, &g_nvs);
sucker::Protocol      g_proto(
    g_ctrl,
    [](const char* line, void*) { serial_io_broadcast_line(line); http_server_ws_broadcast(line); },
    nullptr,
    [](const sucker::WifiCommand& cmd, char* err, size_t cap, void*) {
      return net_manager_apply_command(cmd, err, cap);
    });
QueueHandle_t         g_cmdQueue = nullptr;

void syncNetStatus() {
  sucker::NetStatus net;
  net_manager_get_status(net, http_server_has_ws_control(), http_server_ws_view_count());
  g_proto.setNetStatus(net);
}

void executeRequest(const CmdRequest& req) {
  ReplyTarget target{req.source, req.wsFd, req.httpCtx ? req.httpCtx->replyBuf : nullptr,
                     req.httpCtx ? sizeof(req.httpCtx->replyBuf) : 0};
  syncNetStatus();
  const uint32_t now = board_now_ms();
  if (req.isRest) {
    const int code = g_proto.handleRest(req.restCmd, req.payload, now, unicastReply, &target, req.role);
    if (req.httpCtx) {
      req.httpCtx->httpStatus = code;
      if (req.httpCtx->sem) xSemaphoreGive(req.httpCtx->sem);
      http_reply_ctx_release(req.httpCtx);
    }
  } else {
    g_proto.handleLine(req.payload, now, unicastReply, &target, req.role);
  }
}

void controlTask(void*) {
  CmdRequest req;
  uint32_t   lastNetPollAt = 0;

  for (;;) {
    // ① 阻塞等待并一次性排空命令队列
    if (xQueueReceive(g_cmdQueue, &req, pdMS_TO_TICKS(10)) == pdTRUE) {
      executeRequest(req);
      while (xQueueReceive(g_cmdQueue, &req, 0) == pdTRUE) executeRequest(req);
    }

    // ② 必须在排空队列后采样 now，防止看门狗无符号下溢误触发
    const uint32_t now = board_now_ms();
    const auto res     = g_ctrl.tick(now);
    if (res.watchdogTriggered) g_proto.emitWatchdog(now);
    else if (res.stateChanged) g_proto.emitState(now, true);

    if (board_poll_boot_reset(now)) {
      g_ctrl.stop(now);
      net_manager_reset_wifi();
      syncNetStatus();
      g_proto.emitWifiReset(now);
    }

    if (static_cast<int32_t>(now - lastNetPollAt) >= 200) {
      lastNetPollAt = now;
      if (net_manager_poll(now, g_ctrl.anyOutputActive()) || http_server_consume_ws_dirty()) {
        syncNetStatus();
        g_proto.emitState(now, true);
      }
    }
    g_proto.emitState(now, false);
  }
}

}  // namespace

extern "C" void app_main(void) {
  board_init();
  g_nvs.init();
  g_ctrl.begin(board_now_ms());  // 安全第一防线：启动串口与网络前硬件全关 PCA9685 16 路

  char devId[32];
  board_get_device_id(devId, sizeof(devId));
  g_proto.setDeviceId(devId);
  g_proto.setBoardName(CONFIG_SUCKER_BOARD_NAME);

  g_cmdQueue = xQueueCreate(16, sizeof(CmdRequest));
  serial_io_init(g_cmdQueue);
  net_manager_init(&g_nvs);
  http_server_start(g_cmdQueue);

  syncNetStatus();
  g_proto.emitBoot(board_now_ms());
  xTaskCreate(controlTask, "sucker_ctrl", 6144, nullptr, 10, nullptr);
}
