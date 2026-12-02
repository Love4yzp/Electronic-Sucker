#pragma once

#include <stddef.h>
#include <stdint.h>

#include "nvs_store.h"
#include "sucker/protocol.h"

namespace sucker_app {

// 初始化 Wi-Fi / LwIP / 事件循环并根据 NVS 凭证进入 STA 或 AP 配网态（完全非阻塞）
bool net_manager_init(NvsStore* store);

// 在 Control Task 周期轮询：处理 STA 10s 超时回落 AP+STA、空闲时 30s 重连、以及连上后空闲收敛回纯 STA。
// 返回 true 表示网络状态快照有变更（可触发 state 广播）。
bool net_manager_poll(uint32_t nowMs, bool outputsActive);

// 响应协议层 WIFI 命令（非阻塞：写入 NVS 并异步切网或清空进 AP）
bool net_manager_apply_command(const sucker::WifiCommand& cmd, char* errBuf, size_t errCap);

// 硬件 BOOT 键长按触发：清空 NVS Wi-Fi 凭证并立刻进入 AP 配网态
void net_manager_reset_wifi();

// 当前是否处于 AP / AP+STA 配网模式（供 HTTP GET / 决定返回配网表单还是 API 索引 JSON）
bool net_manager_is_ap_active();

// 导出当前网络状态快照
void net_manager_get_status(sucker::NetStatus& out, bool wsControl, uint8_t wsViews);

}  // namespace sucker_app
