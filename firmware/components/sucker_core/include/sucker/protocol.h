#pragma once

#include <stddef.h>
#include <stdint.h>

#include "sucker/controller.h"

namespace sucker {

using WriteLineFn = void (*)(const char* line, void* ctx);

// 通道访问权限角色（用于 WS control/view 隔离与 HTTP 写互斥，不涉及认证）
enum class AccessRole : uint8_t {
  Full     = 0,  // USB / UART1 / WS control / 无 WS control 在线时的 HTTP
  ViewOnly = 1,  // WS view：仅允许 status 与 stop（急停），拒绝一切写操作与 ping
  HttpBusy = 2,  // WS control 在线时的 HTTP：仅允许 status 与 stop（急停），写操作返回 409
};

// 只读网络状态快照（由外层 NetManager 定期同步给 Protocol 用于序列化 state JSON）
struct NetStatus {
  char    mode[12]  = "offline";  // "sta" | "ap" | "apsta" | "offline"
  char    ssid[33]  = "";
  char    ip[16]    = "";
  int8_t  rssi      = 0;
  bool    hasRssi   = false;
  char    mdns[48]  = "";
  bool    wsControl = false;
  uint8_t wsViews   = 0;
  uint8_t wsClients = 0;
};

enum class WifiAction : uint8_t {
  Set   = 0,
  Reset = 1,
};

struct WifiCommand {
  WifiAction action       = WifiAction::Set;
  char       ssid[33]     = "";
  char       password[65] = "";
  char       hostname[33] = "";
  bool       hasPassword  = false;
  bool       hasHostname  = false;
};

// Wi-Fi 动作回调（返回 true 表示已接受异步执行；失败时可将错误说明写入 errBuf）
using WifiCommandFn = bool (*)(const WifiCommand& cmd, char* errBuf, size_t errBufSize, void* ctx);

// 四端同构协议处理器（USB / UART1 / WebSocket / HTTP REST）
// - 零 ESP-IDF / Arduino 依赖，零堆分配
// - 命令回包通过每次调用传入的 replyFn 单播给发起通道
// - 状态变更与看门狗事件通过 broadcastFn 全局广播
class Protocol {
public:
  Protocol(Controller&   ctrl,
           WriteLineFn   broadcastFn,
           void*         broadcastCtx = nullptr,
           WifiCommandFn wifiFn       = nullptr,
           void*         wifiCtx      = nullptr);

  void setDeviceId(const char* deviceId);
  void setBoardName(const char* boardName);
  void setNetStatus(const NetStatus& net);

  // 广播系统生命周期与状态事件
  void emitBoot(uint32_t now);
  void emitState(uint32_t now, bool force);
  void emitWatchdog(uint32_t now);
  void emitWifiReset(uint32_t now);

  // 将当前完整 state JSON 写入缓冲区（供 HTTP GET /api/v1/status 直接复用）
  size_t formatStateJson(char* out, size_t outSize, uint32_t now) const;

  // 处理来自串口 / WebSocket 的单行命令（支持 JSON 与旧纯文本简写）
  // 回包单播给 replyFn（若为空则退化到 broadcastFn）；绝不因只读查询或畸形输入喂看门狗
  void handleLine(const char* line,
                  uint32_t    now,
                  WriteLineFn replyFn  = nullptr,
                  void*       replyCtx = nullptr,
                  AccessRole  role     = AccessRole::Full);

  // 处理来自 HTTP REST 的接口调用：cmdName 如 "pick"/"drop"/"stop"/"test"/"status"/"ping"/"config"/"wifi"
  // jsonBody 可为空或 "{}"；返回 HTTP 建议状态码（200 / 400 / 403 / 404 / 409 / 503）
  int handleRest(const char* cmdName,
                 const char* jsonBody,
                 uint32_t    now,
                 WriteLineFn replyFn,
                 void*       replyCtx,
                 AccessRole  role = AccessRole::Full);

  void emitErrorTo(WriteLineFn replyFn, void* replyCtx, const char* code, const char* detail = nullptr);

private:
  void sendBroadcast(const char* line);
  void sendReply(WriteLineFn replyFn, void* replyCtx, const char* line);

  int handleJsonObject(const char* json,
                       const char* forcedCmd,
                       uint32_t    now,
                       WriteLineFn replyFn,
                       void*       replyCtx,
                       AccessRole  role);
  void handleTextLine(const char* line,
                      uint32_t    now,
                      WriteLineFn replyFn,
                      void*       replyCtx,
                      AccessRole  role);

  Controller&   ctrl_;
  WriteLineFn   broadcastFn_;
  void*         broadcastCtx_;
  WifiCommandFn wifiFn_;
  void*         wifiCtx_;

  char      deviceId_[32]  = "sucker-0000";
  char      boardName_[32] = BOARD_NAME;
  NetStatus net_;
};

}  // namespace sucker
