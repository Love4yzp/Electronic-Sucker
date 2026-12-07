#include "app.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/task.h"
#include "sdkconfig.h"

namespace sucker_app {
namespace {

QueueHandle_t     g_cmdQueue  = nullptr;
SemaphoreHandle_t g_usbTxLock = nullptr;
bool              g_usbReady  = false;
#if CONFIG_SUCKER_UART_ENABLE
SemaphoreHandle_t g_uartTxLock = nullptr;
bool              g_uartReady  = false;
#endif

constexpr TickType_t USB_TX_TIMEOUT = pdMS_TO_TICKS(10);

void readerTask(void* arg) {
  const auto src = static_cast<CmdSource>(reinterpret_cast<uintptr_t>(arg));
  char     buf[sucker::SERIAL_LINE_BUF_LEN] = "";
  uint16_t len = 0;
  bool     overflow = false;
  uint8_t  chunk[64];

  for (;;) {
    int n = 0;
    if (src == CmdSource::Usb) {
      n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(50));
    }
#if CONFIG_SUCKER_UART_ENABLE
    else {
      n = uart_read_bytes(UART_NUM_1, chunk, sizeof(chunk), pdMS_TO_TICKS(50));
    }
#endif
    for (int i = 0; i < n; ++i) {
      const char c = static_cast<char>(chunk[i]);
      if (c == '\r') continue;
      if (c == '\n') {
        if (overflow) {
          overflow = false; len = 0;
          serial_io_write_line(src, "{\"err\":\"line_too_long\"}");
          continue;
        }
        if (len > 0 && g_cmdQueue) {
          buf[len] = '\0';
          CmdRequest req;
          req.source = src;
          sucker::copyStr(req.payload, sizeof(req.payload), buf);
          if (xQueueSend(g_cmdQueue, &req, pdMS_TO_TICKS(50)) != pdTRUE) {
            serial_io_write_line(src, "{\"err\":\"queue_full\"}");
          }
        }
        len = 0;
      } else if (!overflow) {
        if (len < sizeof(buf) - 1) buf[len++] = c;
        else { overflow = true; len = 0; }
      }
    }
  }
}

void writeUsb(const char* line) {
  if (!g_usbReady || !line) return;
  const size_t len = strlen(line);
  if (xSemaphoreTake(g_usbTxLock, USB_TX_TIMEOUT) == pdTRUE) {
    if (len) usb_serial_jtag_write_bytes(line, len, USB_TX_TIMEOUT);
    usb_serial_jtag_write_bytes("\r\n", 2, USB_TX_TIMEOUT);
    xSemaphoreGive(g_usbTxLock);
  }
}

#if CONFIG_SUCKER_UART_ENABLE
void writeUart(const char* line) {
  if (!g_uartReady || !line) return;
  const size_t len = strlen(line);
  if (xSemaphoreTake(g_uartTxLock, pdMS_TO_TICKS(20)) == pdTRUE) {
    if (len) uart_write_bytes(UART_NUM_1, line, len);
    uart_write_bytes(UART_NUM_1, "\r\n", 2);
    xSemaphoreGive(g_uartTxLock);
  }
}
#endif

}  // namespace

void serial_io_init(QueueHandle_t cmdQueue) {
  g_cmdQueue  = cmdQueue;
  g_usbTxLock = xSemaphoreCreateMutex();
  usb_serial_jtag_driver_config_t usbCfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
  usbCfg.rx_buffer_size = 1024;
  usbCfg.tx_buffer_size = 1024;
  if (usb_serial_jtag_driver_install(&usbCfg) == ESP_OK) {
    g_usbReady = true;
    xTaskCreate(readerTask, "usb_rx", 3072, reinterpret_cast<void*>(static_cast<uintptr_t>(CmdSource::Usb)), 5, nullptr);
  }

#if CONFIG_SUCKER_UART_ENABLE
  g_uartTxLock = xSemaphoreCreateMutex();
  uart_config_t cfg = {};
  cfg.baud_rate  = CONFIG_SUCKER_UART_BAUD;
  cfg.data_bits  = UART_DATA_8_BITS;
  cfg.parity     = UART_PARITY_DISABLE;
  cfg.stop_bits  = UART_STOP_BITS_1;
  cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
  cfg.source_clk = UART_SCLK_DEFAULT;
  if (uart_driver_install(UART_NUM_1, 1024, 512, 0, nullptr, 0) == ESP_OK &&
      uart_param_config(UART_NUM_1, &cfg) == ESP_OK &&
      uart_set_pin(UART_NUM_1, CONFIG_SUCKER_UART_TX_GPIO, CONFIG_SUCKER_UART_RX_GPIO,
                   UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) == ESP_OK) {
    gpio_set_pull_mode(static_cast<gpio_num_t>(CONFIG_SUCKER_UART_RX_GPIO), GPIO_PULLUP_ONLY);
    g_uartReady = true;
    xTaskCreate(readerTask, "uart1_rx", 3072, reinterpret_cast<void*>(static_cast<uintptr_t>(CmdSource::Uart1)), 5, nullptr);
  }
#endif
}

void serial_io_write_line(CmdSource source, const char* line) {
  if (source == CmdSource::Usb) writeUsb(line);
#if CONFIG_SUCKER_UART_ENABLE
  else if (source == CmdSource::Uart1) writeUart(line);
#endif
}

void serial_io_broadcast_line(const char* line) {
  writeUsb(line);
#if CONFIG_SUCKER_UART_ENABLE
  writeUart(line);
#endif
}

}  // namespace sucker_app
