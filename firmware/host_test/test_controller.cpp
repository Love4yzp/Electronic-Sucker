#include <math.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "sucker/config.h"
#include "sucker/config_store.h"
#include "sucker/controller.h"
#include "sucker/output_driver.h"
#include "sucker/protocol.h"

namespace {

int g_failed = 0;
int g_passed = 0;

#define ASSERT_TRUE(cond)                                                            \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      fprintf(stderr, "FAIL %s:%d: expected true: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failed;                                                                    \
      return;                                                                        \
    }                                                                                \
  } while (0)

#define ASSERT_FALSE(cond) ASSERT_TRUE(!(cond))

#define ASSERT_EQ_U32(exp, act)                                                        \
  do {                                                                                 \
    const uint32_t _e = (exp);                                                         \
    const uint32_t _a = (act);                                                         \
    if (_e != _a) {                                                                    \
      fprintf(stderr, "FAIL %s:%d: expected %lu, got %lu\n", __FILE__, __LINE__,       \
              static_cast<unsigned long>(_e), static_cast<unsigned long>(_a));         \
      ++g_failed;                                                                      \
      return;                                                                          \
    }                                                                                  \
  } while (0)

#define ASSERT_EQ_INT(exp, act)                                                  \
  do {                                                                           \
    const int _e = (exp);                                                        \
    const int _a = (act);                                                        \
    if (_e != _a) {                                                              \
      fprintf(stderr, "FAIL %s:%d: expected %d, got %d\n", __FILE__, __LINE__,   \
              _e, _a);                                                           \
      ++g_failed;                                                                \
      return;                                                                    \
    }                                                                            \
  } while (0)

#define ASSERT_STR_EQ(exp, act)                                                       \
  do {                                                                                \
    if (strcmp((exp), (act)) != 0) {                                                  \
      fprintf(stderr, "FAIL %s:%d: expected \"%s\", got \"%s\"\n", __FILE__,          \
              __LINE__, (exp), (act));                                                \
      ++g_failed;                                                                     \
      return;                                                                         \
    }                                                                                 \
  } while (0)

#define RUN_TEST(fn)                     \
  do {                                   \
    const int before = g_failed;         \
    fn();                                \
    if (g_failed == before) {            \
      ++g_passed;                        \
      printf("PASS %s\n", #fn);          \
    } else {                             \
      printf("FAIL %s\n", #fn);          \
    }                                    \
  } while (0)

class MockDriver : public sucker::OutputDriver {
public:
  bool            channels[sucker::PCA9685_NUM_CHANNELS] = {};
  sucker::OutMode mode                                   = sucker::OutMode::Servo;
  bool            led                                    = false;
  bool            ready                                  = true;
  int             allOffCalls                            = 0;

  struct WriteOp {
    uint8_t ch;
    bool    on;
  };
  std::vector<WriteOp> ops;

  bool begin() override {
    allOff();
    return ready;
  }

  void setMode(sucker::OutMode m) override { mode = m; }

  void writeChannel(uint8_t ch, bool on) override {
    if (ch < sucker::PCA9685_NUM_CHANNELS) {
      channels[ch] = on;
    }
    ops.push_back({ch, on});
  }

  void allOff() override {
    ++allOffCalls;
    for (uint8_t i = 0; i < sucker::PCA9685_NUM_CHANNELS; ++i) {
      channels[i] = false;
    }
  }

  void setStatusLed(bool on) override { led = on; }
  bool isReady() const override { return ready; }
};

class MockConfigStore : public sucker::ConfigStore {
public:
  bool                    hasData   = false;
  sucker::PersistedConfig stored;
  int                     saveCalls = 0;

  bool load(sucker::PersistedConfig& out) override {
    if (!hasData) return false;
    out = stored;
    return true;
  }

  bool save(const sucker::PersistedConfig& cfg) override {
    ++saveCalls;
    stored  = cfg;
    hasData = true;
    return true;
  }
};

struct LineCapture {
  std::vector<std::string> lines;

  static void write(const char* line, void* ctx) {
    static_cast<LineCapture*>(ctx)->lines.emplace_back(line);
  }

  bool hasSubstring(const char* sub) const {
    for (const auto& l : lines) {
      if (l.find(sub) != std::string::npos) return true;
    }
    return false;
  }

  void clear() { lines.clear(); }
};

struct MockWifi {
  int                 calls = 0;
  sucker::WifiCommand lastCmd;
  bool                accept = true;

  static bool handle(const sucker::WifiCommand& cmd, char* errBuf, size_t errCap, void* ctx) {
    auto* self    = static_cast<MockWifi*>(ctx);
    ++self->calls;
    self->lastCmd = cmd;
    if (!self->accept && errBuf && errCap > 0) {
      snprintf(errBuf, errCap, "mock rejected");
    }
    return self->accept;
  }
};

void test_boot_turns_all_channels_off() {
  MockDriver drv;
  drv.channels[0]  = true;
  drv.channels[15] = true;
  sucker::Controller ctrl(drv);

  ASSERT_TRUE(ctrl.begin(100));
  ASSERT_TRUE(drv.allOffCalls >= 1);
  for (uint8_t i = 0; i < sucker::PCA9685_NUM_CHANNELS; ++i) {
    ASSERT_FALSE(drv.channels[i]);
  }
  ASSERT_FALSE(ctrl.anyOutputActive());
}

void test_boot_loads_nvs_and_clamps_watchdog() {
  MockDriver drv;
  MockConfigStore store;
  store.hasData           = true;
  store.stored.pickMs     = 2500;
  store.stored.dropMs     = 900;
  store.stored.watchdogMs = 1200;  // 故意低于安全下限 6000
  store.stored.mode       = sucker::OutMode::Digital;

  sucker::Controller ctrl(drv, &store);
  ASSERT_TRUE(ctrl.begin(50));
  ASSERT_EQ_U32(2500, ctrl.pickMs());
  ASSERT_EQ_U32(900, ctrl.dropMs());
  ASSERT_EQ_U32(sucker::MIN_WATCHDOG_MS, ctrl.watchdogMs());
  ASSERT_EQ_INT(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(drv.mode));
}

void test_zone_independent_pick_drop_and_interlock() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);

  // 先全区放气，让两路电磁阀都开
  ASSERT_TRUE(ctrl.drop(sucker::ZONE_MASK_ALL, 800, true, 100));
  ASSERT_TRUE(ctrl.valveOn(0));
  ASSERT_TRUE(ctrl.valveOn(1));

  // 仅吸取 Zone 1（bit 0）：Zone 1 必须先关阀再开泵，且 Zone 2 保持原放气态不受影响
  drv.ops.clear();
  ASSERT_TRUE(ctrl.pick(0x01, 500, true, 200));
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_FALSE(ctrl.valveOn(0));
  ASSERT_FALSE(ctrl.pumpOn(1));
  ASSERT_TRUE(ctrl.valveOn(1));
  ASSERT_TRUE(drv.led);

  int firstPump0On = -1;
  int lastValve0Off = -1;
  for (size_t i = 0; i < drv.ops.size(); ++i) {
    if (drv.ops[i].ch == sucker::CH_PUMP[0] && drv.ops[i].on && firstPump0On < 0) {
      firstPump0On = static_cast<int>(i);
    }
    if (drv.ops[i].ch == sucker::CH_VALVE[0] && !drv.ops[i].on) {
      lastValve0Off = static_cast<int>(i);
    }
  }
  ASSERT_TRUE(lastValve0Off >= 0);
  ASSERT_TRUE(firstPump0On >= 0);
  ASSERT_TRUE(lastValve0Off < firstPump0On);

  // t=700ms：Zone 1 定时 500ms 到期停泵；Zone 2 放气(100+800=900)仍应保持开启
  auto r1 = ctrl.tick(700);
  ASSERT_TRUE(r1.stateChanged);
  ASSERT_FALSE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.valveOn(1));
  ASSERT_FALSE(drv.led);

  // t=900ms：Zone 2 放气脉冲到期关闭
  auto r2 = ctrl.tick(900);
  ASSERT_TRUE(r2.stateChanged);
  ASSERT_FALSE(ctrl.valveOn(1));
  ASSERT_FALSE(ctrl.anyOutputActive());

  // 非法空掩码必须拒绝
  ASSERT_FALSE(ctrl.pick(0, 0, true, 1000));
  ASSERT_FALSE(ctrl.drop(0, 800, true, 1000));
}

void test_pick_ms_omitted_vs_explicit_zero() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.setPickMs(3000);  // NVS 默认设为 3 秒自动关

  // 1) 省略 ms (hasMs=false)：应使用默认 3000ms
  ctrl.pick(0x01, 0, false, 100);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ctrl.tick(3099);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ctrl.tick(3100);
  ASSERT_FALSE(ctrl.pumpOn(0));

  // 2) 显式传 ms=0 (hasMs=true)：即使默认是 3000ms，也必须强制持续保持
  ctrl.pick(0x01, 0, true, 4000);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ctrl.tick(7500);  // 超过 3000ms 但未超看门狗 15000ms
  ASSERT_TRUE(ctrl.pumpOn(0));
}

void test_watchdog_never_misfires_when_now_behind_last_cmd() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);
  ctrl.pick(sucker::ZONE_MASK_ALL, 0, true, 1000);

  auto r = ctrl.tick(999);
  ASSERT_FALSE(r.watchdogTriggered);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.pumpOn(1));
}

void test_watchdog_triggers_after_timeout_and_handles_rollover() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);

  const uint32_t start = 0xFFFFF000U;
  ctrl.pick(0x02, 0, true, start);

  auto r1 = ctrl.tick(static_cast<uint32_t>(start + 6000U));
  ASSERT_FALSE(r1.watchdogTriggered);
  ASSERT_TRUE(ctrl.pumpOn(1));

  auto r2 = ctrl.tick(static_cast<uint32_t>(start + 6001U));
  ASSERT_TRUE(r2.watchdogTriggered);
  ASSERT_FALSE(ctrl.anyOutputActive());
}

void test_status_and_invalid_input_never_feed_watchdog() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture reply;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast);

  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);

  // t=1000 启动吸取
  proto.handleLine("{\"id\":1,\"cmd\":\"pick\",\"ch\":1,\"ms\":0}", 1000, LineCapture::write, &reply);
  ASSERT_TRUE(ctrl.pumpOn(0));

  // 在 2000~7000ms 间不断发只读查询、畸形 JSON、未知命令、非法通道 —— 全部绝不能喂狗！
  proto.handleLine("{\"cmd\":\"status\"}", 2500, LineCapture::write, &reply);
  proto.handleLine("STATUS", 3500, LineCapture::write, &reply);
  proto.handleRest("status", "", 4500, LineCapture::write, &reply);
  proto.handleLine("{bad json", 5000, LineCapture::write, &reply);
  proto.handleLine("NOISE_GARBAGE", 5500, LineCapture::write, &reply);
  proto.handleLine("{\"cmd\":\"pick\",\"ch\":9}", 6000, LineCapture::write, &reply);

  // t=7001ms（距 t=1000 刚好超过 6000ms）看门狗必须准时触发！
  auto r = ctrl.tick(7001);
  ASSERT_TRUE(r.watchdogTriggered);
  ASSERT_FALSE(ctrl.anyOutputActive());

  // 对照：显式 ping 可以正常续命
  proto.handleLine("{\"cmd\":\"pick\",\"ch\":2,\"ms\":0}", 10000, LineCapture::write, &reply);
  proto.handleLine("{\"cmd\":\"ping\"}", 14000, LineCapture::write, &reply);
  auto r2 = ctrl.tick(18000);  // 距 ping 仅 4000ms，不触发
  ASSERT_FALSE(r2.watchdogTriggered);
  ASSERT_TRUE(ctrl.pumpOn(1));
}

void test_single_channel_test_isolated_and_clamped() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture reply;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast);

  ctrl.begin(0);
  ctrl.pick(sucker::ZONE_MASK_ALL, 0, true, 100);

  const uint32_t actual = ctrl.testChannel(0, 1, 99999, 200);  // P2 超限
  ASSERT_EQ_U32(sucker::TEST_MAX_MS, actual);
  ASSERT_FALSE(ctrl.anyPumpOn());
  ASSERT_FALSE(drv.channels[sucker::CH_PUMP[0]]);
  ASSERT_TRUE(drv.channels[sucker::CH_PUMP[1]]);

  // state JSON 中 pump 数组为 [0,0]，由 "test":"P2" 明确标识
  char stateBuf[512];
  proto.formatStateJson(stateBuf, sizeof(stateBuf), 250);
  ASSERT_TRUE(strstr(stateBuf, "\"pump\":[0,0]") != nullptr);
  ASSERT_TRUE(strstr(stateBuf, "\"test\":\"P2\"") != nullptr);

  auto r = ctrl.tick(200 + sucker::TEST_MAX_MS);
  ASSERT_TRUE(r.stateChanged);
  ASSERT_FALSE(ctrl.testActive());
  ASSERT_FALSE(drv.channels[sucker::CH_PUMP[1]]);
}

void test_nvs_dirty_check_avoids_redundant_writes() {
  MockDriver drv;
  MockConfigStore store;
  sucker::Controller ctrl(drv, &store);
  ctrl.begin(0);

  // 初次写入不同值 -> saveCalls = 1
  sucker::ConfigPatch p1;
  p1.hasDropMs = true;
  p1.dropMs    = 950;
  ctrl.applyConfig(p1, 100);
  ASSERT_EQ_INT(1, store.saveCalls);

  // 重复写入相同值 -> 脏检查拦截，saveCalls 仍为 1
  ctrl.applyConfig(p1, 200);
  ASSERT_EQ_INT(1, store.saveCalls);

  // 再改另一个字段 -> saveCalls = 2
  sucker::ConfigPatch p2;
  p2.hasWatchdogMs = true;
  p2.watchdogMs    = 2000;  // 钳位至 6000
  ctrl.applyConfig(p2, 300);
  ASSERT_EQ_U32(6000, ctrl.watchdogMs());
  ASSERT_EQ_INT(2, store.saveCalls);
}

void test_protocol_unicast_ack_vs_broadcast_state() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture replyA;
  LineCapture replyB;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast);
  proto.setDeviceId("sucker-a1b2");
  proto.setBoardName("XIAO-ESP32S3");

  ctrl.begin(0);
  bcast.clear();

  // 通道 A 发带整数 id 的 pick -> ACK 只到 replyA，state 广播到 bcast，replyB 无输出
  proto.handleLine("{\"id\":42,\"cmd\":\"pick\",\"ch\":1}", 100, LineCapture::write, &replyA);
  ASSERT_EQ_U32(1, static_cast<uint32_t>(replyA.lines.size()));
  ASSERT_STR_EQ("{\"id\":42,\"ok\":\"pick\",\"ch\":1}", replyA.lines[0].c_str());
  ASSERT_EQ_U32(0, static_cast<uint32_t>(replyB.lines.size()));
  ASSERT_TRUE(bcast.hasSubstring("\"ev\":\"state\""));
  ASSERT_TRUE(bcast.hasSubstring("\"pump\":[1,0]"));

  // 通道 B 发带字符串 id 的 status -> 仅单播到 replyB，不广播
  bcast.clear();
  proto.handleLine("{\"id\":\"req-9\",\"cmd\":\"status\"}", 120, LineCapture::write, &replyB);
  ASSERT_EQ_U32(1, static_cast<uint32_t>(replyB.lines.size()));
  ASSERT_TRUE(replyB.hasSubstring("\"device_id\":\"sucker-a1b2\""));
  ASSERT_EQ_U32(0, static_cast<uint32_t>(bcast.lines.size()));
}

void test_protocol_json_rest_text_and_escaping() {
  MockDriver drv;
  MockConfigStore store;
  sucker::Controller ctrl(drv, &store);
  LineCapture bcast;
  LineCapture reply;
  MockWifi wifi;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast, MockWifi::handle, &wifi);
  ctrl.begin(0);

  // 1) REST POST /api/v1/pick (body 可空)
  int code = proto.handleRest("pick", "", 100, LineCapture::write, &reply);
  ASSERT_EQ_INT(200, code);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.pumpOn(1));

  // 2) REST POST /api/v1/drop {"ch":2,"ms":600}
  reply.clear();
  code = proto.handleRest("drop", "{\"ch\":2,\"ms\":600}", 200, LineCapture::write, &reply);
  ASSERT_EQ_INT(200, code);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_FALSE(ctrl.pumpOn(1));
  ASSERT_TRUE(ctrl.valveOn(1));

  // 3) 文本简写 PICK2 / DROP1 / WIFI
  reply.clear();
  proto.handleLine("PICK2 0", 300, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("{\"ok\":\"pick\"}"));
  ASSERT_TRUE(ctrl.pumpOn(1));

  reply.clear();
  proto.handleLine("WIFI MyNet pass1234", 350, LineCapture::write, &reply);
  ASSERT_EQ_INT(1, wifi.calls);
  ASSERT_EQ_INT(static_cast<int>(sucker::WifiAction::Set), static_cast<int>(wifi.lastCmd.action));
  ASSERT_STR_EQ("MyNet", wifi.lastCmd.ssid);
  ASSERT_STR_EQ("pass1234", wifi.lastCmd.password);

  reply.clear();
  proto.handleLine("WIFI RESET", 360, LineCapture::write, &reply);
  ASSERT_EQ_INT(2, wifi.calls);
  ASSERT_EQ_INT(static_cast<int>(sucker::WifiAction::Reset), static_cast<int>(wifi.lastCmd.action));

  // 4) 拒绝非法参数：负数、浮点、尾随逗号
  reply.clear();
  code = proto.handleRest("pick", "{\"ms\":-10}", 400, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));

  reply.clear();
  code = proto.handleRest("pick", "{\"ch\":1,}", 410, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_json\""));

  // 5) SSID 含引号与反斜杠时，序列化必须安全转义
  sucker::NetStatus net;
  snprintf(net.mode, sizeof(net.mode), "sta");
  snprintf(net.ssid, sizeof(net.ssid), "Lab\"A\\B");
  snprintf(net.ip, sizeof(net.ip), "192.168.1.50");
  net.hasRssi   = true;
  net.rssi      = -52;
  net.wsClients = 2;
  proto.setNetStatus(net);

  char stateBuf[512];
  proto.formatStateJson(stateBuf, sizeof(stateBuf), 500);
  ASSERT_TRUE(strstr(stateBuf, "\"ssid\":\"Lab\\\"A\\\\B\"") != nullptr);
  ASSERT_TRUE(strstr(stateBuf, "\"rssi\":-52") != nullptr);
  ASSERT_TRUE(strstr(stateBuf, "\"ws_clients\":2") != nullptr);
}

void test_sensor_fields_reserved_in_state_json() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast);
  ctrl.begin(0);

  char stateBuf[512];
  proto.formatStateJson(stateBuf, sizeof(stateBuf), 10);
  ASSERT_TRUE(strstr(stateBuf, "\"sensor\":{\"present\":false,\"vacuum_kpa\":null,\"gripped\":null}") != nullptr);

  sucker::VacuumReading vac;
  vac.present    = true;
  vac.hasVacuum  = true;
  vac.vacuumKpa  = -54.2f;
  vac.hasGripped = true;
  vac.gripped    = true;
  ctrl.setVacuumReading(vac);

  proto.formatStateJson(stateBuf, sizeof(stateBuf), 20);
  ASSERT_TRUE(strstr(stateBuf, "\"sensor\":{\"present\":true,\"vacuum_kpa\":-54.2,\"gripped\":true}") != nullptr);
}

void test_pca9685_prescale_calculation() {
  ASSERT_EQ_U32(121, sucker::calcPca9685Prescale(25000000UL, 50.0f));
  ASSERT_EQ_U32(131, sucker::calcPca9685Prescale(27000000UL, 50.0f));
  ASSERT_EQ_U32(3, sucker::calcPca9685Prescale(25000000UL, 5000.0f));
  ASSERT_EQ_U32(255, sucker::calcPca9685Prescale(25000000UL, 1.0f));
  ASSERT_EQ_U32(255, sucker::calcPca9685Prescale(25000000UL, 0.0f));
}

}  // namespace

int main() {
  RUN_TEST(test_boot_turns_all_channels_off);
  RUN_TEST(test_boot_loads_nvs_and_clamps_watchdog);
  RUN_TEST(test_zone_independent_pick_drop_and_interlock);
  RUN_TEST(test_pick_ms_omitted_vs_explicit_zero);
  RUN_TEST(test_watchdog_never_misfires_when_now_behind_last_cmd);
  RUN_TEST(test_watchdog_triggers_after_timeout_and_handles_rollover);
  RUN_TEST(test_status_and_invalid_input_never_feed_watchdog);
  RUN_TEST(test_single_channel_test_isolated_and_clamped);
  RUN_TEST(test_nvs_dirty_check_avoids_redundant_writes);
  RUN_TEST(test_protocol_unicast_ack_vs_broadcast_state);
  RUN_TEST(test_protocol_json_rest_text_and_escaping);
  RUN_TEST(test_sensor_fields_reserved_in_state_json);
  RUN_TEST(test_pca9685_prescale_calculation);

  printf("\nSummary: %d passed, %d failed\n", g_passed, g_failed);
  return (g_failed == 0) ? 0 : 1;
}
