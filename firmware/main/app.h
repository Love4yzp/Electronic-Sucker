#pragma once

#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "sucker/config.h"
#include "sucker/config_store.h"
#include "sucker/protocol.h"

namespace sucker_app {

enum class CmdSource : uint8_t { Usb = 0, Uart1 = 1, Http = 2, WebSocket = 3 };
constexpr size_t HTTP_REPLY_CAP = 640;

struct MutexLock {
  SemaphoreHandle_t m;
  explicit MutexLock(SemaphoreHandle_t mtx) : m(mtx) { if (m) xSemaphoreTake(m, portMAX_DELAY); }
  ~MutexLock() { if (m) xSemaphoreGive(m); }
};

struct HttpReplyCtx {
  StaticSemaphore_t semMem{};
  SemaphoreHandle_t sem                      = nullptr;
  int               httpStatus               = 500;
  char              replyBuf[HTTP_REPLY_CAP] = "";
  uint8_t           refCount                 = 2;
};

struct CmdRequest {
  CmdSource          source                             = CmdSource::Usb;
  sucker::AccessRole role                               = sucker::AccessRole::Full;
  bool               isRest                             = false;
  char               restCmd[16]                        = "";
  char               payload[sucker::SERIAL_LINE_BUF_LEN] = "";
  int                wsFd                               = -1;
  HttpReplyCtx*      httpCtx                            = nullptr;
};

struct WifiCredentials {
  bool configured   = false;
  char ssid[33]     = "";
  char password[65] = "";
  char hostname[33] = "";
};

class NvsStore final : public sucker::ConfigStore {
public:
  bool init();
  bool load(sucker::PersistedConfig& out) override;
  bool save(const sucker::PersistedConfig& cfg) override;
  bool loadWifi(WifiCredentials& out);
  bool saveWifi(const WifiCredentials& creds);
  bool clearWifi();

private:
  bool ready_ = false;
};

// board.cpp
void     board_init();
void     board_set_status_led(bool on);
bool     board_poll_boot_reset(uint32_t nowMs);
void     board_get_device_id(char* out, size_t outSize);
void     board_get_ap_ssid(char* out, size_t outSize);
uint32_t board_now_ms();

// serial_io.cpp
void serial_io_init(QueueHandle_t cmdQueue);
void serial_io_write_line(CmdSource source, const char* line);
void serial_io_broadcast_line(const char* line);

// net_manager.cpp
bool net_manager_init(NvsStore* store);
bool net_manager_poll(uint32_t nowMs, bool outputsActive);
bool net_manager_apply_command(const sucker::WifiCommand& cmd, char* errBuf, size_t errCap);
void net_manager_reset_wifi();
bool net_manager_is_ap_active();
void net_manager_get_status(sucker::NetStatus& out, bool wsControl, uint8_t wsViews);

// http_server.cpp
HttpReplyCtx* http_reply_ctx_create();
void          http_reply_ctx_release(HttpReplyCtx* ctx);
bool          http_server_start(QueueHandle_t cmdQueue);
void          http_server_ws_send_one(int fd, const char* line);
void          http_server_ws_broadcast(const char* line);
bool          http_server_has_ws_control();
uint8_t       http_server_ws_view_count();
bool          http_server_consume_ws_dirty();

}  // namespace sucker_app
