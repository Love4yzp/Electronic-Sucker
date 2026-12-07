#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

constexpr size_t MAX_WS_VIEWS = CONFIG_SUCKER_WS_MAX_VIEWS;

httpd_handle_t    g_server     = nullptr;
QueueHandle_t     g_cmdQueue   = nullptr;
SemaphoreHandle_t g_wsLock     = nullptr;
portMUX_TYPE      g_httpCtxMux = portMUX_INITIALIZER_UNLOCKED;

struct WsSlot { int fd = -1; uint32_t addedAt = 0; };
int           g_wsControlFd  = -1;
WsSlot        g_wsViews[MAX_WS_VIEWS];
volatile bool g_wsStateDirty = false;

constexpr char kApSetupHtml[] =
    "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Electronic-Sucker Wi-Fi</title><style>body{font-family:sans-serif;max-width:360px;margin:32px auto;padding:0 16px;"
    "background:#111;color:#eee}input,button{width:100%;padding:10px;margin:6px 0 14px;box-sizing:border-box;border-radius:6px;"
    "border:1px solid #444;background:#222;color:#fff}button{background:#0a84ff;border:none;font-weight:700}</style></head><body>"
    "<h2>Electronic-Sucker Wi-Fi</h2><form method=POST action=/setup>"
    "<label>SSID</label><input name=ssid required maxlength=32>"
    "<label>Password</label><input name=password type=password maxlength=64>"
    "<label>Hostname (.local)</label><input name=hostname maxlength=32>"
    "<button type=submit>Save &amp; Connect</button></form></body></html>";

constexpr char kSetupSavedHtml[] =
    "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Saved</title><style>body{font-family:sans-serif;max-width:360px;margin:32px auto;padding:0 16px;background:#111;color:#eee}"
    "</style></head><body><h3>Wi-Fi Saved</h3><p>Connecting to router...</p></body></html>";

void addCors(httpd_req_t* req) {
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

void setStatus(httpd_req_t* req, int code) {
  const char* s = code == 200 ? "200 OK" : code == 204 ? "204 No Content" : code == 400 ? "400 Bad Request" :
                  code == 403 ? "403 Forbidden" : code == 404 ? "404 Not Found" : code == 409 ? "409 Conflict" :
                  code == 503 ? "503 Service Unavailable" : "500 Internal Server Error";
  httpd_resp_set_status(req, s);
}

esp_err_t sendJson(httpd_req_t* req, int code, const char* body, bool cors = true) {
  if (cors) addCors(req);
  httpd_resp_set_type(req, "application/json");
  setStatus(req, code);
  return httpd_resp_sendstr(req, body);
}

int dispatchRestSync(const char* cmdName, const char* body, char* replyBuf, size_t replyCap,
                     sucker::AccessRole role = sucker::AccessRole::Full) {
  if (!g_cmdQueue) { snprintf(replyBuf, replyCap, "{\"err\":\"not_ready\"}"); return 503; }
  HttpReplyCtx* ctx = http_reply_ctx_create();
  if (!ctx) { snprintf(replyBuf, replyCap, "{\"err\":\"out_of_memory\"}"); return 503; }

  CmdRequest req;
  req.source = CmdSource::Http; req.role = role; req.isRest = true; req.httpCtx = ctx;
  sucker::copyStr(req.restCmd, sizeof(req.restCmd), cmdName);
  if (body) sucker::copyStr(req.payload, sizeof(req.payload), body);

  if (xQueueSend(g_cmdQueue, &req, pdMS_TO_TICKS(100)) != pdTRUE) {
    vSemaphoreDelete(ctx->sem); free(ctx);
    snprintf(replyBuf, replyCap, "{\"err\":\"queue_full\"}");
    return 503;
  }

  int status = 503;
  if (xSemaphoreTake(ctx->sem, pdMS_TO_TICKS(500)) == pdTRUE) {
    status = ctx->httpStatus;
    sucker::copyStr(replyBuf, replyCap, ctx->replyBuf);
  } else {
    snprintf(replyBuf, replyCap, "{\"err\":\"timeout\"}");
  }
  http_reply_ctx_release(ctx);
  return status;
}

int readBody(httpd_req_t* req, char* buf, size_t cap) {
  if (req->content_len == 0) { buf[0] = '\0'; return 0; }
  if (req->content_len >= cap) return -1;
  size_t got = 0;
  while (got < req->content_len) {
    const int n = httpd_req_recv(req, buf + got, req->content_len - got);
    if (n <= 0) { if (n == HTTPD_SOCK_ERR_TIMEOUT) continue; return -2; }
    got += static_cast<size_t>(n);
  }
  buf[got] = '\0';
  return static_cast<int>(got);
}

esp_err_t handleApiOptions(httpd_req_t* req) {
  addCors(req); setStatus(req, 204);
  return httpd_resp_send(req, nullptr, 0);
}

esp_err_t handleApiGetStatus(httpd_req_t* req) {
  char reply[HTTP_REPLY_CAP];
  return sendJson(req, dispatchRestSync("status", "{}", reply, sizeof(reply)), reply);
}

esp_err_t handleApiPost(httpd_req_t* req) {
  constexpr char kPfx[] = "/api/v1/";
  if (strncmp(req->uri, kPfx, sizeof(kPfx) - 1) != 0) return sendJson(req, 404, "{\"err\":\"not_found\"}");
  char cmdName[16] = "";
  const char* p = req->uri + sizeof(kPfx) - 1;
  size_t i = 0;
  while (*p && *p != '?' && *p != '/' && i < sizeof(cmdName) - 1) cmdName[i++] = *p++;
  cmdName[i] = '\0';
  if (i == 0 || (*p && *p != '?')) return sendJson(req, 404, "{\"err\":\"unknown_command\"}");

  char body[sucker::SERIAL_LINE_BUF_LEN], reply[HTTP_REPLY_CAP];
  const int rc = readBody(req, body, sizeof(body));
  if (rc < 0) return sendJson(req, 400, rc == -1 ? "{\"err\":\"body_too_large\"}" : "{\"err\":\"read_failed\"}");

  const auto role = http_server_has_ws_control() ? sucker::AccessRole::HttpBusy : sucker::AccessRole::Full;
  return sendJson(req, dispatchRestSync(cmdName, body, reply, sizeof(reply), role), reply);
}

bool extractForm(const char* form, const char* key, char* out, size_t cap, bool& overflow) {
  auto hex = [](char c) -> int {
    return (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
         : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
  };
  out[0] = '\0'; overflow = false;
  const size_t klen = strlen(key);
  for (const char* p = form; *p;) {
    const char* amp = strchr(p, '&');
    const size_t slen = amp ? static_cast<size_t>(amp - p) : strlen(p);
    if (slen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
      const char* s = p + klen + 1;
      const size_t vlen = slen - klen - 1;
      size_t j = 0;
      for (size_t i = 0; i < vlen; ++i) {
        char c = s[i] == '+' ? ' ' : s[i];
        if (c == '%' && i + 2 < vlen) {
          const int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
          if (hi >= 0 && lo >= 0) { c = static_cast<char>((hi << 4) | lo); i += 2; }
        }
        if (j + 1 >= cap) { out[0] = '\0'; overflow = true; return false; }
        out[j++] = c;
      }
      out[j] = '\0';
      return true;
    }
    if (!amp) break;
    p = amp + 1;
  }
  return false;
}

void jsonEsc(const char* src, char* dst, size_t cap) {
  size_t out = 0;
  for (const char* p = src; p && *p && out + 2 < cap; ++p) {
    if (*p == '"' || *p == '\\') dst[out++] = '\\';
    dst[out++] = *p;
  }
  dst[out] = '\0';
}

esp_err_t handleRootGet(httpd_req_t* req) {
  if (net_manager_is_ap_active()) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, kApSetupHtml);
  }
  char devId[32], info[256];
  board_get_device_id(devId, sizeof(devId));
  snprintf(info, sizeof(info),
           "{\"device_id\":\"%s\",\"fw\":\"%s\",\"board\":\"%s\","
           "\"status\":\"/api/v1/status\",\"ws\":\"/ws\","
           "\"ws_control\":\"/ws?role=control\",\"ws_view\":\"/ws?role=view\"}",
           devId, sucker::FW_VERSION, CONFIG_SUCKER_BOARD_NAME);
  return sendJson(req, 200, info);
}

esp_err_t handleSetupPost(httpd_req_t* req) {
  char form[512], ssid[33], pass[65], host[33];
  if (readBody(req, form, sizeof(form)) <= 0) { setStatus(req, 400); return httpd_resp_sendstr(req, "Invalid form"); }
  bool ov1, ov2, ov3;
  extractForm(form, "ssid", ssid, sizeof(ssid), ov1);
  extractForm(form, "password", pass, sizeof(pass), ov2);
  extractForm(form, "hostname", host, sizeof(host), ov3);
  if (ov1 || ov2 || ov3) { setStatus(req, 400); return httpd_resp_sendstr(req, "Credentials too long"); }
  if (!ssid[0])          { setStatus(req, 400); return httpd_resp_sendstr(req, "SSID required"); }

  char eSsid[70], ePass[134], eHost[70], body[384], reply[HTTP_REPLY_CAP];
  jsonEsc(ssid, eSsid, sizeof(eSsid)); jsonEsc(pass, ePass, sizeof(ePass)); jsonEsc(host, eHost, sizeof(eHost));
  const int n = eHost[0]
                    ? snprintf(body, sizeof(body), "{\"action\":\"set\",\"ssid\":\"%s\",\"password\":\"%s\",\"hostname\":\"%s\"}", eSsid, ePass, eHost)
                    : snprintf(body, sizeof(body), "{\"action\":\"set\",\"ssid\":\"%s\",\"password\":\"%s\"}", eSsid, ePass);
  if (n < 0 || static_cast<size_t>(n) >= sucker::SERIAL_LINE_BUF_LEN) {
    setStatus(req, 400); return httpd_resp_sendstr(req, "Credentials too long");
  }
  const int code = dispatchRestSync("wifi", body, reply, sizeof(reply));
  if (code != 200) return sendJson(req, code, reply, false);
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_sendstr(req, kSetupSavedHtml);
}

esp_err_t handleCaptiveRedirect(httpd_req_t* req) {
  if (!net_manager_is_ap_active()) { setStatus(req, 404); return httpd_resp_sendstr(req, "Not Found"); }
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  return httpd_resp_send(req, nullptr, 0);
}

// ------------------------------ WebSocket 角色管理 ------------------------------

struct WsAsyncMsg { int fd; bool closeAfter; size_t len; char data[HTTP_REPLY_CAP]; };

void wsRemoveClient(int fd) {
  if (!g_wsLock || fd < 0) return;
  MutexLock lk(g_wsLock);
  bool changed = false;
  if (g_wsControlFd == fd) { g_wsControlFd = -1; changed = true; }
  for (auto& v : g_wsViews) if (v.fd == fd) { v.fd = -1; changed = true; }
  if (changed) g_wsStateDirty = true;
}

void wsAsyncWorker(void* arg) {
  auto* msg = static_cast<WsAsyncMsg*>(arg);
  if (g_server && msg->fd >= 0) {
    httpd_ws_frame_t frame = {false, false, HTTPD_WS_TYPE_TEXT, reinterpret_cast<uint8_t*>(msg->data), msg->len};
    if (httpd_ws_send_frame_async(g_server, msg->fd, &frame) != ESP_OK) wsRemoveClient(msg->fd);
    if (msg->closeAfter) httpd_sess_trigger_close(g_server, msg->fd);
  }
  free(msg);
}

void wsQueueSend(int fd, const char* line, bool closeAfter) {
  if (!g_server || fd < 0 || !line) return;
  auto* msg = static_cast<WsAsyncMsg*>(malloc(sizeof(WsAsyncMsg)));
  if (!msg) return;
  msg->fd = fd; msg->closeAfter = closeAfter;
  sucker::copyStr(msg->data, sizeof(msg->data), line);
  msg->len = strlen(msg->data);
  if (httpd_queue_work(g_server, wsAsyncWorker, msg) != ESP_OK) free(msg);
}

void wsSendSync(httpd_req_t* req, const char* text) {
  if (!req || !text) return;
  httpd_ws_frame_t frame = {false, false, HTTPD_WS_TYPE_TEXT,
                            reinterpret_cast<uint8_t*>(const_cast<char*>(text)), strlen(text)};
  httpd_ws_send_frame(req, &frame);
}

void onSessionClose(httpd_handle_t, int sockfd) {
  wsRemoveClient(sockfd);
  if (sockfd >= 0) close(sockfd);  // 自定义 close_fn 必须显式 close 防 socket 泄漏
}

esp_err_t handleWs(httpd_req_t* req) {
  const int fd = httpd_req_to_sockfd(req);
  if (req->method == HTTP_GET) {
    bool wantCtrl = false, force = false;
    char query[96] = "", val[16] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
      if (httpd_query_key_value(query, "role", val, sizeof(val)) == ESP_OK && val[0]) {
        if (strcasecmp(val, "control") == 0) wantCtrl = true;
        else if (strcasecmp(val, "view") != 0) {
          wsSendSync(req, "{\"err\":\"invalid_role\",\"detail\":\"role must be 'view' or 'control'\"}");
          return ESP_FAIL;
        }
      }
      if (httpd_query_key_value(query, "force", val, sizeof(val)) == ESP_OK) {
        force = (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0);
      }
    }

    int kickFd = -1;
    bool busy = false;
    {
      MutexLock lk(g_wsLock);
      if (wantCtrl) {
        for (auto& v : g_wsViews) if (v.fd == fd) v.fd = -1;
        if (g_wsControlFd >= 0 && g_wsControlFd != fd) {
          if (!force) busy = true;
          else kickFd = g_wsControlFd;
        }
        if (!busy) { g_wsControlFd = fd; g_wsStateDirty = true; }
      } else {
        bool exists = false, placed = false;
        for (auto& v : g_wsViews) if (v.fd == fd) exists = true;
        if (!exists) {
          for (auto& v : g_wsViews) {
            if (v.fd < 0) { v = {fd, board_now_ms()}; placed = true; break; }
          }
          if (!placed) {
            size_t oldest = 0;
            for (size_t i = 1; i < MAX_WS_VIEWS; ++i) {
              if (static_cast<int32_t>(g_wsViews[i].addedAt - g_wsViews[oldest].addedAt) < 0) oldest = i;
            }
            kickFd = g_wsViews[oldest].fd;
            g_wsViews[oldest] = {fd, board_now_ms()};
          }
          g_wsStateDirty = true;
        }
      }
    }
    if (busy) {
      wsSendSync(req, "{\"err\":\"control_busy\",\"detail\":\"use ?role=control&force=1 to take over\"}");
      return ESP_FAIL;
    }
    if (kickFd >= 0) wsQueueSend(kickFd, wantCtrl ? "{\"ev\":\"control_preempted\"}" : "{\"ev\":\"view_evicted\"}", true);
    wsSendSync(req, wantCtrl ? "{\"ev\":\"welcome\",\"role\":\"control\"}" : "{\"ev\":\"welcome\",\"role\":\"view\"}");
    char stateBuf[HTTP_REPLY_CAP];
    if (dispatchRestSync("status", "{}", stateBuf, sizeof(stateBuf)) == 200) wsSendSync(req, stateBuf);
    return ESP_OK;
  }

  httpd_ws_frame_t pkt = {};
  pkt.type = HTTPD_WS_TYPE_TEXT;
  esp_err_t err = httpd_ws_recv_frame(req, &pkt, 0);
  if (err != ESP_OK) { wsRemoveClient(fd); return err; }
  if (pkt.type == HTTPD_WS_TYPE_CLOSE) { wsRemoveClient(fd); return ESP_OK; }
  if (pkt.len == 0) return ESP_OK;

  if (pkt.len >= sucker::SERIAL_LINE_BUF_LEN) {
    // 非阻塞排空 RX 缓冲防 TCP RST 冲掉错误帧，再发错误帧与 WS Close 1009
    uint8_t discard[128];
    for (int i = 0; i < 16 && recv(fd, discard, sizeof(discard), MSG_DONTWAIT) > 0; ++i) {}
    wsSendSync(req, "{\"err\":\"line_too_long\"}");
    uint8_t closeCode[2] = {0x03, 0xF1};
    httpd_ws_frame_t cf  = {false, false, HTTPD_WS_TYPE_CLOSE, closeCode, sizeof(closeCode)};
    httpd_ws_send_frame(req, &cf);
    wsRemoveClient(fd);
    return ESP_FAIL;
  }

  char payload[sucker::SERIAL_LINE_BUF_LEN];
  pkt.payload = reinterpret_cast<uint8_t*>(payload);
  if ((err = httpd_ws_recv_frame(req, &pkt, pkt.len)) != ESP_OK) { wsRemoveClient(fd); return err; }
  payload[pkt.len] = '\0';

  if (pkt.type == HTTPD_WS_TYPE_TEXT && g_cmdQueue) {
    sucker::AccessRole role = sucker::AccessRole::ViewOnly;
    { MutexLock lk(g_wsLock); if (g_wsControlFd == fd) role = sucker::AccessRole::Full; }
    CmdRequest cmd;
    cmd.source = CmdSource::WebSocket; cmd.role = role; cmd.wsFd = fd;
    sucker::copyStr(cmd.payload, sizeof(cmd.payload), payload);
    if (xQueueSend(g_cmdQueue, &cmd, pdMS_TO_TICKS(50)) != pdTRUE) {
      http_server_ws_send_one(fd, "{\"err\":\"queue_full\"}");
    }
  }
  return ESP_OK;
}

}  // namespace

HttpReplyCtx* http_reply_ctx_create() {
  auto* ctx = static_cast<HttpReplyCtx*>(calloc(1, sizeof(HttpReplyCtx)));
  if (!ctx) return nullptr;
  ctx->sem = xSemaphoreCreateBinaryStatic(&ctx->semMem);
  ctx->httpStatus = 500; ctx->refCount = 2;
  return ctx;
}

void http_reply_ctx_release(HttpReplyCtx* ctx) {
  if (!ctx) return;
  bool shouldFree = false;
  portENTER_CRITICAL(&g_httpCtxMux);
  if (ctx->refCount > 0 && --ctx->refCount == 0) shouldFree = true;
  portEXIT_CRITICAL(&g_httpCtxMux);
  if (shouldFree) { if (ctx->sem) vSemaphoreDelete(ctx->sem); free(ctx); }
}

bool http_server_start(QueueHandle_t cmdQueue) {
  g_cmdQueue = cmdQueue; g_wsLock = xSemaphoreCreateMutex();
  g_wsControlFd = -1; g_wsStateDirty = false;
  for (auto& v : g_wsViews) v.fd = -1;

  httpd_config_t cfg      = HTTPD_DEFAULT_CONFIG();
  cfg.max_uri_handlers    = 14; cfg.max_open_sockets    = 10;
  cfg.lru_purge_enable    = true; cfg.keep_alive_enable = true;
  cfg.keep_alive_idle     = 5;  cfg.keep_alive_interval = 3; cfg.keep_alive_count = 3;
  cfg.uri_match_fn        = httpd_uri_match_wildcard;
  cfg.close_fn            = onSessionClose;
  cfg.stack_size          = 6144;
  if (httpd_start(&g_server, &cfg) != ESP_OK) return false;

  const httpd_uri_t uris[] = {
      {"/", HTTP_GET, handleRootGet, nullptr, false, false, nullptr},
      {"/setup", HTTP_POST, handleSetupPost, nullptr, false, false, nullptr},
      {"/ws", HTTP_GET, handleWs, nullptr, true, false, nullptr},
      {"/api/v1/status", HTTP_GET, handleApiGetStatus, nullptr, false, false, nullptr},
      {"/api/v1/*", HTTP_POST, handleApiPost, nullptr, false, false, nullptr},
      {"/api/v1/*", HTTP_OPTIONS, handleApiOptions, nullptr, false, false, nullptr},
  };
  for (const auto& u : uris) httpd_register_uri_handler(g_server, &u);
  static constexpr const char* kCaptive[] = {"/generate_204", "/hotspot-detect.html", "/connecttest.txt", "/ncsi.txt", "/fwlink"};
  for (const char* p : kCaptive) {
    const httpd_uri_t u = {p, HTTP_GET, handleCaptiveRedirect, nullptr, false, false, nullptr};
    httpd_register_uri_handler(g_server, &u);
  }
  return true;
}

void http_server_ws_send_one(int fd, const char* line) { wsQueueSend(fd, line, false); }

void http_server_ws_broadcast(const char* line) {
  if (!g_server || !g_wsLock || !line) return;
  int fds[MAX_WS_VIEWS + 1]; size_t count = 0;
  {
    MutexLock lk(g_wsLock);
    if (g_wsControlFd >= 0) fds[count++] = g_wsControlFd;
    for (const auto& v : g_wsViews) if (v.fd >= 0) fds[count++] = v.fd;
  }
  for (size_t i = 0; i < count; ++i) wsQueueSend(fds[i], line, false);
}

bool http_server_has_ws_control() { MutexLock lk(g_wsLock); return g_wsLock && g_wsControlFd >= 0; }

uint8_t http_server_ws_view_count() {
  if (!g_wsLock) return 0;
  MutexLock lk(g_wsLock);
  uint8_t n = 0;
  for (const auto& v : g_wsViews) if (v.fd >= 0) ++n;
  return n;
}

bool http_server_consume_ws_dirty() {
  if (!g_wsLock) return false;
  MutexLock lk(g_wsLock);
  const bool d = g_wsStateDirty; g_wsStateDirty = false;
  return d;
}

}  // namespace sucker_app
