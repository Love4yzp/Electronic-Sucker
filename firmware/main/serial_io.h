#pragma once

#include "command_bus.h"

namespace sucker_app {

// 初始化 USB Serial/JTAG 与可选 UART1（D6/D7，RX 开启内部上拉），启动读任务向 cmdQueue 投递命令
void serial_io_init(QueueHandle_t cmdQueue);

// 单播向指定串口通道写一行（自动补 \r\n，USB 固定 10 ms 写超时防拔线阻塞）
void serial_io_write_line(CmdSource source, const char* line);

// 向 USB 与 UART1 广播一行事件
void serial_io_broadcast_line(const char* line);

}  // namespace sucker_app
