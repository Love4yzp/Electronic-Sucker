#include "captive_dns.h"

#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

namespace sucker_app {
namespace {

volatile bool g_running    = false;
volatile bool g_taskActive = false;
int           g_sock       = -1;

// 极简 DNS A 记录应答：把请求包原样回填，附加一个指向 192.168.4.1 的回答段
int buildDnsReply(const uint8_t* req, int reqLen, uint8_t* resp, int respCap) {
  if (reqLen < 12 || reqLen + 16 > respCap) return 0;

  // 只处理标准查询（QR == 0）
  if ((req[2] & 0x80U) != 0) return 0;

  // 定位 Question 段结尾
  int pos = 12;
  while (pos < reqLen && req[pos] != 0) {
    const uint8_t labelLen = req[pos];
    if ((labelLen & 0xC0U) != 0) return 0;
    pos += 1 + labelLen;
  }
  if (pos + 5 > reqLen) return 0;  // 0 terminator + QTYPE(2) + QCLASS(2)
  const int queryEnd = pos + 5;
  if (queryEnd + 16 > respCap) return 0;

  memcpy(resp, req, static_cast<size_t>(queryEnd));
  resp[2] = 0x81;  // QR=1, RD=1
  resp[3] = 0x80;  // RA=1, RCODE=0
  resp[4] = 0x00;
  resp[5] = 0x01;  // QDCOUNT = 1
  resp[6] = 0x00;
  resp[7] = 0x01;  // ANCOUNT = 1
  resp[8] = 0x00;
  resp[9] = 0x00;
  resp[10] = 0x00;
  resp[11] = 0x00;

  // Answer: 指针压缩 0xC00C -> QNAME, TYPE=A(1), CLASS=IN(1), TTL=30s, RDLEN=4, IP=192.168.4.1
  uint8_t* ans = resp + queryEnd;
  ans[0]  = 0xC0;
  ans[1]  = 0x0C;
  ans[2]  = 0x00;
  ans[3]  = 0x01;
  ans[4]  = 0x00;
  ans[5]  = 0x01;
  ans[6]  = 0x00;
  ans[7]  = 0x00;
  ans[8]  = 0x00;
  ans[9]  = 0x1E;
  ans[10] = 0x00;
  ans[11] = 0x04;
  ans[12] = 192;
  ans[13] = 168;
  ans[14] = 4;
  ans[15] = 1;
  return queryEnd + 16;
}

void dnsTask(void*) {
  int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) {
    g_running    = false;
    g_taskActive = false;
    vTaskDelete(nullptr);
    return;
  }

  int reuse = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  struct timeval tv = {};
  tv.tv_usec        = 200000;  // 200 ms 超时，确保 stop 时迅速退出
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  struct sockaddr_in addr = {};
  addr.sin_family         = AF_INET;
  addr.sin_port           = htons(53);
  addr.sin_addr.s_addr    = htonl(INADDR_ANY);
  if (bind(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
    close(s);
    g_running    = false;
    g_taskActive = false;
    vTaskDelete(nullptr);
    return;
  }
  g_sock = s;

  uint8_t rxBuf[256];
  uint8_t txBuf[280];
  while (g_running) {
    struct sockaddr_in peer = {};
    socklen_t peerLen       = sizeof(peer);
    const int n = recvfrom(s, rxBuf, sizeof(rxBuf), 0,
                           reinterpret_cast<struct sockaddr*>(&peer), &peerLen);
    if (n > 0) {
      const int outLen = buildDnsReply(rxBuf, n, txBuf, sizeof(txBuf));
      if (outLen > 0) {
        sendto(s, txBuf, static_cast<size_t>(outLen), 0,
               reinterpret_cast<struct sockaddr*>(&peer), peerLen);
      }
    }
  }

  close(s);
  g_sock       = -1;
  g_taskActive = false;
  vTaskDelete(nullptr);
}

}  // namespace

void captive_dns_start() {
  if (g_running || g_taskActive) return;
  g_running    = true;
  g_taskActive = true;
  if (xTaskCreate(dnsTask, "captive_dns", 3072, nullptr, 3, nullptr) != pdPASS) {
    g_running    = false;
    g_taskActive = false;
  }
}

void captive_dns_stop() {
  if (!g_running && !g_taskActive) return;
  g_running = false;
  // 等待任务最多 400 ms 优雅释放 socket
  for (int i = 0; i < 20 && g_taskActive; ++i) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

}  // namespace sucker_app
