#pragma once

#include <stddef.h>
#include <stdint.h>

#include "sucker/controller.h"

namespace sucker {

using WriteLineFn = void (*)(const char* line, void* ctx);

enum class AccessRole : uint8_t { Full = 0, ViewOnly = 1, HttpBusy = 2 };

struct NetStatus {
  char    mode[12]  = "offline";
  char    ssid[33]  = "";
  char    ip[16]    = "";
  int8_t  rssi      = 0;
  bool    hasRssi   = false;
  char    mdns[48]  = "";
  bool    wsControl = false;
  uint8_t wsViews   = 0;
  uint8_t wsClients = 0;
};

enum class WifiAction : uint8_t { Set = 0, Reset = 1 };

struct WifiCommand {
  WifiAction action       = WifiAction::Set;
  char       ssid[33]     = "";
  char       password[65] = "";
  char       hostname[33] = "";
  bool       hasPassword  = false;
  bool       hasHostname  = false;
};

using WifiCommandFn = bool (*)(const WifiCommand& cmd, char* errBuf, size_t errBufSize, void* ctx);

class Protocol {
public:
  Protocol(Controller& ctrl, WriteLineFn broadcastFn, void* broadcastCtx = nullptr,
           WifiCommandFn wifiFn = nullptr, void* wifiCtx = nullptr);

  void   setDeviceId(const char* deviceId) { copyStr(deviceId_, sizeof(deviceId_), deviceId); }
  void   setBoardName(const char* boardName) { copyStr(boardName_, sizeof(boardName_), boardName); }
  void   setNetStatus(const NetStatus& net) { net_ = net; }
  void   emitBoot(uint32_t now);
  void   emitState(uint32_t now, bool force);
  void   emitWatchdog(uint32_t now);
  void   emitWifiReset(uint32_t now);
  size_t formatStateJson(char* out, size_t outSize, uint32_t now) const;

  void handleLine(const char* line, uint32_t now, WriteLineFn replyFn = nullptr,
                  void* replyCtx = nullptr, AccessRole role = AccessRole::Full);
  int  handleRest(const char* cmdName, const char* jsonBody, uint32_t now, WriteLineFn replyFn,
                  void* replyCtx, AccessRole role = AccessRole::Full);
  void emitErrorTo(WriteLineFn replyFn, void* replyCtx, const char* code,
                   const char* detail = nullptr);

private:
  void sendBroadcast(const char* line) { if (broadcastFn_) broadcastFn_(line, broadcastCtx_); }
  void sendReply(WriteLineFn replyFn, void* replyCtx, const char* line) {
    if (replyFn) replyFn(line, replyCtx);
    else sendBroadcast(line);
  }
  int  executeObj(const void* flatObjPtr, const char* cmd, uint32_t now,
                  WriteLineFn replyFn, void* replyCtx, AccessRole role, bool textMode);
  int  handleJsonObject(const char* json, const char* forcedCmd, uint32_t now,
                        WriteLineFn replyFn, void* replyCtx, AccessRole role);
  void handleTextLine(const char* line, uint32_t now, WriteLineFn replyFn,
                      void* replyCtx, AccessRole role);

  Controller&   ctrl_;
  WriteLineFn   broadcastFn_;
  void*         broadcastCtx_;
  WifiCommandFn wifiFn_;
  void*         wifiCtx_;
  char          deviceId_[32]  = "sucker-0000";
  char          boardName_[32] = BOARD_NAME;
  NetStatus     net_;
};

}  // namespace sucker
