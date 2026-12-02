#include <string.h>
#include <string>
#include <vector>
#include <unity.h>

#include "config.h"
#include "controller.h"
#include "output_driver.h"
#include "protocol.h"

namespace {

class MockDriver : public sucker::OutputDriver {
public:
  bool channels[sucker::PCA9685_NUM_CHANNELS] = {};
  sucker::OutMode mode = sucker::OutMode::Servo;
  bool led = false;
  bool ready = true;
  int allOffCalls = 0;

  // 记录通道写入顺序，用于验证「先关阀再开泵」「先停泵再开阀」互锁
  struct WriteOp {
    uint8_t ch;
    bool on;
  };
  std::vector<WriteOp> ops;

  bool begin() override {
    allOff();
    return ready;
  }

  void setMode(sucker::OutMode m) override {
    mode = m;
  }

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

  void setStatusLed(bool on) override {
    led = on;
  }

  bool isReady() const override {
    return ready;
  }
};

struct OutputCapture {
  std::vector<std::string> lines;
  static void write(const char* line, void* ctx) {
    static_cast<OutputCapture*>(ctx)->lines.emplace_back(line);
  }
  bool hasSubstring(const char* sub) const {
    for (const auto& l : lines) {
      if (l.find(sub) != std::string::npos) return true;
    }
    return false;
  }
};

void sendCmd(sucker::Protocol& proto, const char* cmd, uint32_t now) {
  char buf[64];
  strncpy(buf, cmd, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  proto.handleLine(buf, now);
}

void test_boot_turns_all_channels_off() {
  MockDriver drv;
  drv.channels[0] = true;
  drv.channels[15] = true;
  sucker::Controller ctrl(drv);
  TEST_ASSERT_TRUE(ctrl.begin(100));
  TEST_ASSERT_TRUE(drv.allOffCalls >= 1);
  for (uint8_t i = 0; i < sucker::PCA9685_NUM_CHANNELS; ++i) {
    TEST_ASSERT_FALSE(drv.channels[i]);
  }
  TEST_ASSERT_FALSE(ctrl.pumpOn());
  TEST_ASSERT_FALSE(ctrl.valveOn());
}

void test_pick_closes_valve_before_opening_pump() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.drop(800, 100);
  TEST_ASSERT_TRUE(ctrl.valveOn());
  TEST_ASSERT_FALSE(ctrl.pumpOn());

  drv.ops.clear();
  ctrl.pick(0, 200);
  TEST_ASSERT_FALSE(ctrl.valveOn());
  TEST_ASSERT_TRUE(ctrl.pumpOn());
  TEST_ASSERT_TRUE(drv.channels[sucker::CH_PUMP[0]]);
  TEST_ASSERT_TRUE(drv.channels[sucker::CH_PUMP[1]]);
  TEST_ASSERT_FALSE(drv.channels[sucker::CH_VALVE[0]]);
  TEST_ASSERT_FALSE(drv.channels[sucker::CH_VALVE[1]]);

  // 确认在任一泵通道打开之前，阀通道已先被关闭
  int firstPumpOn = -1;
  int lastValveOff = -1;
  for (size_t i = 0; i < drv.ops.size(); ++i) {
    if ((drv.ops[i].ch == sucker::CH_PUMP[0] || drv.ops[i].ch == sucker::CH_PUMP[1]) &&
        drv.ops[i].on && firstPumpOn < 0) {
      firstPumpOn = static_cast<int>(i);
    }
    if ((drv.ops[i].ch == sucker::CH_VALVE[0] || drv.ops[i].ch == sucker::CH_VALVE[1]) &&
        !drv.ops[i].on) {
      lastValveOff = static_cast<int>(i);
    }
  }
  TEST_ASSERT_TRUE(firstPumpOn >= 0);
  TEST_ASSERT_TRUE(lastValveOff >= 0);
  TEST_ASSERT_TRUE(lastValveOff < firstPumpOn);
}

void test_drop_pulse_auto_turns_off() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.pick(0, 100);
  ctrl.drop(800, 200);

  TEST_ASSERT_FALSE(ctrl.pumpOn());
  TEST_ASSERT_TRUE(ctrl.valveOn());

  auto r1 = ctrl.tick(999);
  TEST_ASSERT_FALSE(r1.stateChanged);
  TEST_ASSERT_TRUE(ctrl.valveOn());

  auto r2 = ctrl.tick(1000);
  TEST_ASSERT_TRUE(r2.stateChanged);
  TEST_ASSERT_FALSE(r2.watchdogTriggered);
  TEST_ASSERT_FALSE(ctrl.valveOn());
}

void test_watchdog_never_misfires_when_now_behind_last_cmd() {
  // 回归测试 docs/architecture.md §9.1：即使 now 比 lastCmdAt 早 1 ms，有符号比较绝不能误触发看门狗
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);
  ctrl.pick(0, 1000);

  auto r = ctrl.tick(999);
  TEST_ASSERT_FALSE(r.watchdogTriggered);
  TEST_ASSERT_TRUE(ctrl.pumpOn());
}

void test_watchdog_triggers_after_timeout_and_handles_rollover() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.setWatchdogMs(6000);

  // 故意安排在 uint32_t 溢出边界附近
  const uint32_t start = 0xFFFFF000U;
  ctrl.pick(0, start);

  auto r1 = ctrl.tick(static_cast<uint32_t>(start + 6000U));
  TEST_ASSERT_FALSE(r1.watchdogTriggered);
  TEST_ASSERT_TRUE(ctrl.pumpOn());

  auto r2 = ctrl.tick(static_cast<uint32_t>(start + 6001U));
  TEST_ASSERT_TRUE(r2.watchdogTriggered);
  TEST_ASSERT_FALSE(ctrl.pumpOn());
  TEST_ASSERT_FALSE(ctrl.valveOn());
}

void test_watchdog_floor_clamped_to_6000_but_zero_allowed() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);

  TEST_ASSERT_EQUAL_UINT32(6000, ctrl.setWatchdogMs(1000));
  TEST_ASSERT_EQUAL_UINT32(6000, ctrl.setWatchdogMs(5999));
  TEST_ASSERT_EQUAL_UINT32(8000, ctrl.setWatchdogMs(8000));
  TEST_ASSERT_EQUAL_UINT32(0, ctrl.setWatchdogMs(0));
}

void test_single_channel_test_isolated_and_clamped() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  ctrl.begin(0);
  ctrl.pick(0, 100);

  const uint32_t actual = ctrl.testChannel(0, 1, 99999, 200);  // P2, > 10s
  TEST_ASSERT_EQUAL_UINT32(sucker::TEST_MAX_MS, actual);
  TEST_ASSERT_FALSE(ctrl.pumpOn());
  TEST_ASSERT_FALSE(drv.channels[sucker::CH_PUMP[0]]);
  TEST_ASSERT_TRUE(drv.channels[sucker::CH_PUMP[1]]);

  auto r = ctrl.tick(200 + sucker::TEST_MAX_MS);
  TEST_ASSERT_TRUE(r.stateChanged);
  TEST_ASSERT_FALSE(ctrl.testActive());
  TEST_ASSERT_FALSE(drv.channels[sucker::CH_PUMP[1]]);
}

void test_protocol_commands_and_valid_json() {
  MockDriver drv;
  sucker::Controller ctrl(drv);
  OutputCapture out;
  sucker::Protocol proto(ctrl, OutputCapture::write, &out);

  ctrl.begin(10);
  proto.emitBoot(10);
  TEST_ASSERT_TRUE(out.hasSubstring("READY"));
  TEST_ASSERT_TRUE(out.hasSubstring("\"ev\":\"boot\""));
  TEST_ASSERT_TRUE(out.hasSubstring("\"pump_pin\":\"CH0,CH1\""));
  TEST_ASSERT_TRUE(out.hasSubstring("\"valve_pin\":\"CH2,CH3\""));

  out.lines.clear();
  sendCmd(proto, "ping", 20);
  TEST_ASSERT_EQUAL_UINT32(1, out.lines.size());
  TEST_ASSERT_EQUAL_STRING("PONG", out.lines[0].c_str());

  out.lines.clear();
  sendCmd(proto, "TEST P2 500", 30);
  TEST_ASSERT_TRUE(out.hasSubstring("{\"ok\":\"TEST\",\"ch\":\"P2\",\"ms\":500}"));
  TEST_ASSERT_TRUE(out.hasSubstring("\"test\":\"P2\""));

  out.lines.clear();
  sendCmd(proto, "SET watchdog 2000", 40);
  TEST_ASSERT_TRUE(out.hasSubstring("{\"ok\":\"SET\"}"));
  TEST_ASSERT_TRUE(out.hasSubstring("\"watchdog\":6000"));

  out.lines.clear();
  sendCmd(proto, "MODE digital", 50);
  TEST_ASSERT_TRUE(out.hasSubstring("{\"ok\":\"MODE\"}"));
  TEST_ASSERT_TRUE(out.hasSubstring("\"mode\":\"digital\""));
  TEST_ASSERT_EQUAL_INT(static_cast<int>(sucker::OutMode::Digital), static_cast<int>(drv.mode));
}

void test_pca9685_prescale_calculation() {
  // Grove 板载 25.000 MHz 外部晶振下，50 Hz 对应 prescale = round(25e6 / (4096 * 50)) - 1 = 121
  TEST_ASSERT_EQUAL_UINT8(121, sucker::calcPca9685Prescale(25000000UL, 50.0f));
  // 通用无晶振模块 27 MHz 经验值下，50 Hz 对应 131
  TEST_ASSERT_EQUAL_UINT8(131, sucker::calcPca9685Prescale(27000000UL, 50.0f));
  // 合法范围 [3, 255] 边界钳位
  TEST_ASSERT_EQUAL_UINT8(3, sucker::calcPca9685Prescale(25000000UL, 5000.0f));
  TEST_ASSERT_EQUAL_UINT8(255, sucker::calcPca9685Prescale(25000000UL, 1.0f));
  TEST_ASSERT_EQUAL_UINT8(255, sucker::calcPca9685Prescale(25000000UL, 0.0f));
}

}  // namespace

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_boot_turns_all_channels_off);
  RUN_TEST(test_pick_closes_valve_before_opening_pump);
  RUN_TEST(test_drop_pulse_auto_turns_off);
  RUN_TEST(test_watchdog_never_misfires_when_now_behind_last_cmd);
  RUN_TEST(test_watchdog_triggers_after_timeout_and_handles_rollover);
  RUN_TEST(test_watchdog_floor_clamped_to_6000_but_zero_allowed);
  RUN_TEST(test_single_channel_test_isolated_and_clamped);
  RUN_TEST(test_protocol_commands_and_valid_json);
  RUN_TEST(test_pca9685_prescale_calculation);
  return UNITY_END();
}
