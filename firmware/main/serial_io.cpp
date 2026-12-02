#include "serial_io.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/semphr.h"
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

constexpr TickType_t USB_TX_TIMEOUT_TICKS = pdMS_TO_TICKS(10);

struct LineAccumulator {
  char     buf[sucker::SERIAL_LINE_BUF_LEN] = "";
  uint16_t len                              = 0;
  bool     overflowing                      = false;

  void feed(uint8_t byte, CmdSource src) {
    const char c = static_cast<char>(byte);
    if (c == '\r') return;

    if (c == '\n') {
      if (overflowing) {
        overflowing = false;
        len         = 0;
        serial_io_write_line(src, "{\"err\":\"line_too_long\"}");
        return;
      }
      if (len > 0 && g_cmdQueue != nullptr) {
        buf[len] = '\0';
        CmdRequest req;
        req.source = src;
        req.isRest = false;
        strncpy(req.payload, buf, sizeof(req.payload) - 1);
        req.payload[sizeof(req.payload) - 1] = '\0';
        if (xQueueSend(g_cmdQueue, &req, pdMS_TO_TICKS(50)) != pdTRUE) {
          serial_io_write_line(src, "{\"err\":\"queue_full\"}");
        }
      }
      len = 0;
      return;
    }

    if (overflowing) {
      // 丢弃溢出行的剩余字节直到换行，防止截断尾巴污染下一条命令
      return;
    }

    if (len < sizeof(buf) - 1) {
      buf[len++] = c;
    } else {
      overflowing = true;
      len         = 0;
    }
  }
};

void usbWriteRaw(const char* line) {
  if (!g_usbReady || !line) return;
  const size_t len = strlen(line);
  if (xSemaphoreTake(g_usbTxLock, USB_TX_TIMEOUT_TICKS) == pdTRUE) {
    if (len > 0) {
      usb_serial_jtag_write_bytes(line, len, USB_TX_TIMEOUT_TICKS);
    }
    usb_serial_jtag_write_bytes("\r\n", 2, USB_TX_TIMEOUT_TICKS);
    xSemaphoreGive(g_usbTxLock);
  }
}

#if CONFIG_SUCKER_UART_ENABLE
void uartWriteRaw(const char* line) {
  if (!g_uartReady || !line) return;
  const size_t len = strlen(line);
  if (xSemaphoreTake(g_uartTxLock, pdMS_TO_TICKS(20)) == pdTRUE) {
    if (len > 0) {
      uart_write_bytes(UART_NUM_1, line, len);
    }
    uart_write_bytes(UART_NUM_1, "\r\n", 2);
    xSemaphoreGive(g_uartTxLock);
  }
}
#endif

void usbReaderTask(void*) {
  LineAccumulator acc;
  uint8_t chunk[64];
  for (;;) {
    const int n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(50));
    for (int i = 0; i < n; ++i) {
      acc.feed(chunk[i], CmdSource::Usb);
    }
  }
}

#if CONFIG_SUCKER_UART_ENABLE
void uartReaderTask(void*) {
  LineAccumulator acc;
  uint8_t chunk[64];
  for (;;) {
    const int n = uart_read_bytes(UART_NUM_1, chunk, sizeof(chunk), pdMS_TO_TICKS(50));
    for (int i = 0; i < n; ++i) {
      acc.feed(chunk[i], CmdSource::Uart1);
    }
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
    xTaskCreate(usbReaderTask, "usb_rx", 3072, nullptr, 5, nullptr);
  }

#if CONFIG_SUCKER_UART_ENABLE
  g_uartTxLock = xSemaphoreCreateMutex();

  uart_config_t uartCfg = {};
  uartCfg.baud_rate           = CONFIG_SUCKER_UART_BAUD;
  uartCfg.data_bits           = UART_DATA_8_BITS;
  uartCfg.parity              = UART_PARITY_DISABLE;
  uartCfg.stop_bits           = UART_STOP_BITS_1;
  uartCfg.flow_ctrl           = UART_HW_FLOWCTRL_DISABLE;
  uartCfg.source_clk          = UART_SCLK_DEFAULT;

  if (uart_driver_install(UART_NUM_1, 1024, 512, 0, nullptr, 0) == ESP_OK &&
      uart_param_config(UART_NUM_1, &uartCfg) == ESP_OK &&
      uart_set_pin(UART_NUM_1,
                   CONFIG_SUCKER_UART_TX_GPIO,
                   CONFIG_SUCKER_UART_RX_GPIO,
                   UART_PIN_NO_CHANGE,
                   UART_PIN_NO_CHANGE) == ESP_OK) {
    // 强制开启 RX 内部上拉，防止 D7 悬空时受电磁阀 EMI 干扰灌入杂波
    gpio_set_pull_mode(static_cast<gpio_num_t>(CONFIG_SUCKER_UART_RX_GPIO), GPIO_PULLUP_ONLY);
    g_uartReady = true;
    xTaskCreate(uartReaderTask, "uart1_rx", 3072, nullptr, 5, nullptr);
  }
#endif
}

void serial_io_write_line(CmdSource source, const char* line) {
  if (source == CmdSource::Usb) {
    usbWriteRaw(line);
  }
#if CONFIG_SUCKER_UART_ENABLE
  else if (source == CmdSource::Uart1) {
    uartWriteRaw(line);
  }
#endif
}

void serial_io_broadcast_line(const char* line) {
  usbWriteRaw(line);
#if CONFIG_SUCKER_UART_ENABLE
  uartWriteRaw(line);
#endif
}

}  // namespace sucker_app
