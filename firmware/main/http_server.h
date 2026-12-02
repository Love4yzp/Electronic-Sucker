#pragma once

#include <stdint.h>

#include "command_bus.h"

namespace sucker_app {

// 启动原生 esp_http_server（/api/v1/* + /ws + AP 态极简 1KB 配网表单）
bool http_server_start(QueueHandle_t cmdQueue);

// 单播向指定 WebSocket 客户端发送单行 JSON（供 Control Task 回包）
void http_server_ws_send_one(int fd, const char* line);

// 向所有已连接 WebSocket 客户端广播事件（state / watchdog / wifi_reset）
void http_server_ws_broadcast(const char* line);

// 当前活跃 WebSocket 连接数
uint8_t http_server_ws_client_count();

}  // namespace sucker_app
