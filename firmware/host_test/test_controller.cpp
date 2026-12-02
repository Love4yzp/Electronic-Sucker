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

  struct EventLog {
    enum class Kind { AllOff, SetMode, Write } kind;
    uint8_t         ch   = 0;
    bool            on   = false;
    sucker::OutMode mode = sucker::OutMode::Servo;
  };
  std::vector<EventLog> events;

  struct WriteOp {
    uint8_t ch;
    bool    on;
  };
  std::vector<WriteOp> ops;

  bool begin() override {
    allOff();
    return ready;
  }

  void setMode(sucker::OutMode m) override {
    mode = m;
    events.push_back({EventLog::Kind::SetMode, 0, false, m});
  }

  void writeChannel(uint8_t ch, bool on) override {
    if (ch < sucker::PCA9685_NUM_CHANNELS) {
      channels[ch] = on;
    }
    ops.push_back({ch, on});
    events.push_back({EventLog::Kind::Write, ch, on, mode});
  }

  void allOff() override {
    ++allOffCalls;
    for (uint8_t i = 0; i < sucker::PCA9685_NUM_CHANNELS; ++i) {
      channels[i] = false;
    }
    events.push_back({EventLog::Kind::AllOff, 0, false, mode});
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

void test_mode_switch_forces_all_outputs_and_test_off_before_switching() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);

  // 1) Zone 1 吸取 + Zone 2 放气运行中，切换 servo -> digital：必须先 allOff() 再 setMode()
  ASSERT_TRUE(ctrl.pick(0x01, 5000, true, 100));
  ASSERT_TRUE(ctrl.drop(0x02, 5000, true, 120));
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.valveOn(1));
  ASSERT_TRUE(drv.led);

  drv.events.clear();
  ctrl.setMode(sucker::OutMode::Digital, 200);
  ASSERT_EQ_INT(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(ctrl.outMode()));
  ASSERT_EQ_INT(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(drv.mode));
  ASSERT_FALSE(ctrl.anyOutputActive());
  ASSERT_FALSE(drv.led);
  for (uint8_t i = 0; i < sucker::PCA9685_NUM_CHANNELS; ++i) {
    ASSERT_FALSE(drv.channels[i]);
  }

  int firstAllOff  = -1;
  int firstSetMode = -1;
  for (size_t i = 0; i < drv.events.size(); ++i) {
    if (drv.events[i].kind == MockDriver::EventLog::Kind::AllOff && firstAllOff < 0) {
      firstAllOff = static_cast<int>(i);
    }
    if (drv.events[i].kind == MockDriver::EventLog::Kind::SetMode && firstSetMode < 0) {
      firstSetMode = static_cast<int>(i);
    }
  }
  ASSERT_TRUE(firstAllOff >= 0);
  ASSERT_TRUE(firstSetMode >= 0);
  ASSERT_TRUE(firstAllOff < firstSetMode);

  // 原定时器已彻底清除，到期 tick 不应产生状态变化
  auto r = ctrl.tick(6000);
  ASSERT_FALSE(r.stateChanged);
  ASSERT_FALSE(r.watchdogTriggered);

  // 2) 单路点动测试期间切换 digital -> servo：也必须先清零取消测试再切模式
  ctrl.testChannel(1, 0, 3000, 6100);  // V1 测试
  ASSERT_TRUE(ctrl.testActive());
  ASSERT_TRUE(drv.channels[sucker::CH_VALVE[0]]);

  drv.events.clear();
  ctrl.setMode(sucker::OutMode::Servo, 6200);
  ASSERT_EQ_INT(static_cast<int>(sucker::OutMode::Servo), static_cast<int>(ctrl.outMode()));
  ASSERT_FALSE(ctrl.testActive());
  ASSERT_FALSE(ctrl.anyOutputActive());
  ASSERT_FALSE(drv.channels[sucker::CH_VALVE[0]]);

  firstAllOff  = -1;
  firstSetMode = -1;
  for (size_t i = 0; i < drv.events.size(); ++i) {
    if (drv.events[i].kind == MockDriver::EventLog::Kind::AllOff && firstAllOff < 0) {
      firstAllOff = static_cast<int>(i);
    }
    if (drv.events[i].kind == MockDriver::EventLog::Kind::SetMode && firstSetMode < 0) {
      firstSetMode = static_cast<int>(i);
    }
  }
  ASSERT_TRUE(firstAllOff >= 0 && firstSetMode >= 0 && firstAllOff < firstSetMode);
}

void test_pick_drop_stop_cleanly_cancel_active_test_channel() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);

  // 1) test V2 期间收到 pick(Zone 1) -> V2 必须被拉关且 testActive 置 false
  ctrl.testChannel(1, 1, 5000, 100);
  ASSERT_TRUE(ctrl.testActive());
  ASSERT_TRUE(drv.channels[sucker::CH_VALVE[1]]);

  drv.ops.clear();
  ASSERT_TRUE(ctrl.pick(0x01, 0, true, 200));
  ASSERT_FALSE(ctrl.testActive());
  ASSERT_FALSE(drv.channels[sucker::CH_VALVE[1]]);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_TRUE(drv.channels[sucker::CH_PUMP[0]]);

  // 2) test P2 期间收到 drop(Zone 1) -> P2 必须被拉关且 testActive 置 false
  ctrl.testChannel(0, 1, 5000, 300);
  ASSERT_TRUE(ctrl.testActive());
  ASSERT_TRUE(drv.channels[sucker::CH_PUMP[1]]);

  ASSERT_TRUE(ctrl.drop(0x01, 800, true, 400));
  ASSERT_FALSE(ctrl.testActive());
  ASSERT_FALSE(drv.channels[sucker::CH_PUMP[1]]);
  ASSERT_TRUE(ctrl.valveOn(0));
  ASSERT_TRUE(drv.channels[sucker::CH_VALVE[0]]);

  // 3) test V1 期间收到 stop -> V1 必须被拉关且全通道安全关闭
  ctrl.testChannel(1, 0, 5000, 500);
  ASSERT_TRUE(ctrl.testActive());
  ASSERT_TRUE(drv.channels[sucker::CH_VALVE[0]]);

  ctrl.stop(600);
  ASSERT_FALSE(ctrl.testActive());
  ASSERT_FALSE(ctrl.anyOutputActive());
  ASSERT_FALSE(drv.channels[sucker::CH_VALVE[0]]);
}

void test_watchdog_zero_disables_timeout_for_long_pick() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);

  ASSERT_EQ_U32(0, ctrl.setWatchdogMs(0));
  ASSERT_EQ_U32(0, ctrl.watchdogMs());

  ASSERT_TRUE(ctrl.pick(sucker::ZONE_MASK_ALL, 0, true, 1000));
  auto r1 = ctrl.tick(20000);
  ASSERT_FALSE(r1.watchdogTriggered);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.pumpOn(1));

  auto r2 = ctrl.tick(600000);  // 10 分钟后仍保持吸取
  ASSERT_FALSE(r2.watchdogTriggered);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.pumpOn(1));
}

void test_emit_boot_driver_not_ready_and_system_events() {
  MockDriver drv;
  drv.ready = false;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast);
  proto.setDeviceId("sucker-beef");
  proto.setBoardName("XIAO-ESP32C3");

  ASSERT_FALSE(ctrl.begin(10));
  proto.emitBoot(25);

  ASSERT_TRUE(bcast.hasSubstring("READY"));
  ASSERT_TRUE(bcast.hasSubstring("\"ev\":\"boot\""));
  ASSERT_TRUE(bcast.hasSubstring("\"err\":\"driver_not_ready\""));
  ASSERT_TRUE(bcast.hasSubstring("\"ev\":\"state\""));
  ASSERT_TRUE(bcast.hasSubstring("\"driver_ready\":false"));

  // 精确事件标识："ev":"watchdog"
  bcast.clear();
  proto.emitWatchdog(500);
  ASSERT_EQ_U32(2, static_cast<uint32_t>(bcast.lines.size()));
  ASSERT_STR_EQ("{\"ev\":\"watchdog\"}", bcast.lines[0].c_str());
  ASSERT_TRUE(bcast.lines[1].find("\"ev\":\"state\"") != std::string::npos);

  // 精确事件标识："ev":"wifi_reset"
  bcast.clear();
  proto.emitWifiReset(600);
  ASSERT_EQ_U32(2, static_cast<uint32_t>(bcast.lines.size()));
  ASSERT_STR_EQ("{\"ev\":\"wifi_reset\"}", bcast.lines[0].c_str());
  ASSERT_TRUE(bcast.lines[1].find("\"ev\":\"state\"") != std::string::npos);
}

void test_json_boundaries_lengths_escapes_wifi_and_unknown_cmd() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture reply;
  MockWifi wifi;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast, MockWifi::handle, &wifi);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);

  // 1) JSON 字符串超长 (>67 chars) 必须拒绝，绝不静默截断密码
  std::string longPass(70, 'a');
  std::string longBody = "{\"ssid\":\"NetA\",\"password\":\"" + longPass + "\"}";
  reply.clear();
  int code = proto.handleRest("wifi", longBody.c_str(), 100, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_json\""));
  ASSERT_EQ_INT(0, wifi.calls);

  // 2) 密码 65 字符（<68 但 >64 WPA2 上限）、SSID 33 字符（>32）、hostname 33 字符（>32）均必须拒绝不截断
  std::string pass65(65, 'p');
  std::string bodyPass65 = "{\"ssid\":\"NetA\",\"password\":\"" + pass65 + "\"}";
  reply.clear();
  code = proto.handleRest("wifi", bodyPass65.c_str(), 110, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));
  ASSERT_EQ_INT(0, wifi.calls);

  std::string ssid33(33, 's');
  std::string bodySsid33 = "{\"ssid\":\"" + ssid33 + "\",\"password\":\"12345678\"}";
  reply.clear();
  code = proto.handleRest("wifi", bodySsid33.c_str(), 120, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));
  ASSERT_EQ_INT(0, wifi.calls);

  std::string host33(33, 'h');
  std::string bodyHost33 = "{\"ssid\":\"NetA\",\"password\":\"12345678\",\"hostname\":\"" + host33 + "\"}";
  reply.clear();
  code = proto.handleRest("wifi", bodyHost33.c_str(), 130, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));
  ASSERT_EQ_INT(0, wifi.calls);

  // 边界合法：32 字符 SSID + 64 字符密码 + 32 字符 hostname 必须接受且完整透传
  std::string ssid32(32, 'S');
  std::string pass64(64, 'P');
  std::string host32(32, 'H');
  std::string bodyExact = "{\"ssid\":\"" + ssid32 + "\",\"password\":\"" + pass64 + "\",\"hostname\":\"" + host32 + "\"}";
  reply.clear();
  code = proto.handleRest("wifi", bodyExact.c_str(), 140, LineCapture::write, &reply);
  ASSERT_EQ_INT(200, code);
  ASSERT_EQ_INT(1, wifi.calls);
  ASSERT_STR_EQ(ssid32.c_str(), wifi.lastCmd.ssid);
  ASSERT_STR_EQ(pass64.c_str(), wifi.lastCmd.password);
  ASSERT_STR_EQ(host32.c_str(), wifi.lastCmd.hostname);

  // 3) 带转义字符（\" 与 \\）的 JSON 输入必须正确反转义
  reply.clear();
  code = proto.handleRest(
      "wifi",
      "{\"ssid\":\"Lab\\\"A\\\\B\",\"password\":\"p\\\"w\\\\1\"}",
      150,
      LineCapture::write,
      &reply);
  ASSERT_EQ_INT(200, code);
  ASSERT_EQ_INT(2, wifi.calls);
  ASSERT_STR_EQ("Lab\"A\\B", wifi.lastCmd.ssid);
  ASSERT_STR_EQ("p\"w\\1", wifi.lastCmd.password);

  // 4) 空 SSID 或缺失 SSID 拒绝
  reply.clear();
  code = proto.handleRest("wifi", "{\"ssid\":\"\"}", 160, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));
  ASSERT_EQ_INT(2, wifi.calls);

  reply.clear();
  code = proto.handleRest("wifi", "{}", 170, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));
  ASSERT_EQ_INT(2, wifi.calls);

  // 5) Wi-Fi 回调失败返回 400
  wifi.accept = false;
  reply.clear();
  code = proto.handleRest("wifi", "{\"ssid\":\"GoodNet\",\"password\":\"12345678\"}", 180, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"wifi_failed\""));
  ASSERT_TRUE(reply.hasSubstring("mock rejected"));
  ASSERT_EQ_INT(3, wifi.calls);

  // 6) Wi-Fi 未挂载返回 503
  sucker::Protocol protoNoWifi(ctrl, LineCapture::write, &bcast, nullptr, nullptr);
  reply.clear();
  code = protoNoWifi.handleRest("wifi", "{\"ssid\":\"GoodNet\"}", 190, LineCapture::write, &reply);
  ASSERT_EQ_INT(503, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"wifi_unavailable\""));

  // 7) 未知命令返回 404 且绝不喂狗
  ASSERT_TRUE(ctrl.pick(0x01, 0, true, 1000));
  reply.clear();
  code = proto.handleRest("no_such_cmd", "{}", 5000, LineCapture::write, &reply);
  ASSERT_EQ_INT(404, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"unknown_command\""));
  auto r = ctrl.tick(7001);  // 距 t=1000 超过 6000ms，未知命令绝未喂狗
  ASSERT_TRUE(r.watchdogTriggered);
  ASSERT_FALSE(ctrl.anyOutputActive());

  // 8) 严格整数解析：拒绝带空格/负号的字符串通道与 uint32 溢出
  reply.clear();
  code = proto.handleRest("pick", "{\"ch\":\" 1\"}", 8000, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_channel\""));

  reply.clear();
  code = proto.handleRest("pick", "{\"ch\":\" -1\"}", 8010, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_channel\""));

  reply.clear();
  code = proto.handleRest("pick", "{\"ms\":4294967296}", 8020, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));

  reply.clear();
  code = proto.handleRest("pick", "{\"ms\":99999999999999999999999}", 8030, LineCapture::write, &reply);
  ASSERT_EQ_INT(400, code);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_json\""));

  // 9) 最大字段长度 + 转义 SSID 时 emitState 不得截断 JSON
  proto.setDeviceId("sucker-123456789012345678901234");
  proto.setBoardName("XIAO-ESP32S3-EXTENDED-BOARDNAME");
  sucker::NetStatus maxNet;
  snprintf(maxNet.mode, sizeof(maxNet.mode), "apsta");
  // 32 字节含引号/反斜杠 SSID，转义后占 64 字节
  snprintf(maxNet.ssid, sizeof(maxNet.ssid), "\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\");
  snprintf(maxNet.ip, sizeof(maxNet.ip), "255.255.255.255");
  maxNet.hasRssi   = true;
  maxNet.rssi      = -99;
  snprintf(maxNet.mdns, sizeof(maxNet.mdns), "12345678901234567890123456789012.local");
  maxNet.wsClients = 4;
  proto.setNetStatus(maxNet);

  bcast.clear();
  proto.emitState(987654321U, true);
  ASSERT_EQ_U32(1, static_cast<uint32_t>(bcast.lines.size()));
  const std::string& stateLine = bcast.lines[0];
  ASSERT_TRUE(stateLine.find("\"up\":987654321}") != std::string::npos);
  ASSERT_TRUE(stateLine.back() == '}');
}

void test_text_protocol_full_coverage_and_invalid_never_feed_watchdog() {
  MockDriver drv;
  MockConfigStore store;
  sucker::Controller ctrl(drv, &store);
  LineCapture bcast;
  LineCapture reply;
  MockWifi wifi;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast, MockWifi::handle, &wifi);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);

  // PICK1 / PICK2 / DROP1 / DROP2
  reply.clear();
  proto.handleLine("PICK1 0", 100, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("{\"ok\":\"pick\"}"));
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_FALSE(ctrl.pumpOn(1));

  reply.clear();
  proto.handleLine("PICK2 500", 150, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("{\"ok\":\"pick\"}"));
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.pumpOn(1));

  reply.clear();
  proto.handleLine("DROP1 400", 200, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("{\"ok\":\"drop\"}"));
  ASSERT_FALSE(ctrl.pumpOn(0));
  ASSERT_TRUE(ctrl.valveOn(0));
  ASSERT_TRUE(ctrl.pumpOn(1));

  reply.clear();
  proto.handleLine("DROP2 300", 250, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("{\"ok\":\"drop\"}"));
  ASSERT_FALSE(ctrl.pumpOn(1));
  ASSERT_TRUE(ctrl.valveOn(1));

  // TEST 文本命令（含默认时长与自定义时长）
  reply.clear();
  proto.handleLine("TEST V2 1200", 300, LineCapture::write, &reply);
  ASSERT_STR_EQ("{\"ok\":\"test\",\"target\":\"V2\",\"ms\":1200}", reply.lines[0].c_str());
  ASSERT_TRUE(ctrl.testActive());
  ASSERT_TRUE(drv.channels[sucker::CH_VALVE[1]]);

  // MODE 文本命令（切模式必须强制关断测试通道）
  reply.clear();
  proto.handleLine("MODE digital", 350, LineCapture::write, &reply);
  ASSERT_STR_EQ("{\"ok\":\"mode\"}", reply.lines[0].c_str());
  ASSERT_EQ_INT(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(ctrl.outMode()));
  ASSERT_FALSE(ctrl.testActive());

  reply.clear();
  proto.handleLine("MODE servo", 360, LineCapture::write, &reply);
  ASSERT_STR_EQ("{\"ok\":\"mode\"}", reply.lines[0].c_str());
  ASSERT_EQ_INT(static_cast<int>(sucker::OutMode::Servo), static_cast<int>(ctrl.outMode()));

  // SET pick_ms / drop_ms / watchdog / watchdog_ms
  reply.clear();
  proto.handleLine("SET pick_ms 1500", 400, LineCapture::write, &reply);
  ASSERT_STR_EQ("{\"ok\":\"config\"}", reply.lines[0].c_str());
  ASSERT_EQ_U32(1500, ctrl.pickMs());

  reply.clear();
  proto.handleLine("SET drop_ms 650", 410, LineCapture::write, &reply);
  ASSERT_EQ_U32(650, ctrl.dropMs());

  reply.clear();
  proto.handleLine("SET watchdog 3000", 420, LineCapture::write, &reply);
  ASSERT_EQ_U32(sucker::MIN_WATCHDOG_MS, ctrl.watchdogMs());

  reply.clear();
  proto.handleLine("SET watchdog_ms 9000", 430, LineCapture::write, &reply);
  ASSERT_EQ_U32(9000, ctrl.watchdogMs());

  // PING / STOP / OFF / HELP
  reply.clear();
  proto.handleLine("PING", 440, LineCapture::write, &reply);
  ASSERT_STR_EQ("PONG", reply.lines[0].c_str());

  reply.clear();
  proto.handleLine("HELP", 450, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("PICK[1|2]"));

  reply.clear();
  proto.handleLine("OFF", 460, LineCapture::write, &reply);
  ASSERT_STR_EQ("{\"ok\":\"stop\"}", reply.lines[0].c_str());

  // 非法文本参数全部拒绝且绝不喂狗
  ctrl.setWatchdogMs(6000);
  proto.handleLine("PICK1 0", 1000, LineCapture::write, &reply);
  ASSERT_TRUE(ctrl.pumpOn(0));

  const char* invalidCmds[] = {
      "PICK3 100",
      "PICK0",
      "PICK1 -10",
      "PICK1 4294967296",
      "DROP3 200",
      "DROP2 abc",
      "MODE pwm",
      "MODE",
      "SET pick_ms -5",
      "SET pick_ms 4294967296",
      "SET bad_key 100",
      "SET pick_ms",
      "TEST P9 500",
      "TEST P1 -1",
      "WIFI",
      "HELP",
      "UNKNOWN_TEXT_CMD",
  };

  uint32_t t = 2000;
  for (const char* bad : invalidCmds) {
    reply.clear();
    proto.handleLine(bad, t, LineCapture::write, &reply);
    ASSERT_EQ_U32(1, static_cast<uint32_t>(reply.lines.size()));
    if (strcmp(bad, "HELP") != 0) {
      ASSERT_TRUE(reply.hasSubstring("\"err\":"));
    }
    t += 250;
  }

  // 文本 WIFI 超长 SSID (>32) 与超长密码 (>64) 必须拒绝不截断且不喂狗
  std::string longTextSsid = "WIFI " + std::string(33, 'x') + " pass1234";
  reply.clear();
  proto.handleLine(longTextSsid.c_str(), 6500, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));
  ASSERT_EQ_INT(0, wifi.calls);

  std::string longTextPass = "WIFI ValidNet " + std::string(65, 'y');
  reply.clear();
  proto.handleLine(longTextPass.c_str(), 6800, LineCapture::write, &reply);
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"invalid_param\""));
  ASSERT_EQ_INT(0, wifi.calls);

  // t=7001ms（距 t=1000 刚好超过 6000ms），上述所有非法文本命令均未喂狗，看门狗必须触发！
  auto wd = ctrl.tick(7001);
  ASSERT_TRUE(wd.watchdogTriggered);
  ASSERT_FALSE(ctrl.anyOutputActive());
}

void test_consume_state_dirty_deduplication_across_zones() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);

  // 初始 begin 后脏一次，再消费应返回 false
  ASSERT_TRUE(ctrl.consumeStateDirty(false));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));

  // force=true 即使不脏也返回 true
  ASSERT_TRUE(ctrl.consumeStateDirty(true));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));

  // 连续跨区多操作（Zone 1 pick + Zone 2 drop + setPickMs），只应合并为一次 consumeStateDirty(false) == true
  ASSERT_TRUE(ctrl.pick(0x01, 500, true, 100));
  ASSERT_TRUE(ctrl.drop(0x02, 800, true, 110));
  ctrl.setPickMs(1200);
  ASSERT_TRUE(ctrl.consumeStateDirty(false));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));

  // 对已经开启的 Zone 1 再次无状态变化的重复 pick（仅续期），不应误置脏
  ASSERT_TRUE(ctrl.pick(0x01, 500, true, 200));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));

  // t=700 Zone 1 定时到期停泵 -> 置脏一次
  auto r1 = ctrl.tick(700);
  ASSERT_TRUE(r1.stateChanged);
  ASSERT_TRUE(ctrl.consumeStateDirty(false));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));

  // t=910 Zone 2 放气脉冲到期关阀 -> 置脏一次
  auto r2 = ctrl.tick(910);
  ASSERT_TRUE(r2.stateChanged);
  ASSERT_TRUE(ctrl.consumeStateDirty(false));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));

  // testChannel 开启与手动 stop 取消各自正确置脏去重
  ctrl.testChannel(0, 0, 1000, 1000);
  ASSERT_TRUE(ctrl.consumeStateDirty(false));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));

  ctrl.stop(1100);
  ASSERT_TRUE(ctrl.consumeStateDirty(false));
  ASSERT_FALSE(ctrl.consumeStateDirty(false));
}

void test_view_only_role_allows_status_and_stop_but_blocks_writes_and_watchdog_feed() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture reply;
  MockWifi wifi;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast, MockWifi::handle, &wifi);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);

  // Full 角色先吸取 Zone 1
  proto.handleLine("{\"id\":1,\"cmd\":\"pick\",\"ch\":1,\"ms\":0}", 1000, LineCapture::write, &reply,
                   sucker::AccessRole::Full);
  ASSERT_TRUE(ctrl.pumpOn(0));

  // ViewOnly 角色尝试各种写命令与 ping（JSON & 文本）-> 全部被拒绝且绝不喂狗
  const char* blockedJson[] = {
      "{\"id\":2,\"cmd\":\"pick\",\"ch\":2}",
      "{\"id\":3,\"cmd\":\"drop\",\"ch\":1}",
      "{\"id\":4,\"cmd\":\"test\",\"target\":\"P1\",\"ms\":500}",
      "{\"id\":5,\"cmd\":\"ping\"}",
      "{\"id\":6,\"cmd\":\"config\",\"drop_ms\":500}",
      "{\"id\":7,\"cmd\":\"wifi\",\"action\":\"reset\"}",
  };
  uint32_t t = 2000;
  for (const char* cmd : blockedJson) {
    reply.clear();
    proto.handleLine(cmd, t, LineCapture::write, &reply, sucker::AccessRole::ViewOnly);
    ASSERT_TRUE(reply.hasSubstring("\"err\":\"readonly_role\""));
    t += 500;
  }
  const char* blockedText[] = {"PICK", "DROP1 500", "PING", "TEST P1 500", "MODE digital",
                               "SET drop_ms 500", "WIFI RESET"};
  for (const char* cmd : blockedText) {
    reply.clear();
    proto.handleLine(cmd, t, LineCapture::write, &reply, sucker::AccessRole::ViewOnly);
    ASSERT_TRUE(reply.hasSubstring("\"err\":\"readonly_role\""));
    t += 150;
  }
  ASSERT_EQ_INT(0, wifi.calls);
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_FALSE(ctrl.pumpOn(1));

  // ViewOnly 允许 status（且不喂狗）
  reply.clear();
  proto.handleLine("{\"cmd\":\"status\"}", 6500, LineCapture::write, &reply, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(reply.hasSubstring("\"ev\":\"state\""));

  // 因前述 ViewOnly 请求全部未喂狗，t=7001ms 看门狗必须准时触发
  auto wd = ctrl.tick(7001);
  ASSERT_TRUE(wd.watchdogTriggered);
  ASSERT_FALSE(ctrl.anyOutputActive());

  // ViewOnly 必须永远允许急停 stop（物理安全优先）
  proto.handleLine("{\"cmd\":\"pick\",\"ch\":\"all\",\"ms\":0}", 8000, LineCapture::write, &reply,
                   sucker::AccessRole::Full);
  ASSERT_TRUE(ctrl.pumpOn(0) && ctrl.pumpOn(1));
  reply.clear();
  proto.handleLine("{\"id\":99,\"cmd\":\"stop\"}", 8100, LineCapture::write, &reply,
                   sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(reply.hasSubstring("\"id\":99,\"ok\":\"stop\""));
  ASSERT_FALSE(ctrl.anyOutputActive());

  // 文本 STOP 同样允许
  proto.handleLine("PICK", 8200, LineCapture::write, &reply, sucker::AccessRole::Full);
  ASSERT_TRUE(ctrl.anyPumpOn());
  reply.clear();
  proto.handleLine("STOP", 8300, LineCapture::write, &reply, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(reply.hasSubstring("\"ok\":\"stop\""));
  ASSERT_FALSE(ctrl.anyOutputActive());
}

void test_http_busy_role_returns_409_except_status_stop_and_serializes_ws_roles() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture reply;
  MockWifi wifi;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast, MockWifi::handle, &wifi);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);

  sucker::NetStatus net;
  snprintf(net.mode, sizeof(net.mode), "sta");
  snprintf(net.ssid, sizeof(net.ssid), "Office");
  snprintf(net.ip, sizeof(net.ip), "10.8.0.137");
  net.wsControl = true;
  net.wsViews   = 3;
  net.wsClients = 4;
  proto.setNetStatus(net);

  // Full 角色吸取
  ASSERT_EQ_INT(200, proto.handleRest("pick", "{\"ch\":1,\"ms\":0}", 1000, LineCapture::write, &reply,
                                      sucker::AccessRole::Full));

  // HttpBusy 写操作返回 409 control_busy，且不喂狗
  reply.clear();
  ASSERT_EQ_INT(409, proto.handleRest("pick", "{\"ch\":2}", 3000, LineCapture::write, &reply,
                                      sucker::AccessRole::HttpBusy));
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"control_busy\""));

  reply.clear();
  ASSERT_EQ_INT(409, proto.handleRest("ping", "{}", 5000, LineCapture::write, &reply,
                                      sucker::AccessRole::HttpBusy));
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"control_busy\""));

  reply.clear();
  ASSERT_EQ_INT(409, proto.handleRest("wifi", "{\"action\":\"reset\"}", 6000, LineCapture::write,
                                      &reply, sucker::AccessRole::HttpBusy));
  ASSERT_EQ_INT(0, wifi.calls);

  // HttpBusy 未知命令依然返回 404
  reply.clear();
  ASSERT_EQ_INT(404, proto.handleRest("nope", "{}", 6100, LineCapture::write, &reply,
                                      sucker::AccessRole::HttpBusy));

  // HttpBusy 允许 status 并准确序列化 ws_control / ws_views / ws_clients
  reply.clear();
  ASSERT_EQ_INT(200, proto.handleRest("status", "{}", 6200, LineCapture::write, &reply,
                                      sucker::AccessRole::HttpBusy));
  ASSERT_TRUE(reply.hasSubstring("\"ws_control\":true,\"ws_views\":3,\"ws_clients\":4"));

  // 未喂狗 -> t=7001 看门狗正常触发
  ASSERT_TRUE(ctrl.tick(7001).watchdogTriggered);

  // HttpBusy 急停 stop 永远返回 200 并停泵
  ASSERT_EQ_INT(200, proto.handleRest("pick", "{\"ch\":\"all\",\"ms\":0}", 8000, LineCapture::write,
                                      &reply, sucker::AccessRole::Full));
  reply.clear();
  ASSERT_EQ_INT(200, proto.handleRest("stop", "{}", 8100, LineCapture::write, &reply,
                                      sucker::AccessRole::HttpBusy));
  ASSERT_TRUE(reply.hasSubstring("\"ok\":\"stop\""));
  ASSERT_FALSE(ctrl.anyOutputActive());
}

void test_view_only_preserves_id_handles_unknown_and_never_broadcasts_on_reject() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture reply;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast);
  ctrl.begin(0);
  bcast.clear();

  // 1) ViewOnly 带字符串 id 的写请求 -> 单播 403 且保留 id，严禁触发任何全局广播
  ASSERT_EQ_INT(
      403,
      proto.handleRest("pick", "{\"id\":\"v-42\",\"ch\":1}", 100, LineCapture::write, &reply,
                       sucker::AccessRole::ViewOnly));
  ASSERT_EQ_U32(1, static_cast<uint32_t>(reply.lines.size()));
  ASSERT_TRUE(reply.hasSubstring("\"id\":\"v-42\""));
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"readonly_role\""));
  ASSERT_EQ_U32(0, static_cast<uint32_t>(bcast.lines.size()));

  // 2) ViewOnly 发未知命令 -> 返回 404 unknown_command（不误报 readonly_role）且不广播
  reply.clear();
  ASSERT_EQ_INT(
      404,
      proto.handleRest("bogus_cmd", "{\"id\":77}", 120, LineCapture::write, &reply,
                       sucker::AccessRole::ViewOnly));
  ASSERT_TRUE(reply.hasSubstring("\"id\":77"));
  ASSERT_TRUE(reply.hasSubstring("\"err\":\"unknown_command\""));
  ASSERT_EQ_U32(0, static_cast<uint32_t>(bcast.lines.size()));

  // 3) ViewOnly 发文本 HELP 放行且不喂看门狗
  ctrl.setWatchdogMs(6000);
  ctrl.pick(0x01, 0, true, 1000);
  reply.clear();
  proto.handleLine("HELP", 5500, LineCapture::write, &reply, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(reply.hasSubstring("JSON:"));
  ASSERT_TRUE(ctrl.tick(7001).watchdogTriggered);

  // 4) ViewOnly 急停 stop 必须打断正在进行的单路 testChannel 并全局广播全关 state
  ctrl.testChannel(0, 1, 5000, 8000);
  ASSERT_TRUE(ctrl.testActive());
  bcast.clear();
  reply.clear();
  proto.handleLine("{\"id\":88,\"cmd\":\"stop\"}", 8100, LineCapture::write, &reply,
                   sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(reply.hasSubstring("\"id\":88,\"ok\":\"stop\""));
  ASSERT_FALSE(ctrl.testActive());
  ASSERT_FALSE(ctrl.anyOutputActive());
  ASSERT_TRUE(bcast.hasSubstring("\"ev\":\"state\""));
  ASSERT_TRUE(bcast.hasSubstring("\"test\":\"-\""));
}

void test_http_busy_blocks_all_write_endpoints_without_mutating_state_or_nvs() {
  MockDriver drv;
  MockConfigStore store;
  sucker::Controller ctrl(drv, &store);
  LineCapture bcast;
  LineCapture reply;
  MockWifi wifi;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast, MockWifi::handle, &wifi);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);
  const int savesBefore = store.saveCalls;

  // 先由 Full 角色开启 Zone 1 吸取
  ASSERT_EQ_INT(200, proto.handleRest("pick", "{\"ch\":1,\"ms\":0}", 1000, LineCapture::write, &reply,
                                      sucker::AccessRole::Full));
  bcast.clear();

  // 全覆盖所有写端点：pick / drop / test / config / ping / wifi 均返回 409 且零副作用
  struct BlockedCase {
    const char* cmd;
    const char* body;
  };
  const BlockedCase cases[] = {
      {"pick", "{\"ch\":2,\"ms\":0}"},
      {"drop", "{\"ch\":1,\"ms\":500}"},
      {"test", "{\"target\":\"P2\",\"ms\":500}"},
      {"config", "{\"drop_ms\":1234,\"mode\":\"digital\"}"},
      {"ping", "{}"},
      {"wifi", "{\"action\":\"set\",\"ssid\":\"EvilNet\",\"password\":\"12345678\"}"},
  };
  for (const auto& c : cases) {
    reply.clear();
    ASSERT_EQ_INT(
        409,
        proto.handleRest(c.cmd, c.body, 2500, LineCapture::write, &reply, sucker::AccessRole::HttpBusy));
    ASSERT_TRUE(reply.hasSubstring("\"err\":\"control_busy\""));
  }
  ASSERT_TRUE(ctrl.pumpOn(0));
  ASSERT_FALSE(ctrl.pumpOn(1));
  ASSERT_FALSE(ctrl.anyValveOn());
  ASSERT_FALSE(ctrl.testActive());
  ASSERT_EQ_U32(sucker::DEFAULT_DROP_MS, ctrl.dropMs());
  ASSERT_EQ_INT(static_cast<int>(sucker::OutMode::Servo), static_cast<int>(ctrl.outMode()));
  ASSERT_EQ_INT(savesBefore, store.saveCalls);
  ASSERT_EQ_INT(0, wifi.calls);
  ASSERT_EQ_U32(0, static_cast<uint32_t>(bcast.lines.size()));

  // HttpBusy 急停 stop 可以打断正在执行的放气脉冲并广播最新状态
  ASSERT_EQ_INT(200, proto.handleRest("drop", "{\"ch\":1,\"ms\":2000}", 3000, LineCapture::write,
                                      &reply, sucker::AccessRole::Full));
  ASSERT_TRUE(ctrl.valveOn(0));
  bcast.clear();
  reply.clear();
  ASSERT_EQ_INT(200, proto.handleRest("stop", "{}", 3100, LineCapture::write, &reply,
                                      sucker::AccessRole::HttpBusy));
  ASSERT_FALSE(ctrl.anyOutputActive());
  ASSERT_TRUE(bcast.hasSubstring("\"valve\":[0,0]"));
}

void test_full_capacity_state_json_with_ws_roles_fits_without_truncation() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  LineCapture bcast;
  LineCapture reply;
  sucker::Protocol proto(ctrl, LineCapture::write, &bcast);
  ctrl.begin(0);

  // 拉满所有字符串与数值字段（含 32 字节全需转义的 SSID -> 64 字节 JSON）
  proto.setDeviceId("sucker-123456789012345678901234");
  proto.setBoardName("XIAO-ESP32S3-EXTREME-BOARD-NAME");

  sucker::VacuumReading vac;
  vac.present    = true;
  vac.hasVacuum  = true;
  vac.vacuumKpa  = -100.0f;
  vac.hasGripped = true;
  vac.gripped    = true;
  ctrl.setVacuumReading(vac);

  sucker::NetStatus net;
  snprintf(net.mode, sizeof(net.mode), "apsta");
  memset(net.ssid, '"', 32);
  net.ssid[32] = '\0';
  snprintf(net.ip, sizeof(net.ip), "255.255.255.255");
  net.hasRssi   = true;
  net.rssi      = -120;
  snprintf(net.mdns, sizeof(net.mdns), "sucker-extremely-long-hostname-1234567890.local");
  net.wsControl = false;
  net.wsViews   = 3;
  net.wsClients = 3;
  proto.setNetStatus(net);

  proto.handleRest("status", "{}", 0xFFFFFFFFU, LineCapture::write, &reply, sucker::AccessRole::Full);
  ASSERT_EQ_U32(1, static_cast<uint32_t>(reply.lines.size()));
  const std::string& json = reply.lines[0];
  ASSERT_TRUE(json.size() < 640);
  ASSERT_TRUE(json.front() == '{');
  ASSERT_TRUE(json.back() == '}');
  ASSERT_TRUE(json.find("\"ws_control\":false,\"ws_views\":3,\"ws_clients\":3") != std::string::npos);
  ASSERT_TRUE(json.find("\"up\":4294967295}") != std::string::npos);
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
  RUN_TEST(test_mode_switch_forces_all_outputs_and_test_off_before_switching);
  RUN_TEST(test_pick_drop_stop_cleanly_cancel_active_test_channel);
  RUN_TEST(test_watchdog_zero_disables_timeout_for_long_pick);
  RUN_TEST(test_emit_boot_driver_not_ready_and_system_events);
  RUN_TEST(test_json_boundaries_lengths_escapes_wifi_and_unknown_cmd);
  RUN_TEST(test_text_protocol_full_coverage_and_invalid_never_feed_watchdog);
  RUN_TEST(test_consume_state_dirty_deduplication_across_zones);
  RUN_TEST(test_view_only_role_allows_status_and_stop_but_blocks_writes_and_watchdog_feed);
  RUN_TEST(test_http_busy_role_returns_409_except_status_stop_and_serializes_ws_roles);
  RUN_TEST(test_view_only_preserves_id_handles_unknown_and_never_broadcasts_on_reject);
  RUN_TEST(test_http_busy_blocks_all_write_endpoints_without_mutating_state_or_nvs);
  RUN_TEST(test_full_capacity_state_json_with_ws_roles_fits_without_truncation);

  printf("\nSummary: %d passed, %d failed\n", g_passed, g_failed);
  return (g_failed == 0) ? 0 : 1;
}
