#pragma once

namespace sucker_app {

// 仅在 AP 配网模式下启动轻量 UDP:53 Captive Portal DNS（把所有域名解析到 192.168.4.1）。
// 收敛回纯 STA 模式时调用 stop 立即释放 socket 与任务内存。
void captive_dns_start();
void captive_dns_stop();

}  // namespace sucker_app
