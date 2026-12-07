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

int g_failed = 0, g_passed = 0;

#define ASSERT_TRUE(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failed; return; } } while (0)
#define ASSERT_FALSE(cond) ASSERT_TRUE(!(cond))
#define ASSERT_EQ(exp, act) do { auto _e = (exp); auto _a = (act); if (_e != _a) { fprintf(stderr, "FAIL %s:%d: expected %lld, got %lld\n", __FILE__, __LINE__, static_cast<long long>(_e), static_cast<long long>(_a)); ++g_failed; return; } } while (0)
#define ASSERT_STR_EQ(exp, act) do { if (strcmp((exp), (act)) != 0) { fprintf(stderr, "FAIL %s:%d: expected \"%s\", got \"%s\"\n", __FILE__, __LINE__, (exp), (act)); ++g_failed; return; } } while (0)
#define RUN_TEST(fn) do { int b = g_failed; fn(); if (g_failed == b) { ++g_passed; printf("PASS %s\n", #fn); } else { printf("FAIL %s\n", #fn); } } while (0)

class MockDriver : public sucker::OutputDriver {
public:
  struct EventLog { enum class Kind { AllOff, SetMode, Write } kind; uint8_t ch = 0; bool on = false; sucker::OutMode mode = sucker::OutMode::Servo; };
  struct WriteOp  { uint8_t ch; bool on; };

  bool channels[sucker::PCA9685_NUM_CHANNELS] = {};
  sucker::OutMode mode = sucker::OutMode::Servo;
  bool led = false, ready = true;
  int  allOffCalls = 0;
  std::vector<EventLog> events;
  std::vector<WriteOp>  ops;

  bool begin() override { allOff(); return ready; }
  void setMode(sucker::OutMode m) override { mode = m; events.push_back({EventLog::Kind::SetMode, 0, false, m}); }
  void writeChannel(uint8_t ch, bool on) override {
    if (ch < sucker::PCA9685_NUM_CHANNELS) channels[ch] = on;
    ops.push_back({ch, on}); events.push_back({EventLog::Kind::Write, ch, on, mode});
  }
  void allOff() override {
    ++allOffCalls;
    for (auto& c : channels) c = false;
    events.push_back({EventLog::Kind::AllOff, 0, false, mode});
  }
  void setStatusLed(bool on) override { led = on; }
  bool isReady() const override { return ready; }
};

class MockConfigStore : public sucker::ConfigStore {
public:
  bool hasData = false;
  sucker::PersistedConfig stored;
  int saveCalls = 0;

  bool load(sucker::PersistedConfig& out) override { if (!hasData) return false; out = stored; return true; }
  bool save(const sucker::PersistedConfig& cfg) override { ++saveCalls; stored = cfg; hasData = true; return true; }
};

struct LineCapture {
  std::vector<std::string> lines;
  static void write(const char* line, void* ctx) { static_cast<LineCapture*>(ctx)->lines.emplace_back(line); }
  bool has(const char* sub) const { for (const auto& l : lines) if (l.find(sub) != std::string::npos) return true; return false; }
  void clear() { lines.clear(); }
};

struct MockWifi {
  int calls = 0;
  sucker::WifiCommand lastCmd;
  bool accept = true;
  static bool handle(const sucker::WifiCommand& cmd, char* errBuf, size_t errCap, void* ctx) {
    auto* self = static_cast<MockWifi*>(ctx);
    ++self->calls; self->lastCmd = cmd;
    if (!self->accept && errBuf && errCap) snprintf(errBuf, errCap, "mock rejected");
    return self->accept;
  }
};

struct Rig {
  MockDriver drv;
  MockConfigStore store;
  sucker::Controller ctrl;
  LineCapture bcast, reply;
  MockWifi wifi;
  sucker::Protocol proto;

  explicit Rig(bool withStore = true, bool withWifi = true)
      : ctrl(drv, withStore ? &store : nullptr),
        proto(ctrl, LineCapture::write, &bcast, withWifi ? MockWifi::handle : nullptr, withWifi ? &wifi : nullptr) {}

  void send(const char* line, uint32_t t, sucker::AccessRole role = sucker::AccessRole::Full) {
    reply.clear();
    proto.handleLine(line, t, LineCapture::write, &reply, role);
  }
  int rest(const char* cmd, const char* body, uint32_t t, sucker::AccessRole role = sucker::AccessRole::Full) {
    reply.clear();
    return proto.handleRest(cmd, body, t, LineCapture::write, &reply, role);
  }
};

void test_boot_turns_all_channels_off() {
  Rig r(false, false);
  r.drv.channels[0] = r.drv.channels[15] = true;
  ASSERT_TRUE(r.ctrl.begin(100));
  ASSERT_TRUE(r.drv.allOffCalls >= 1);
  for (uint8_t i = 0; i < sucker::PCA9685_NUM_CHANNELS; ++i) ASSERT_FALSE(r.drv.channels[i]);
  ASSERT_FALSE(r.ctrl.anyOutputActive());
}

void test_boot_loads_nvs_and_clamps_watchdog() {
  Rig r(true, false);
  r.store.hasData = true;
  r.store.stored = {2500, 900, 1200, sucker::OutMode::Digital};
  ASSERT_TRUE(r.ctrl.begin(50));
  ASSERT_EQ(2500U, r.ctrl.pickMs());
  ASSERT_EQ(900U, r.ctrl.dropMs());
  ASSERT_EQ(sucker::MIN_WATCHDOG_MS, r.ctrl.watchdogMs());
  ASSERT_EQ(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(r.drv.mode));
}

void test_zone_independent_pick_drop_and_interlock() {
  Rig r(false, false);
  r.ctrl.begin(0);
  ASSERT_TRUE(r.ctrl.drop(sucker::ZONE_MASK_ALL, 800, true, 100));
  ASSERT_TRUE(r.ctrl.valveOn(0) && r.ctrl.valveOn(1));

  r.drv.ops.clear();
  ASSERT_TRUE(r.ctrl.pick(0x01, 500, true, 200));
  ASSERT_TRUE(r.ctrl.pumpOn(0) && !r.ctrl.valveOn(0) && !r.ctrl.pumpOn(1) && r.ctrl.valveOn(1) && r.drv.led);

  int firstPump0On = -1, lastValve0Off = -1;
  for (size_t i = 0; i < r.drv.ops.size(); ++i) {
    if (r.drv.ops[i].ch == sucker::CH_PUMP[0] && r.drv.ops[i].on && firstPump0On < 0) firstPump0On = static_cast<int>(i);
    if (r.drv.ops[i].ch == sucker::CH_VALVE[0] && !r.drv.ops[i].on) lastValve0Off = static_cast<int>(i);
  }
  ASSERT_TRUE(lastValve0Off >= 0 && firstPump0On >= 0 && lastValve0Off < firstPump0On);

  ASSERT_TRUE(r.ctrl.tick(700).stateChanged);
  ASSERT_TRUE(!r.ctrl.pumpOn(0) && r.ctrl.valveOn(1) && !r.drv.led);
  ASSERT_TRUE(r.ctrl.tick(900).stateChanged);
  ASSERT_TRUE(!r.ctrl.valveOn(1) && !r.ctrl.anyOutputActive());
  ASSERT_FALSE(r.ctrl.pick(0, 0, true, 1000));
  ASSERT_FALSE(r.ctrl.drop(0, 800, true, 1000));
}

void test_pick_ms_omitted_vs_explicit_zero() {
  Rig r(false, false);
  r.ctrl.begin(0); r.ctrl.setPickMs(3000);
  r.ctrl.pick(0x01, 0, false, 100);
  r.ctrl.tick(3099); ASSERT_TRUE(r.ctrl.pumpOn(0));
  r.ctrl.tick(3100); ASSERT_FALSE(r.ctrl.pumpOn(0));
  r.ctrl.pick(0x01, 0, true, 4000);
  r.ctrl.tick(7500); ASSERT_TRUE(r.ctrl.pumpOn(0));
}

void test_watchdog_never_misfires_when_now_behind_last_cmd() {
  Rig r(false, false);
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);
  r.ctrl.pick(sucker::ZONE_MASK_ALL, 0, true, 1000);
  ASSERT_FALSE(r.ctrl.tick(999).watchdogTriggered);
  ASSERT_TRUE(r.ctrl.pumpOn(0) && r.ctrl.pumpOn(1));
}

void test_watchdog_triggers_after_timeout_and_handles_rollover() {
  Rig r(false, false);
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);
  const uint32_t start = 0xFFFFF000U;
  r.ctrl.pick(0x02, 0, true, start);
  ASSERT_FALSE(r.ctrl.tick(start + 6000U).watchdogTriggered);
  ASSERT_TRUE(r.ctrl.pumpOn(1));
  ASSERT_TRUE(r.ctrl.tick(start + 6001U).watchdogTriggered);
  ASSERT_FALSE(r.ctrl.anyOutputActive());
}

void test_status_and_invalid_input_never_feed_watchdog() {
  Rig r(false, false);
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);
  r.send("{\"id\":1,\"cmd\":\"pick\",\"ch\":1,\"ms\":0}", 1000);
  ASSERT_TRUE(r.ctrl.pumpOn(0));

  r.send("{\"cmd\":\"status\"}", 2500);
  r.send("STATUS", 3500);
  r.rest("status", "", 4500);
  r.send("{bad json", 5000);
  r.send("NOISE_GARBAGE", 5500);
  r.send("{\"cmd\":\"pick\",\"ch\":9}", 6000);
  ASSERT_TRUE(r.ctrl.tick(7001).watchdogTriggered);
  ASSERT_FALSE(r.ctrl.anyOutputActive());

  r.send("{\"cmd\":\"pick\",\"ch\":2,\"ms\":0}", 10000);
  r.send("{\"cmd\":\"ping\"}", 14000);
  ASSERT_FALSE(r.ctrl.tick(18000).watchdogTriggered);
  ASSERT_TRUE(r.ctrl.pumpOn(1));
}

void test_single_channel_test_isolated_and_clamped() {
  Rig r(false, false);
  r.ctrl.begin(0); r.ctrl.pick(sucker::ZONE_MASK_ALL, 0, true, 100);
  ASSERT_EQ(sucker::TEST_MAX_MS, r.ctrl.testChannel(0, 1, 99999, 200));
  ASSERT_TRUE(!r.ctrl.anyPumpOn() && !r.drv.channels[sucker::CH_PUMP[0]] && r.drv.channels[sucker::CH_PUMP[1]]);

  char stateBuf[512];
  r.proto.formatStateJson(stateBuf, sizeof(stateBuf), 250);
  ASSERT_TRUE(strstr(stateBuf, "\"pump\":[0,0]") != nullptr);
  ASSERT_TRUE(strstr(stateBuf, "\"test\":\"P2\"") != nullptr);

  ASSERT_TRUE(r.ctrl.tick(200 + sucker::TEST_MAX_MS).stateChanged);
  ASSERT_TRUE(!r.ctrl.testActive() && !r.drv.channels[sucker::CH_PUMP[1]]);
}

void test_nvs_dirty_check_avoids_redundant_writes() {
  Rig r(true, false);
  r.ctrl.begin(0);
  sucker::ConfigPatch p1; p1.hasDropMs = true; p1.dropMs = 950;
  r.ctrl.applyConfig(p1, 100); ASSERT_EQ(1, r.store.saveCalls);
  r.ctrl.applyConfig(p1, 200); ASSERT_EQ(1, r.store.saveCalls);
  sucker::ConfigPatch p2; p2.hasWatchdogMs = true; p2.watchdogMs = 2000;
  r.ctrl.applyConfig(p2, 300);
  ASSERT_EQ(6000U, r.ctrl.watchdogMs());
  ASSERT_EQ(2, r.store.saveCalls);
}

void test_protocol_unicast_ack_vs_broadcast_state() {
  Rig r(false, false);
  LineCapture replyB;
  r.proto.setDeviceId("sucker-a1b2"); r.proto.setBoardName("XIAO-ESP32S3");
  r.ctrl.begin(0); r.bcast.clear();

  r.send("{\"id\":42,\"cmd\":\"pick\",\"ch\":1}", 100);
  ASSERT_EQ(1U, r.reply.lines.size());
  ASSERT_STR_EQ("{\"id\":42,\"ok\":\"pick\",\"ch\":1}", r.reply.lines[0].c_str());
  ASSERT_EQ(0U, replyB.lines.size());
  ASSERT_TRUE(r.bcast.has("\"ev\":\"state\"") && r.bcast.has("\"pump\":[1,0]"));

  r.bcast.clear();
  r.proto.handleLine("{\"id\":\"req-9\",\"cmd\":\"status\"}", 120, LineCapture::write, &replyB);
  ASSERT_EQ(1U, replyB.lines.size());
  ASSERT_TRUE(replyB.has("\"device_id\":\"sucker-a1b2\""));
  ASSERT_EQ(0U, r.bcast.lines.size());
}

void test_protocol_json_rest_text_and_escaping() {
  Rig r;
  r.ctrl.begin(0);
  ASSERT_EQ(200, r.rest("pick", "", 100));
  ASSERT_TRUE(r.ctrl.pumpOn(0) && r.ctrl.pumpOn(1));
  ASSERT_EQ(200, r.rest("drop", "{\"ch\":2,\"ms\":600}", 200));
  ASSERT_TRUE(r.ctrl.pumpOn(0) && !r.ctrl.pumpOn(1) && r.ctrl.valveOn(1));

  r.send("PICK2 0", 300);
  ASSERT_TRUE(r.reply.has("{\"ok\":\"pick\"}") && r.ctrl.pumpOn(1));

  r.send("WIFI MyNet pass1234", 350);
  ASSERT_EQ(1, r.wifi.calls);
  ASSERT_EQ(static_cast<int>(sucker::WifiAction::Set), static_cast<int>(r.wifi.lastCmd.action));
  ASSERT_STR_EQ("MyNet", r.wifi.lastCmd.ssid);
  ASSERT_STR_EQ("pass1234", r.wifi.lastCmd.password);

  r.send("WIFI RESET", 360);
  ASSERT_EQ(2, r.wifi.calls);
  ASSERT_EQ(static_cast<int>(sucker::WifiAction::Reset), static_cast<int>(r.wifi.lastCmd.action));

  ASSERT_EQ(400, r.rest("pick", "{\"ms\":-10}", 400)); ASSERT_TRUE(r.reply.has("\"err\":\"invalid_param\""));
  ASSERT_EQ(400, r.rest("pick", "{\"ch\":1,}", 410));  ASSERT_TRUE(r.reply.has("\"err\":\"invalid_json\""));

  sucker::NetStatus net;
  snprintf(net.mode, sizeof(net.mode), "sta");
  snprintf(net.ssid, sizeof(net.ssid), "Lab\"A\\B");
  snprintf(net.ip, sizeof(net.ip), "192.168.1.50");
  net.hasRssi = true; net.rssi = -52; net.wsClients = 2;
  r.proto.setNetStatus(net);

  char stateBuf[512];
  r.proto.formatStateJson(stateBuf, sizeof(stateBuf), 500);
  ASSERT_TRUE(strstr(stateBuf, "\"ssid\":\"Lab\\\"A\\\\B\"") != nullptr);
  ASSERT_TRUE(strstr(stateBuf, "\"rssi\":-52") != nullptr);
  ASSERT_TRUE(strstr(stateBuf, "\"ws_clients\":2") != nullptr);
}

void test_sensor_fields_reserved_in_state_json() {
  Rig r(false, false);
  r.ctrl.begin(0);
  char stateBuf[512];
  r.proto.formatStateJson(stateBuf, sizeof(stateBuf), 10);
  ASSERT_TRUE(strstr(stateBuf, "\"sensor\":{\"present\":false,\"vacuum_kpa\":null,\"gripped\":null}") != nullptr);

  sucker::VacuumReading vac{true, true, true, true, -54.2f};
  r.ctrl.setVacuumReading(vac);
  r.proto.formatStateJson(stateBuf, sizeof(stateBuf), 20);
  ASSERT_TRUE(strstr(stateBuf, "\"sensor\":{\"present\":true,\"vacuum_kpa\":-54.2,\"gripped\":true}") != nullptr);
}

void test_pca9685_prescale_calculation() {
  ASSERT_EQ(121U, sucker::calcPca9685Prescale(25000000UL, 50.0f));
  ASSERT_EQ(131U, sucker::calcPca9685Prescale(27000000UL, 50.0f));
  ASSERT_EQ(3U,   sucker::calcPca9685Prescale(25000000UL, 5000.0f));
  ASSERT_EQ(255U, sucker::calcPca9685Prescale(25000000UL, 1.0f));
  ASSERT_EQ(255U, sucker::calcPca9685Prescale(25000000UL, 0.0f));
}

void test_mode_switch_forces_all_outputs_and_test_off_before_switching() {
  Rig r(false, false);
  r.ctrl.begin(0);
  auto assertAllOffBeforeSetMode = [&]() -> bool {
    int firstOff = -1, firstMode = -1;
    for (size_t i = 0; i < r.drv.events.size(); ++i) {
      if (r.drv.events[i].kind == MockDriver::EventLog::Kind::AllOff && firstOff < 0) firstOff = static_cast<int>(i);
      if (r.drv.events[i].kind == MockDriver::EventLog::Kind::SetMode && firstMode < 0) firstMode = static_cast<int>(i);
    }
    return firstOff >= 0 && firstMode >= 0 && firstOff < firstMode;
  };

  ASSERT_TRUE(r.ctrl.pick(0x01, 5000, true, 100) && r.ctrl.drop(0x02, 5000, true, 120));
  ASSERT_TRUE(r.ctrl.pumpOn(0) && r.ctrl.valveOn(1) && r.drv.led);
  r.drv.events.clear();
  r.ctrl.setMode(sucker::OutMode::Digital, 200);
  ASSERT_EQ(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(r.ctrl.outMode()));
  ASSERT_EQ(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(r.drv.mode));
  ASSERT_TRUE(!r.ctrl.anyOutputActive() && !r.drv.led && assertAllOffBeforeSetMode());
  for (uint8_t i = 0; i < sucker::PCA9685_NUM_CHANNELS; ++i) ASSERT_FALSE(r.drv.channels[i]);
  auto t = r.ctrl.tick(6000);
  ASSERT_TRUE(!t.stateChanged && !t.watchdogTriggered);

  r.ctrl.testChannel(1, 0, 3000, 6100);
  ASSERT_TRUE(r.ctrl.testActive() && r.drv.channels[sucker::CH_VALVE[0]]);
  r.drv.events.clear();
  r.ctrl.setMode(sucker::OutMode::Servo, 6200);
  ASSERT_EQ(static_cast<int>(sucker::OutMode::Servo), static_cast<int>(r.ctrl.outMode()));
  ASSERT_TRUE(!r.ctrl.testActive() && !r.ctrl.anyOutputActive() && !r.drv.channels[sucker::CH_VALVE[0]] && assertAllOffBeforeSetMode());
}

void test_pick_drop_stop_cleanly_cancel_active_test_channel() {
  Rig r(false, false);
  r.ctrl.begin(0);
  r.ctrl.testChannel(1, 1, 5000, 100);
  ASSERT_TRUE(r.ctrl.pick(0x01, 0, true, 200));
  ASSERT_TRUE(!r.ctrl.testActive() && !r.drv.channels[sucker::CH_VALVE[1]] && r.ctrl.pumpOn(0) && r.drv.channels[sucker::CH_PUMP[0]]);

  r.ctrl.testChannel(0, 1, 5000, 300);
  ASSERT_TRUE(r.ctrl.drop(0x01, 800, true, 400));
  ASSERT_TRUE(!r.ctrl.testActive() && !r.drv.channels[sucker::CH_PUMP[1]] && r.ctrl.valveOn(0) && r.drv.channels[sucker::CH_VALVE[0]]);

  r.ctrl.testChannel(1, 0, 5000, 500);
  r.ctrl.stop(600);
  ASSERT_TRUE(!r.ctrl.testActive() && !r.ctrl.anyOutputActive() && !r.drv.channels[sucker::CH_VALVE[0]]);
}

void test_watchdog_zero_disables_timeout_for_long_pick() {
  Rig r(false, false);
  r.ctrl.begin(0);
  ASSERT_EQ(0U, r.ctrl.setWatchdogMs(0));
  ASSERT_EQ(0U, r.ctrl.watchdogMs());
  ASSERT_TRUE(r.ctrl.pick(sucker::ZONE_MASK_ALL, 0, true, 1000));
  ASSERT_FALSE(r.ctrl.tick(20000).watchdogTriggered);
  ASSERT_FALSE(r.ctrl.tick(600000).watchdogTriggered);
  ASSERT_TRUE(r.ctrl.pumpOn(0) && r.ctrl.pumpOn(1));
}

void test_emit_boot_driver_not_ready_and_system_events() {
  Rig r(false, false);
  r.drv.ready = false;
  r.proto.setDeviceId("sucker-beef"); r.proto.setBoardName("XIAO-ESP32C3");
  ASSERT_FALSE(r.ctrl.begin(10));
  r.proto.emitBoot(25);
  ASSERT_TRUE(r.bcast.has("READY") && r.bcast.has("\"ev\":\"boot\"") &&
              r.bcast.has("\"err\":\"driver_not_ready\"") && r.bcast.has("\"ev\":\"state\"") &&
              r.bcast.has("\"driver_ready\":false"));

  r.bcast.clear(); r.proto.emitWatchdog(500);
  ASSERT_EQ(2U, r.bcast.lines.size());
  ASSERT_STR_EQ("{\"ev\":\"watchdog\"}", r.bcast.lines[0].c_str());
  ASSERT_TRUE(r.bcast.lines[1].find("\"ev\":\"state\"") != std::string::npos);

  r.bcast.clear(); r.proto.emitWifiReset(600);
  ASSERT_EQ(2U, r.bcast.lines.size());
  ASSERT_STR_EQ("{\"ev\":\"wifi_reset\"}", r.bcast.lines[0].c_str());
  ASSERT_TRUE(r.bcast.lines[1].find("\"ev\":\"state\"") != std::string::npos);
}

void test_json_boundaries_lengths_escapes_wifi_and_unknown_cmd() {
  Rig r(false, true);
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);

  auto badWifi = [&](const std::string& body, uint32_t t, const char* err) {
    ASSERT_EQ(400, r.rest("wifi", body.c_str(), t));
    ASSERT_TRUE(r.reply.has(err));
  };
  badWifi("{\"ssid\":\"NetA\",\"password\":\"" + std::string(70, 'a') + "\"}", 100, "\"err\":\"invalid_json\"");
  badWifi("{\"ssid\":\"NetA\",\"password\":\"" + std::string(65, 'p') + "\"}", 110, "\"err\":\"invalid_param\"");
  badWifi("{\"ssid\":\"" + std::string(33, 's') + "\",\"password\":\"12345678\"}", 120, "\"err\":\"invalid_param\"");
  badWifi("{\"ssid\":\"NetA\",\"password\":\"12345678\",\"hostname\":\"" + std::string(33, 'h') + "\"}", 130, "\"err\":\"invalid_param\"");
  ASSERT_EQ(0, r.wifi.calls);

  std::string s32(32, 'S'), p64(64, 'P'), h32(32, 'H');
  ASSERT_EQ(200, r.rest("wifi", ("{\"ssid\":\"" + s32 + "\",\"password\":\"" + p64 + "\",\"hostname\":\"" + h32 + "\"}").c_str(), 140));
  ASSERT_EQ(1, r.wifi.calls);
  ASSERT_STR_EQ(s32.c_str(), r.wifi.lastCmd.ssid);
  ASSERT_STR_EQ(p64.c_str(), r.wifi.lastCmd.password);
  ASSERT_STR_EQ(h32.c_str(), r.wifi.lastCmd.hostname);

  ASSERT_EQ(200, r.rest("wifi", "{\"ssid\":\"Lab\\\"A\\\\B\",\"password\":\"p\\\"w\\\\1\"}", 150));
  ASSERT_EQ(2, r.wifi.calls);
  ASSERT_STR_EQ("Lab\"A\\B", r.wifi.lastCmd.ssid);
  ASSERT_STR_EQ("p\"w\\1", r.wifi.lastCmd.password);

  badWifi("{\"ssid\":\"\"}", 160, "\"err\":\"invalid_param\"");
  badWifi("{}", 170, "\"err\":\"invalid_param\"");
  ASSERT_EQ(2, r.wifi.calls);

  r.wifi.accept = false;
  ASSERT_EQ(400, r.rest("wifi", "{\"ssid\":\"GoodNet\",\"password\":\"12345678\"}", 180));
  ASSERT_TRUE(r.reply.has("\"err\":\"wifi_failed\"") && r.reply.has("mock rejected"));
  ASSERT_EQ(3, r.wifi.calls);

  sucker::Protocol noWifi(r.ctrl, LineCapture::write, &r.bcast);
  r.reply.clear();
  ASSERT_EQ(503, noWifi.handleRest("wifi", "{\"ssid\":\"GoodNet\"}", 190, LineCapture::write, &r.reply));
  ASSERT_TRUE(r.reply.has("\"err\":\"wifi_unavailable\""));

  ASSERT_TRUE(r.ctrl.pick(0x01, 0, true, 1000));
  ASSERT_EQ(404, r.rest("no_such_cmd", "{}", 5000));
  ASSERT_TRUE(r.reply.has("\"err\":\"unknown_command\""));
  ASSERT_TRUE(r.ctrl.tick(7001).watchdogTriggered && !r.ctrl.anyOutputActive());

  ASSERT_EQ(400, r.rest("pick", "{\"ch\":\" 1\"}", 8000));                       ASSERT_TRUE(r.reply.has("\"err\":\"invalid_channel\""));
  ASSERT_EQ(400, r.rest("pick", "{\"ch\":\" -1\"}", 8010));                      ASSERT_TRUE(r.reply.has("\"err\":\"invalid_channel\""));
  ASSERT_EQ(400, r.rest("pick", "{\"ms\":4294967296}", 8020));                   ASSERT_TRUE(r.reply.has("\"err\":\"invalid_param\""));
  ASSERT_EQ(400, r.rest("pick", "{\"ms\":99999999999999999999999}", 8030));      ASSERT_TRUE(r.reply.has("\"err\":\"invalid_json\""));

  r.proto.setDeviceId("sucker-123456789012345678901234");
  r.proto.setBoardName("XIAO-ESP32S3-EXTENDED-BOARDNAME");
  sucker::NetStatus maxNet;
  snprintf(maxNet.mode, sizeof(maxNet.mode), "apsta");
  snprintf(maxNet.ssid, sizeof(maxNet.ssid), "\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\");
  snprintf(maxNet.ip, sizeof(maxNet.ip), "255.255.255.255");
  maxNet.hasRssi = true; maxNet.rssi = -99; maxNet.wsClients = 4;
  snprintf(maxNet.mdns, sizeof(maxNet.mdns), "12345678901234567890123456789012.local");
  r.proto.setNetStatus(maxNet);

  r.bcast.clear(); r.proto.emitState(987654321U, true);
  ASSERT_EQ(1U, r.bcast.lines.size());
  ASSERT_TRUE(r.bcast.lines[0].find("\"up\":987654321}") != std::string::npos && r.bcast.lines[0].back() == '}');
}

void test_text_protocol_full_coverage_and_invalid_never_feed_watchdog() {
  Rig r;
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);

  r.send("PICK1 0", 100);   ASSERT_TRUE(r.reply.has("{\"ok\":\"pick\"}") && r.ctrl.pumpOn(0) && !r.ctrl.pumpOn(1));
  r.send("PICK2 500", 150); ASSERT_TRUE(r.reply.has("{\"ok\":\"pick\"}") && r.ctrl.pumpOn(0) && r.ctrl.pumpOn(1));
  r.send("DROP1 400", 200); ASSERT_TRUE(r.reply.has("{\"ok\":\"drop\"}") && !r.ctrl.pumpOn(0) && r.ctrl.valveOn(0) && r.ctrl.pumpOn(1));
  r.send("DROP2 300", 250); ASSERT_TRUE(r.reply.has("{\"ok\":\"drop\"}") && !r.ctrl.pumpOn(1) && r.ctrl.valveOn(1));

  r.send("TEST V2 1200", 300);
  ASSERT_STR_EQ("{\"ok\":\"test\",\"target\":\"V2\",\"ms\":1200}", r.reply.lines[0].c_str());
  ASSERT_TRUE(r.ctrl.testActive() && r.drv.channels[sucker::CH_VALVE[1]]);

  r.send("MODE digital", 350); ASSERT_STR_EQ("{\"ok\":\"mode\"}", r.reply.lines[0].c_str());
  ASSERT_EQ(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(r.ctrl.outMode()));
  ASSERT_FALSE(r.ctrl.testActive());
  r.send("MODE servo", 360);   ASSERT_STR_EQ("{\"ok\":\"mode\"}", r.reply.lines[0].c_str());
  ASSERT_EQ(static_cast<int>(sucker::OutMode::Servo), static_cast<int>(r.ctrl.outMode()));

  r.send("SET pick_ms 1500", 400);     ASSERT_STR_EQ("{\"ok\":\"config\"}", r.reply.lines[0].c_str()); ASSERT_EQ(1500U, r.ctrl.pickMs());
  r.send("SET drop_ms 650", 410);      ASSERT_EQ(650U, r.ctrl.dropMs());
  r.send("SET watchdog 3000", 420);    ASSERT_EQ(sucker::MIN_WATCHDOG_MS, r.ctrl.watchdogMs());
  r.send("SET watchdog_ms 9000", 430); ASSERT_EQ(9000U, r.ctrl.watchdogMs());

  r.send("PING", 440); ASSERT_STR_EQ("PONG", r.reply.lines[0].c_str());
  r.send("HELP", 450); ASSERT_TRUE(r.reply.has("PICK[1|2]"));
  r.send("OFF", 460);  ASSERT_STR_EQ("{\"ok\":\"stop\"}", r.reply.lines[0].c_str());

  r.ctrl.setWatchdogMs(6000);
  r.send("PICK1 0", 1000); ASSERT_TRUE(r.ctrl.pumpOn(0));

  const char* invalidCmds[] = {
      "PICK3 100", "PICK0", "PICK1 -10", "PICK1 4294967296", "DROP3 200", "DROP2 abc",
      "MODE pwm", "MODE", "SET pick_ms -5", "SET pick_ms 4294967296", "SET bad_key 100",
      "SET pick_ms", "TEST P9 500", "TEST P1 -1", "WIFI", "HELP", "UNKNOWN_TEXT_CMD",
  };
  uint32_t t = 2000;
  for (const char* bad : invalidCmds) {
    r.send(bad, t);
    ASSERT_EQ(1U, r.reply.lines.size());
    if (strcmp(bad, "HELP") != 0) ASSERT_TRUE(r.reply.has("\"err\":"));
    t += 250;
  }

  r.send(("WIFI " + std::string(33, 'x') + " pass1234").c_str(), 6500);
  ASSERT_TRUE(r.reply.has("\"err\":\"invalid_param\"") && r.wifi.calls == 0);
  r.send(("WIFI ValidNet " + std::string(65, 'y')).c_str(), 6800);
  ASSERT_TRUE(r.reply.has("\"err\":\"invalid_param\"") && r.wifi.calls == 0);
  ASSERT_TRUE(r.ctrl.tick(7001).watchdogTriggered && !r.ctrl.anyOutputActive());
}

void test_consume_state_dirty_deduplication_across_zones() {
  Rig r(false, false);
  r.ctrl.begin(0);
  ASSERT_TRUE(r.ctrl.consumeStateDirty(false));  ASSERT_FALSE(r.ctrl.consumeStateDirty(false));
  ASSERT_TRUE(r.ctrl.consumeStateDirty(true));   ASSERT_FALSE(r.ctrl.consumeStateDirty(false));

  ASSERT_TRUE(r.ctrl.pick(0x01, 500, true, 100) && r.ctrl.drop(0x02, 800, true, 110));
  r.ctrl.setPickMs(1200);
  ASSERT_TRUE(r.ctrl.consumeStateDirty(false));  ASSERT_FALSE(r.ctrl.consumeStateDirty(false));
  ASSERT_TRUE(r.ctrl.pick(0x01, 500, true, 200));
  ASSERT_FALSE(r.ctrl.consumeStateDirty(false));

  ASSERT_TRUE(r.ctrl.tick(700).stateChanged && r.ctrl.consumeStateDirty(false) && !r.ctrl.consumeStateDirty(false));
  ASSERT_TRUE(r.ctrl.tick(910).stateChanged && r.ctrl.consumeStateDirty(false) && !r.ctrl.consumeStateDirty(false));
  r.ctrl.testChannel(0, 0, 1000, 1000);
  ASSERT_TRUE(r.ctrl.consumeStateDirty(false) && !r.ctrl.consumeStateDirty(false));
  r.ctrl.stop(1100);
  ASSERT_TRUE(r.ctrl.consumeStateDirty(false) && !r.ctrl.consumeStateDirty(false));
}

void test_view_only_role_allows_status_and_stop_but_blocks_writes_and_watchdog_feed() {
  Rig r(false, true);
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);
  r.send("{\"id\":1,\"cmd\":\"pick\",\"ch\":1,\"ms\":0}", 1000);
  ASSERT_TRUE(r.ctrl.pumpOn(0));

  const char* blocked[] = {
      "{\"id\":2,\"cmd\":\"pick\",\"ch\":2}", "{\"id\":3,\"cmd\":\"drop\",\"ch\":1}",
      "{\"id\":4,\"cmd\":\"test\",\"target\":\"P1\",\"ms\":500}", "{\"id\":5,\"cmd\":\"ping\"}",
      "{\"id\":6,\"cmd\":\"config\",\"drop_ms\":500}", "{\"id\":7,\"cmd\":\"wifi\",\"action\":\"reset\"}",
      "PICK", "DROP1 500", "PING", "TEST P1 500", "MODE digital", "SET drop_ms 500", "WIFI RESET",
  };
  uint32_t t = 2000;
  for (const char* cmd : blocked) {
    r.send(cmd, t, sucker::AccessRole::ViewOnly);
    ASSERT_TRUE(r.reply.has("\"err\":\"readonly_role\""));
    t += 200;
  }
  ASSERT_TRUE(r.wifi.calls == 0 && r.ctrl.pumpOn(0) && !r.ctrl.pumpOn(1));

  r.send("{\"cmd\":\"status\"}", 6500, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(r.reply.has("\"ev\":\"state\""));
  ASSERT_TRUE(r.ctrl.tick(7001).watchdogTriggered && !r.ctrl.anyOutputActive());

  r.send("{\"cmd\":\"pick\",\"ch\":\"all\",\"ms\":0}", 8000);
  r.send("{\"id\":99,\"cmd\":\"stop\"}", 8100, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(r.reply.has("\"id\":99,\"ok\":\"stop\"") && !r.ctrl.anyOutputActive());

  r.send("PICK", 8200); ASSERT_TRUE(r.ctrl.anyPumpOn());
  r.send("STOP", 8300, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(r.reply.has("\"ok\":\"stop\"") && !r.ctrl.anyOutputActive());
}

void test_http_busy_role_returns_409_except_status_stop_and_serializes_ws_roles() {
  Rig r(false, true);
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);
  sucker::NetStatus net;
  snprintf(net.mode, sizeof(net.mode), "sta"); snprintf(net.ssid, sizeof(net.ssid), "Office");
  snprintf(net.ip, sizeof(net.ip), "10.8.0.137");
  net.wsControl = true; net.wsViews = 3; net.wsClients = 4;
  r.proto.setNetStatus(net);

  ASSERT_EQ(200, r.rest("pick", "{\"ch\":1,\"ms\":0}", 1000));
  ASSERT_EQ(409, r.rest("pick", "{\"ch\":2}", 3000, sucker::AccessRole::HttpBusy)); ASSERT_TRUE(r.reply.has("\"err\":\"control_busy\""));
  ASSERT_EQ(409, r.rest("ping", "{}", 5000, sucker::AccessRole::HttpBusy));         ASSERT_TRUE(r.reply.has("\"err\":\"control_busy\""));
  ASSERT_EQ(409, r.rest("wifi", "{\"action\":\"reset\"}", 6000, sucker::AccessRole::HttpBusy));
  ASSERT_EQ(0, r.wifi.calls);
  ASSERT_EQ(404, r.rest("nope", "{}", 6100, sucker::AccessRole::HttpBusy));

  ASSERT_EQ(200, r.rest("status", "{}", 6200, sucker::AccessRole::HttpBusy));
  ASSERT_TRUE(r.reply.has("\"ws_control\":true,\"ws_views\":3,\"ws_clients\":4"));
  ASSERT_TRUE(r.ctrl.tick(7001).watchdogTriggered);

  ASSERT_EQ(200, r.rest("pick", "{\"ch\":\"all\",\"ms\":0}", 8000));
  ASSERT_EQ(200, r.rest("stop", "{}", 8100, sucker::AccessRole::HttpBusy));
  ASSERT_TRUE(r.reply.has("\"ok\":\"stop\"") && !r.ctrl.anyOutputActive());
}

void test_view_only_preserves_id_handles_unknown_and_never_broadcasts_on_reject() {
  Rig r(false, false);
  r.ctrl.begin(0); r.bcast.clear();

  ASSERT_EQ(403, r.rest("pick", "{\"id\":\"v-42\",\"ch\":1}", 100, sucker::AccessRole::ViewOnly));
  ASSERT_TRUE(r.reply.lines.size() == 1 && r.reply.has("\"id\":\"v-42\"") && r.reply.has("\"err\":\"readonly_role\"") && r.bcast.lines.empty());

  ASSERT_EQ(404, r.rest("bogus_cmd", "{\"id\":77}", 120, sucker::AccessRole::ViewOnly));
  ASSERT_TRUE(r.reply.has("\"id\":77") && r.reply.has("\"err\":\"unknown_command\"") && r.bcast.lines.empty());

  r.ctrl.setWatchdogMs(6000); r.ctrl.pick(0x01, 0, true, 1000);
  r.send("HELP", 5500, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(r.reply.has("JSON:") && r.ctrl.tick(7001).watchdogTriggered);

  r.ctrl.testChannel(0, 1, 5000, 8000);
  r.bcast.clear();
  r.send("{\"id\":88,\"cmd\":\"stop\"}", 8100, sucker::AccessRole::ViewOnly);
  ASSERT_TRUE(r.reply.has("\"id\":88,\"ok\":\"stop\"") && !r.ctrl.testActive() && !r.ctrl.anyOutputActive() &&
              r.bcast.has("\"ev\":\"state\"") && r.bcast.has("\"test\":\"-\""));
}

void test_http_busy_blocks_all_write_endpoints_without_mutating_state_or_nvs() {
  Rig r;
  r.ctrl.begin(0); r.ctrl.setWatchdogMs(6000);
  const int savesBefore = r.store.saveCalls;
  ASSERT_EQ(200, r.rest("pick", "{\"ch\":1,\"ms\":0}", 1000));
  r.bcast.clear();

  const std::pair<const char*, const char*> cases[] = {
      {"pick", "{\"ch\":2,\"ms\":0}"}, {"drop", "{\"ch\":1,\"ms\":500}"}, {"test", "{\"target\":\"P2\",\"ms\":500}"},
      {"config", "{\"drop_ms\":1234,\"mode\":\"digital\"}"}, {"ping", "{}"},
      {"wifi", "{\"action\":\"set\",\"ssid\":\"EvilNet\",\"password\":\"12345678\"}"},
  };
  for (const auto& [cmd, body] : cases) {
    ASSERT_EQ(409, r.rest(cmd, body, 2500, sucker::AccessRole::HttpBusy));
    ASSERT_TRUE(r.reply.has("\"err\":\"control_busy\""));
  }
  ASSERT_TRUE(r.ctrl.pumpOn(0) && !r.ctrl.pumpOn(1) && !r.ctrl.anyValveOn() && !r.ctrl.testActive());
  ASSERT_EQ(sucker::DEFAULT_DROP_MS, r.ctrl.dropMs());
  ASSERT_EQ(static_cast<int>(sucker::OutMode::Servo), static_cast<int>(r.ctrl.outMode()));
  ASSERT_TRUE(r.store.saveCalls == savesBefore && r.wifi.calls == 0 && r.bcast.lines.empty());

  ASSERT_EQ(200, r.rest("drop", "{\"ch\":1,\"ms\":2000}", 3000));
  r.bcast.clear();
  ASSERT_EQ(200, r.rest("stop", "{}", 3100, sucker::AccessRole::HttpBusy));
  ASSERT_TRUE(!r.ctrl.anyOutputActive() && r.bcast.has("\"valve\":[0,0]"));
}

void test_full_capacity_state_json_with_ws_roles_fits_without_truncation() {
  Rig r(false, false);
  r.ctrl.begin(0);
  r.proto.setDeviceId("sucker-123456789012345678901234");
  r.proto.setBoardName("XIAO-ESP32S3-EXTREME-BOARD-NAME");
  r.ctrl.setVacuumReading({true, true, true, true, -100.0f});

  sucker::NetStatus net;
  snprintf(net.mode, sizeof(net.mode), "apsta");
  memset(net.ssid, '"', 32); net.ssid[32] = '\0';
  snprintf(net.ip, sizeof(net.ip), "255.255.255.255");
  net.hasRssi = true; net.rssi = -120; net.wsViews = 3; net.wsClients = 3;
  snprintf(net.mdns, sizeof(net.mdns), "sucker-extremely-long-hostname-1234567890.local");
  r.proto.setNetStatus(net);

  r.rest("status", "{}", 0xFFFFFFFFU);
  ASSERT_EQ(1U, r.reply.lines.size());
  const std::string& json = r.reply.lines[0];
  ASSERT_TRUE(json.size() < 640 && json.front() == '{' && json.back() == '}');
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
  return g_failed ? 1 : 0;
}
