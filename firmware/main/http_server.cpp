#include "http_server.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "board.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "net_manager.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

constexpr size_t MAX_WS_VIEWS = CONFIG_SUCKER_WS_MAX_VIEWS;

httpd_handle_t    g_server       = nullptr;
QueueHandle_t     g_cmdQueue     = nullptr;
SemaphoreHandle_t g_wsLock       = nullptr;
portMUX_TYPE      g_httpCtxMux   = portMUX_INITIALIZER_UNLOCKED;

struct WsSlot {
  int      fd      = -1;
  uint32_t addedAt = 0;
};
int           g_wsControlFd = -1;
WsSlot        g_wsViews[MAX_WS_VIEWS];
volatile bool g_wsStateDirty = false;

// 仅在 AP 配网模式下使用的极简 ~1 KB 配网表单（零 JS 框架、零控制面板）
constexpr char kApSetupHtml[] =
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Electronic-Sucker Wi-Fi Setup</title>"
    "<style>body{font-family:sans-serif;max-width:360px;margin:32px auto;padding:0 16px;"
    "background:#111;color:#eee}input,button{width:100%;padding:10px;margin:6px 0 14px;"
    "box-sizing:border-box;border-radius:6px;border:1px solid #444;background:#222;color:#fff}"
    "button{background:#0a84ff;border:none;font-weight:700;cursor:pointer}"
    "p{color:#aaa;font-size:13px}</style></head><body>"
    "<h2>Electronic-Sucker Wi-Fi</h2>"
    "<p>Configure Wi-Fi STA credentials. Control API: <code>/api/v1/*</code> &amp; <code>/ws</code></p>"
    "<form method=POST action=/setup>"
    "<label>Wi-Fi SSID</label><input name=ssid required maxlength=32 placeholder='Router SSID'>"
    "<label>Password</label><input name=password type=password maxlength=64 placeholder='Empty if open'>"
    "<label>Hostname (optional, .local)</label><input name=hostname maxlength=32 placeholder='sucker-01'>"
    "<button type=submit>Save &amp; Connect</button>"
    "</form></body></html>";

constexpr char kSetupSavedHtml[] =
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Saved</title>"
    "<style>body{font-family:sans-serif;max-width:360px;margin:32px auto;padding:0 16px;"
    "background:#111;color:#eee}</style></head><body>"
    "<h3>Wi-Fi Saved</h3>"
    "<p>Device is connecting to your router. If unreachable within 10s, this AP will return.</p>"
    "</body></html>";

void addCorsHeaders(httpd_req_t* req) {
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

void setHttpStatus(httpd_req_t* req, int code) {
  switch (code) {
    case 200: httpd_resp_set_status(req, "200 OK"); break;
    case 204: httpd_resp_set_status(req, "204 No Content"); break;
    case 400: httpd_resp_set_status(req, "400 Bad Request"); break;
    case 403: httpd_resp_set_status(req, "403 Forbidden"); break;
    case 404: httpd_resp_set_status(req, "404 Not Found"); break;
    case 409: httpd_resp_set_status(req, "409 Conflict"); break;
    case 503: httpd_resp_set_status(req, "503 Service Unavailable"); break;
    default:  httpd_resp_set_status(req, "500 Internal Server Error"); break;
  }
}

// 同步 RPC：将 REST 命令投递到 cmdQueue 并阻塞等待 Control Task 返回真实结果
int dispatchRestSync(const char*        cmdName,
                     const char*        body,
                     char*              replyBuf,
                     size_t             replyCap,
                     sucker::AccessRole role = sucker::AccessRole::Full) {
  if (g_cmdQueue == nullptr) {
    snprintf(replyBuf, replyCap, "{\"err\":\"not_ready\"}");
    return 503;
  }

  HttpReplyCtx* ctx = http_reply_ctx_create();
  if (ctx == nullptr) {
    snprintf(replyBuf, replyCap, "{\"err\":\"out_of_memory\"}");
    return 503;
  }

  CmdRequest req;
  req.source  = CmdSource::Http;
  req.role    = role;
  req.isRest  = true;
  req.httpCtx = ctx;
  strncpy(req.restCmd, cmdName, sizeof(req.restCmd) - 1);
  req.restCmd[sizeof(req.restCmd) - 1] = '\0';
  if (body) {
    strncpy(req.payload, body, sizeof(req.payload) - 1);
    req.payload[sizeof(req.payload) - 1] = '\0';
  }

  if (xQueueSend(g_cmdQueue, &req, pdMS_TO_TICKS(100)) != pdTRUE) {
    // Control Task 未持有引用，释放两端引用并立即回收
    vSemaphoreDelete(ctx->sem);
    free(ctx);
    snprintf(replyBuf, replyCap, "{\"err\":\"queue_full\"}");
    return 503;
  }

  int httpStatus = 503;
  if (xSemaphoreTake(ctx->sem, pdMS_TO_TICKS(500)) == pdTRUE) {
    httpStatus = ctx->httpStatus;
    strncpy(replyBuf, ctx->replyBuf, replyCap - 1);
    replyBuf[replyCap - 1] = '\0';
  } else {
    snprintf(replyBuf, replyCap, "{\"err\":\"timeout\"}");
    httpStatus = 503;
  }

  http_reply_ctx_release(ctx);
  return httpStatus;
}

int readHttpBody(httpd_req_t* req, char* buf, size_t cap) {
  if (req->content_len == 0) {
    buf[0] = '\0';
    return 0;
  }
  if (req->content_len >= cap) {
    return -1;
  }
  size_t got = 0;
  while (got < req->content_len) {
    const int n = httpd_req_recv(req, buf + got, req->content_len - got);
    if (n <= 0) {
      if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
      return -2;
    }
    got += static_cast<size_t>(n);
  }
  buf[got] = '\0';
  return static_cast<int>(got);
}

esp_err_t handleApiOptions(httpd_req_t* req) {
  addCorsHeaders(req);
  setHttpStatus(req, 204);
  return httpd_resp_send(req, nullptr, 0);
}

esp_err_t handleApiGetStatus(httpd_req_t* req) {
  addCorsHeaders(req);
  httpd_resp_set_type(req, "application/json");
  char reply[HTTP_REPLY_CAP];
  const int code = dispatchRestSync("status", "{}", reply, sizeof(reply));
  setHttpStatus(req, code);
  return httpd_resp_sendstr(req, reply);
}

esp_err_t handleApiPost(httpd_req_t* req) {
  addCorsHeaders(req);
  httpd_resp_set_type(req, "application/json");

  // 提取 /api/v1/<cmd>
  constexpr char kPrefix[] = "/api/v1/";
  const size_t prefixLen   = sizeof(kPrefix) - 1;
  if (strncmp(req->uri, kPrefix, prefixLen) != 0) {
    setHttpStatus(req, 404);
    return httpd_resp_sendstr(req, "{\"err\":\"not_found\"}");
  }
  char cmdName[16] = "";
  const char* p    = req->uri + prefixLen;
  size_t i         = 0;
  while (*p && *p != '?' && *p != '/' && i < sizeof(cmdName) - 1) {
    cmdName[i++] = *p++;
  }
  cmdName[i] = '\0';
  if (i == 0 || (*p != '\0' && *p != '?')) {
    setHttpStatus(req, 404);
    return httpd_resp_sendstr(req, "{\"err\":\"unknown_command\"}");
  }

  char body[sucker::SERIAL_LINE_BUF_LEN];
  const int rc = readHttpBody(req, body, sizeof(body));
  if (rc == -1) {
    setHttpStatus(req, 400);
    return httpd_resp_sendstr(req, "{\"err\":\"body_too_large\"}");
  }
  if (rc < 0) {
    setHttpStatus(req, 400);
    return httpd_resp_sendstr(req, "{\"err\":\"read_failed\"}");
  }

  char reply[HTTP_REPLY_CAP];
  const sucker::AccessRole role =
      http_server_has_ws_control() ? sucker::AccessRole::HttpBusy : sucker::AccessRole::Full;
  const int code = dispatchRestSync(cmdName, body, reply, sizeof(reply), role);
  setHttpStatus(req, code);
  return httpd_resp_sendstr(req, reply);
}

// ------------------------------ 极简 AP 配网表单与 URL 解码 ------------------------------

int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool urlDecode(const char* src, size_t srcLen, char* dst, size_t dstCap) {
  if (!dst || dstCap == 0) return false;
  size_t out = 0;
  for (size_t i = 0; i < srcLen; ++i) {
    char decoded = src[i];
    if (src[i] == '+') {
      decoded = ' ';
    } else if (src[i] == '%' && i + 2 < srcLen) {
      const int hi = hexVal(src[i + 1]);
      const int lo = hexVal(src[i + 2]);
      if (hi >= 0 && lo >= 0) {
        decoded = static_cast<char>((hi << 4) | lo);
        i += 2;
      }
    }
    if (out + 1 >= dstCap) {
      dst[0] = '\0';
      return false;  // 拒绝静默截断过长表单字段（防止 Wi-Fi 密码截断）
    }
    dst[out++] = decoded;
  }
  dst[out] = '\0';
  return true;
}

bool extractFormField(const char* form, const char* key, char* out, size_t outCap, bool& overflow) {
  out[0]              = '\0';
  overflow            = false;
  const size_t keyLen = strlen(key);
  const char* p       = form;
  while (*p) {
    const char* amp = strchr(p, '&');
    const size_t segLen = amp ? static_cast<size_t>(amp - p) : strlen(p);
    if (segLen > keyLen && strncmp(p, key, keyLen) == 0 && p[keyLen] == '=') {
      if (!urlDecode(p + keyLen + 1, segLen - keyLen - 1, out, outCap)) {
        overflow = true;
        return false;
      }
      return true;
    }
    if (!amp) break;
    p = amp + 1;
  }
  return false;
}

void jsonEscapeCopy(const char* src, char* dst, size_t cap) {
  size_t out = 0;
  for (const char* p = src; p && *p && out + 2 < cap; ++p) {
    if (*p == '"' || *p == '\\') {
      dst[out++] = '\\';
    }
    dst[out++] = *p;
  }
  dst[out] = '\0';
}

esp_err_t handleRootGet(httpd_req_t* req) {
  if (net_manager_is_ap_active()) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, kApSetupHtml);
  }

  addCorsHeaders(req);
  httpd_resp_set_type(req, "application/json");
  char devId[32];
  board_get_device_id(devId, sizeof(devId));
  char info[256];
  snprintf(info, sizeof(info),
           "{\"device_id\":\"%s\",\"fw\":\"%s\",\"board\":\"%s\","
           "\"status\":\"/api/v1/status\",\"ws\":\"/ws\","
           "\"ws_control\":\"/ws?role=control\",\"ws_view\":\"/ws?role=view\"}",
           devId, sucker::FW_VERSION, CONFIG_SUCKER_BOARD_NAME);
  return httpd_resp_sendstr(req, info);
}

esp_err_t handleSetupPost(httpd_req_t* req) {
  char form[512];
  const int rc = readHttpBody(req, form, sizeof(form));
  if (rc <= 0) {
    setHttpStatus(req, 400);
    return httpd_resp_sendstr(req, "Invalid form");
  }

  char ssid[33]     = "";
  char pass[65]     = "";
  char hostname[33] = "";
  bool ovSsid       = false;
  bool ovPass       = false;
  bool ovHost       = false;
  extractFormField(form, "ssid", ssid, sizeof(ssid), ovSsid);
  extractFormField(form, "password", pass, sizeof(pass), ovPass);
  extractFormField(form, "hostname", hostname, sizeof(hostname), ovHost);
  if (ovSsid || ovPass || ovHost) {
    setHttpStatus(req, 400);
    return httpd_resp_sendstr(req, "Credentials too long");
  }
  if (ssid[0] == '\0') {
    setHttpStatus(req, 400);
    return httpd_resp_sendstr(req, "SSID required");
  }

  char escSsid[70], escPass[134], escHost[70];
  jsonEscapeCopy(ssid, escSsid, sizeof(escSsid));
  jsonEscapeCopy(pass, escPass, sizeof(escPass));
  jsonEscapeCopy(hostname, escHost, sizeof(escHost));

  char body[384];
  int written = 0;
  if (escHost[0] != '\0') {
    written = snprintf(body, sizeof(body),
                       "{\"action\":\"set\",\"ssid\":\"%s\",\"password\":\"%s\",\"hostname\":\"%s\"}",
                       escSsid, escPass, escHost);
  } else {
    written = snprintf(body, sizeof(body),
                       "{\"action\":\"set\",\"ssid\":\"%s\",\"password\":\"%s\"}",
                       escSsid, escPass);
  }
  if (written < 0 || static_cast<size_t>(written) >= sucker::SERIAL_LINE_BUF_LEN) {
    setHttpStatus(req, 400);
    return httpd_resp_sendstr(req, "Credentials too long");
  }

  char reply[HTTP_REPLY_CAP];
  const int code = dispatchRestSync("wifi", body, reply, sizeof(reply));
  if (code != 200) {
    setHttpStatus(req, code);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, reply);
  }

  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_sendstr(req, kSetupSavedHtml);
}

esp_err_t handleCaptiveRedirect(httpd_req_t* req) {
  if (!net_manager_is_ap_active()) {
    setHttpStatus(req, 404);
    return httpd_resp_sendstr(req, "Not Found");
  }
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  return httpd_resp_send(req, nullptr, 0);
}

// ------------------------------ WebSocket 角色管理 ------------------------------

struct WsAsyncMsg {
  int    fd;
  bool   closeAfter;
  size_t len;
  char   data[640];
};

void wsRemoveClient(int fd) {
  if (g_wsLock == nullptr || fd < 0) return;
  bool changed = false;
  xSemaphoreTake(g_wsLock, portMAX_DELAY);
  if (g_wsControlFd == fd) {
    g_wsControlFd = -1;
    changed       = true;
  }
  for (size_t i = 0; i < MAX_WS_VIEWS; ++i) {
    if (g_wsViews[i].fd == fd) {
      g_wsViews[i].fd = -1;
      changed         = true;
    }
  }
  if (changed) {
    g_wsStateDirty = true;
  }
  xSemaphoreGive(g_wsLock);
}

void wsAsyncSendWorker(void* arg) {
  auto* msg = static_cast<WsAsyncMsg*>(arg);
  if (g_server != nullptr && msg->fd >= 0) {
    httpd_ws_frame_t frame = {};
    frame.type             = HTTPD_WS_TYPE_TEXT;
    frame.payload          = reinterpret_cast<uint8_t*>(msg->data);
    frame.len              = msg->len;
    if (httpd_ws_send_frame_async(g_server, msg->fd, &frame) != ESP_OK) {
      wsRemoveClient(msg->fd);
    }
    if (msg->closeAfter) {
      httpd_sess_trigger_close(g_server, msg->fd);
    }
  }
  free(msg);
}

void wsQueueSend(int fd, const char* line, bool closeAfter) {
  if (g_server == nullptr || fd < 0 || !line) return;
  auto* msg = static_cast<WsAsyncMsg*>(malloc(sizeof(WsAsyncMsg)));
  if (!msg) return;
  msg->fd         = fd;
  msg->closeAfter = closeAfter;
  strncpy(msg->data, line, sizeof(msg->data) - 1);
  msg->data[sizeof(msg->data) - 1] = '\0';
  msg->len                         = strlen(msg->data);
  if (httpd_queue_work(g_server, wsAsyncSendWorker, msg) != ESP_OK) {
    free(msg);
  }
}

void wsSendSyncText(httpd_req_t* req, const char* text) {
  if (!req || !text) return;
  httpd_ws_frame_t frame = {};
  frame.type             = HTTPD_WS_TYPE_TEXT;
  frame.payload          = reinterpret_cast<uint8_t*>(const_cast<char*>(text));
  frame.len              = strlen(text);
  httpd_ws_send_frame(req, &frame);
}

bool wsRegisterControl(int fd, bool force, int& preemptedFd) {
  preemptedFd = -1;
  if (g_wsLock == nullptr || fd < 0) return false;
  xSemaphoreTake(g_wsLock, portMAX_DELAY);

  // 若该 fd 曾以 view 登记，先清理 view 槽位
  for (size_t i = 0; i < MAX_WS_VIEWS; ++i) {
    if (g_wsViews[i].fd == fd) {
      g_wsViews[i].fd = -1;
    }
  }

  if (g_wsControlFd >= 0 && g_wsControlFd != fd) {
    if (!force) {
      xSemaphoreGive(g_wsLock);
      return false;
    }
    preemptedFd = g_wsControlFd;
  }

  g_wsControlFd  = fd;
  g_wsStateDirty = true;
  xSemaphoreGive(g_wsLock);
  return true;
}

void wsRegisterView(int fd, int& evictedFd) {
  evictedFd = -1;
  if (g_wsLock == nullptr || fd < 0) return;
  xSemaphoreTake(g_wsLock, portMAX_DELAY);

  for (size_t i = 0; i < MAX_WS_VIEWS; ++i) {
    if (g_wsViews[i].fd == fd) {
      xSemaphoreGive(g_wsLock);
      return;
    }
  }
  for (size_t i = 0; i < MAX_WS_VIEWS; ++i) {
    if (g_wsViews[i].fd < 0) {
      g_wsViews[i].fd      = fd;
      g_wsViews[i].addedAt = board_now_ms();
      g_wsStateDirty       = true;
      xSemaphoreGive(g_wsLock);
      return;
    }
  }

  // 3 路 view 已满：仅淘汰最旧的 view，绝不触碰唯一 control 槽位
  size_t oldest = 0;
  for (size_t i = 1; i < MAX_WS_VIEWS; ++i) {
    if (static_cast<int32_t>(g_wsViews[i].addedAt - g_wsViews[oldest].addedAt) < 0) {
      oldest = i;
    }
  }
  evictedFd                 = g_wsViews[oldest].fd;
  g_wsViews[oldest].fd      = fd;
  g_wsViews[oldest].addedAt = board_now_ms();
  g_wsStateDirty            = true;
  xSemaphoreGive(g_wsLock);
}

sucker::AccessRole wsRoleForFd(int fd) {
  if (g_wsLock == nullptr || fd < 0) return sucker::AccessRole::ViewOnly;
  xSemaphoreTake(g_wsLock, portMAX_DELAY);
  const bool isControl = (g_wsControlFd == fd);
  xSemaphoreGive(g_wsLock);
  return isControl ? sucker::AccessRole::Full : sucker::AccessRole::ViewOnly;
}

void onSessionClose(httpd_handle_t, int sockfd) {
  wsRemoveClient(sockfd);
  if (sockfd >= 0) {
    close(sockfd);
  }
}

esp_err_t handleWs(httpd_req_t* req) {
  const int fd = httpd_req_to_sockfd(req);
  if (req->method == HTTP_GET) {
    bool wantControl = false;
    bool force       = false;
    char query[96]   = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
      char roleVal[16] = "";
      if (httpd_query_key_value(query, "role", roleVal, sizeof(roleVal)) == ESP_OK && roleVal[0] != '\0') {
        if (strcasecmp(roleVal, "control") == 0) {
          wantControl = true;
        } else if (strcasecmp(roleVal, "view") == 0) {
          wantControl = false;
        } else {
          wsSendSyncText(req, "{\"err\":\"invalid_role\",\"detail\":\"role must be 'view' or 'control'\"}");
          return ESP_FAIL;
        }
      }
      char forceVal[16] = "";
      if (httpd_query_key_value(query, "force", forceVal, sizeof(forceVal)) == ESP_OK) {
        force = (strcmp(forceVal, "1") == 0 || strcasecmp(forceVal, "true") == 0);
      }
    }

    if (wantControl) {
      int preemptedFd = -1;
      if (!wsRegisterControl(fd, force, preemptedFd)) {
        wsSendSyncText(
            req,
            "{\"err\":\"control_busy\",\"detail\":\"use ?role=control&force=1 to take over\"}");
        return ESP_FAIL;
      }
      if (preemptedFd >= 0) {
        wsQueueSend(preemptedFd, "{\"ev\":\"control_preempted\"}", true);
      }
      wsSendSyncText(req, "{\"ev\":\"welcome\",\"role\":\"control\"}");
    } else {
      int evictedFd = -1;
      wsRegisterView(fd, evictedFd);
      if (evictedFd >= 0) {
        wsQueueSend(evictedFd, "{\"ev\":\"view_evicted\"}", true);
      }
      wsSendSyncText(req, "{\"ev\":\"welcome\",\"role\":\"view\"}");
    }

    // 刚建连后自动单播一帧全量状态（不喂看门狗）
    char stateBuf[HTTP_REPLY_CAP];
    if (dispatchRestSync("status", "{}", stateBuf, sizeof(stateBuf), sucker::AccessRole::Full) == 200) {
      wsSendSyncText(req, stateBuf);
    }
    return ESP_OK;
  }

  httpd_ws_frame_t pkt = {};
  pkt.type             = HTTPD_WS_TYPE_TEXT;
  esp_err_t err        = httpd_ws_recv_frame(req, &pkt, 0);
  if (err != ESP_OK) {
    wsRemoveClient(fd);
    return err;
  }

  if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
    wsRemoveClient(fd);
    return ESP_OK;
  }
  if (pkt.len == 0) {
    return ESP_OK;
  }
  if (pkt.len >= sucker::SERIAL_LINE_BUF_LEN) {
    // 先非阻塞排空当前接收缓冲残留字节，避免随后 close(fd) 因未读数据触发 TCP RST 冲掉错误帧
    uint8_t discard[128];
    for (int drainIter = 0; drainIter < 16; ++drainIter) {
      if (recv(fd, discard, sizeof(discard), MSG_DONTWAIT) <= 0) break;
    }
    wsSendSyncText(req, "{\"err\":\"line_too_long\"}");
    // 发送标准 WS Close 帧 (1009 Message Too Big) 后优雅断开
    uint8_t closeCode[2]        = {0x03, 0xF1};  // 1009
    httpd_ws_frame_t closeFrame = {};
    closeFrame.type             = HTTPD_WS_TYPE_CLOSE;
    closeFrame.payload          = closeCode;
    closeFrame.len              = sizeof(closeCode);
    httpd_ws_send_frame(req, &closeFrame);
    wsRemoveClient(fd);
    return ESP_FAIL;
  }

  char payload[sucker::SERIAL_LINE_BUF_LEN];
  pkt.payload = reinterpret_cast<uint8_t*>(payload);
  err         = httpd_ws_recv_frame(req, &pkt, pkt.len);
  if (err != ESP_OK) {
    wsRemoveClient(fd);
    return err;
  }
  payload[pkt.len] = '\0';

  if (pkt.type == HTTPD_WS_TYPE_TEXT && g_cmdQueue != nullptr) {
    CmdRequest cmd;
    cmd.source = CmdSource::WebSocket;
    cmd.role   = wsRoleForFd(fd);
    cmd.isRest = false;
    cmd.wsFd   = fd;
    strncpy(cmd.payload, payload, sizeof(cmd.payload) - 1);
    cmd.payload[sizeof(cmd.payload) - 1] = '\0';
    if (xQueueSend(g_cmdQueue, &cmd, pdMS_TO_TICKS(50)) != pdTRUE) {
      http_server_ws_send_one(fd, "{\"err\":\"queue_full\"}");
    }
  }
  return ESP_OK;
}

}  // namespace

HttpReplyCtx* http_reply_ctx_create() {
  auto* ctx = static_cast<HttpReplyCtx*>(calloc(1, sizeof(HttpReplyCtx)));
  if (ctx == nullptr) return nullptr;
  ctx->sem        = xSemaphoreCreateBinaryStatic(&ctx->semMem);
  ctx->httpStatus = 500;
  ctx->refCount   = 2;
  return ctx;
}

void http_reply_ctx_release(HttpReplyCtx* ctx) {
  if (ctx == nullptr) return;
  bool shouldFree = false;
  portENTER_CRITICAL(&g_httpCtxMux);
  if (ctx->refCount > 0 && --ctx->refCount == 0) {
    shouldFree = true;
  }
  portEXIT_CRITICAL(&g_httpCtxMux);
  if (shouldFree) {
    if (ctx->sem != nullptr) {
      vSemaphoreDelete(ctx->sem);
    }
    free(ctx);
  }
}

bool http_server_start(QueueHandle_t cmdQueue) {
  g_cmdQueue     = cmdQueue;
  g_wsLock       = xSemaphoreCreateMutex();
  g_wsControlFd  = -1;
  g_wsStateDirty = false;
  for (size_t i = 0; i < MAX_WS_VIEWS; ++i) {
    g_wsViews[i].fd = -1;
  }

  httpd_config_t cfg      = HTTPD_DEFAULT_CONFIG();
  cfg.max_uri_handlers    = 14;
  cfg.max_open_sockets    = 10;
  cfg.lru_purge_enable    = true;
  cfg.keep_alive_enable   = true;
  cfg.keep_alive_idle     = 5;
  cfg.keep_alive_interval = 3;
  cfg.keep_alive_count    = 3;
  cfg.uri_match_fn        = httpd_uri_match_wildcard;
  cfg.close_fn            = onSessionClose;
  cfg.stack_size          = 6144;

  if (httpd_start(&g_server, &cfg) != ESP_OK) {
    return false;
  }

  const httpd_uri_t uris[] = {
      {"/", HTTP_GET, handleRootGet, nullptr, false, false, nullptr},
      {"/setup", HTTP_POST, handleSetupPost, nullptr, false, false, nullptr},
      {"/ws", HTTP_GET, handleWs, nullptr, true, false, nullptr},
      {"/api/v1/status", HTTP_GET, handleApiGetStatus, nullptr, false, false, nullptr},
      {"/api/v1/*", HTTP_POST, handleApiPost, nullptr, false, false, nullptr},
      {"/api/v1/*", HTTP_OPTIONS, handleApiOptions, nullptr, false, false, nullptr},
      {"/generate_204", HTTP_GET, handleCaptiveRedirect, nullptr, false, false, nullptr},
      {"/hotspot-detect.html", HTTP_GET, handleCaptiveRedirect, nullptr, false, false, nullptr},
      {"/connecttest.txt", HTTP_GET, handleCaptiveRedirect, nullptr, false, false, nullptr},
      {"/ncsi.txt", HTTP_GET, handleCaptiveRedirect, nullptr, false, false, nullptr},
      {"/fwlink", HTTP_GET, handleCaptiveRedirect, nullptr, false, false, nullptr},
  };
  for (const auto& u : uris) {
    httpd_register_uri_handler(g_server, &u);
  }
  return true;
}

void http_server_ws_send_one(int fd, const char* line) {
  wsQueueSend(fd, line, false);
}

void http_server_ws_broadcast(const char* line) {
  if (g_server == nullptr || g_wsLock == nullptr || !line) return;
  int fds[MAX_WS_VIEWS + 1];
  size_t count = 0;

  xSemaphoreTake(g_wsLock, portMAX_DELAY);
  if (g_wsControlFd >= 0) {
    fds[count++] = g_wsControlFd;
  }
  for (size_t i = 0; i < MAX_WS_VIEWS; ++i) {
    if (g_wsViews[i].fd >= 0) {
      fds[count++] = g_wsViews[i].fd;
    }
  }
  xSemaphoreGive(g_wsLock);

  for (size_t i = 0; i < count; ++i) {
    wsQueueSend(fds[i], line, false);
  }
}

bool http_server_has_ws_control() {
  if (g_wsLock == nullptr) return false;
  xSemaphoreTake(g_wsLock, portMAX_DELAY);
  const bool active = (g_wsControlFd >= 0);
  xSemaphoreGive(g_wsLock);
  return active;
}

uint8_t http_server_ws_view_count() {
  if (g_wsLock == nullptr) return 0;
  uint8_t count = 0;
  xSemaphoreTake(g_wsLock, portMAX_DELAY);
  for (size_t i = 0; i < MAX_WS_VIEWS; ++i) {
    if (g_wsViews[i].fd >= 0) ++count;
  }
  xSemaphoreGive(g_wsLock);
  return count;
}

bool http_server_consume_ws_dirty() {
  if (g_wsLock == nullptr) return false;
  xSemaphoreTake(g_wsLock, portMAX_DELAY);
  const bool dirty = g_wsStateDirty;
  g_wsStateDirty   = false;
  xSemaphoreGive(g_wsLock);
  return dirty;
}

}  // namespace sucker_app
