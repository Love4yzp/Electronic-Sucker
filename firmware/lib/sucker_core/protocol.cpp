#include "protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace sucker {
namespace {

void upperInPlace(char* s) {
  for (; *s; ++s) {
    if (*s >= 'a' && *s <= 'z') {
      *s = static_cast<char>(*s - 32);
    }
  }
}

void formatChannelList(char* out, size_t outSize, const uint8_t* channels, uint8_t n) {
  size_t pos = 0;
  out[0] = '\0';
  for (uint8_t i = 0; i < n && pos < outSize; ++i) {
    const int written = snprintf(
        out + pos, outSize - pos, "%sCH%u", (i > 0) ? "," : "", static_cast<unsigned>(channels[i]));
    if (written < 0) break;
    pos += static_cast<size_t>(written);
  }
}

void formatTestName(char* out, size_t outSize, uint8_t kind, uint8_t idx) {
  snprintf(out, outSize, "%c%u", (kind == 0) ? 'P' : 'V', static_cast<unsigned>(idx + 1));
}

bool parseTestTarget(const char* token, uint8_t& kind, uint8_t& idx) {
  if (!token || (token[0] != 'P' && token[0] != 'V') || token[1] == '\0') {
    return false;
  }
  char* end = nullptr;
  const unsigned long num = strtoul(token + 1, &end, 10);
  if (end == token + 1 || *end != '\0' || num == 0) {
    return false;
  }
  kind = (token[0] == 'P') ? 0 : 1;
  const uint8_t maxCount = (kind == 0) ? N_PUMP : N_VALVE;
  if (num > maxCount) {
    return false;
  }
  idx = static_cast<uint8_t>(num - 1);
  return true;
}

}  // namespace

Protocol::Protocol(Controller& ctrl, WriteLineFn writeLine, void* writeCtx)
    : ctrl_(ctrl), writeLine_(writeLine), writeCtx_(writeCtx) {}

void Protocol::writeLine(const char* line) {
  if (writeLine_) {
    writeLine_(line, writeCtx_);
  }
}

void Protocol::emitAck(const char* what) {
  char buf[64];
  snprintf(buf, sizeof(buf), "{\"ok\":\"%s\"}", what);
  writeLine(buf);
}

void Protocol::emitError(const char* why) {
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"err\":\"%s\"}", why);
  writeLine(buf);
}

void Protocol::emitBoot(uint32_t now) {
  writeLine("READY");

  char pumpPins[32];
  char valvePins[32];
  formatChannelList(pumpPins, sizeof(pumpPins), CH_PUMP, N_PUMP);
  formatChannelList(valvePins, sizeof(valvePins), CH_VALVE, N_VALVE);

  char buf[192];
  snprintf(
      buf,
      sizeof(buf),
      "{\"ev\":\"boot\",\"fw\":\"%s\",\"board\":\"%s\",\"driver\":\"pca9685@0x%02X\","
      "\"pump_pin\":\"%s\",\"valve_pin\":\"%s\"}",
      FW_VERSION,
      BOARD_NAME,
      static_cast<unsigned>(PCA9685_I2C_ADDR),
      pumpPins,
      valvePins);
  writeLine(buf);

  if (!ctrl_.driverReady()) {
    snprintf(
        buf,
        sizeof(buf),
        "{\"err\":\"pca9685 not found at 0x%02X\"}",
        static_cast<unsigned>(PCA9685_I2C_ADDR));
    writeLine(buf);
  }

  emitState(now, true);
}

void Protocol::emitState(uint32_t now, bool force) {
  if (!ctrl_.consumeStateDirty(force)) {
    return;
  }

  char testBuf[8] = "-";
  if (ctrl_.testActive()) {
    formatTestName(testBuf, sizeof(testBuf), ctrl_.testKind(), ctrl_.testIdx());
  }

  char buf[192];
  snprintf(
      buf,
      sizeof(buf),
      "{\"ev\":\"state\",\"pump\":%d,\"valve\":%d,\"pick_ms\":%lu,\"drop_ms\":%lu,"
      "\"watchdog\":%lu,\"mode\":\"%s\",\"test\":\"%s\",\"up\":%lu}",
      ctrl_.pumpOn() ? 1 : 0,
      ctrl_.valveOn() ? 1 : 0,
      static_cast<unsigned long>(ctrl_.pickMs()),
      static_cast<unsigned long>(ctrl_.dropMs()),
      static_cast<unsigned long>(ctrl_.watchdogMs()),
      (ctrl_.outMode() == OutMode::Servo) ? "servo" : "digital",
      testBuf,
      static_cast<unsigned long>(now));
  writeLine(buf);
}

void Protocol::emitWatchdog(uint32_t now) {
  writeLine("{\"ev\":\"watchdog\"}");
  emitState(now, true);
}

void Protocol::handleLine(char* line, uint32_t now) {
  char* cmd = strtok(line, " \t");
  if (cmd == nullptr) return;

  char* a1 = strtok(nullptr, " \t");
  char* a2 = strtok(nullptr, " \t");

  upperInPlace(cmd);
  ctrl_.touch(now);

  if (strcmp(cmd, "PICK") == 0) {
    const uint32_t ms = a1 ? static_cast<uint32_t>(strtoul(a1, nullptr, 10)) : ctrl_.pickMs();
    ctrl_.pick(ms, now);
    emitAck("PICK");
    emitState(now, true);

  } else if (strcmp(cmd, "DROP") == 0) {
    const uint32_t ms = a1 ? static_cast<uint32_t>(strtoul(a1, nullptr, 10)) : ctrl_.dropMs();
    ctrl_.drop(ms, now);
    emitAck("DROP");
    emitState(now, true);

  } else if (strcmp(cmd, "STOP") == 0 || strcmp(cmd, "OFF") == 0) {
    ctrl_.stop(now);
    emitAck("STOP");
    emitState(now, true);

  } else if (strcmp(cmd, "TEST") == 0) {
    if (a1 == nullptr) {
      emitError("TEST needs P1|P2|V1|V2");
      return;
    }
    upperInPlace(a1);
    uint8_t kind = 0;
    uint8_t idx = 0;
    if (!parseTestTarget(a1, kind, idx)) {
      emitError("TEST needs P1|P2|V1|V2");
      return;
    }
    const uint32_t reqMs = a2 ? static_cast<uint32_t>(strtoul(a2, nullptr, 10)) : TEST_DEFAULT_MS;
    const uint32_t actualMs = ctrl_.testChannel(kind, idx, reqMs, now);

    char chName[8];
    formatTestName(chName, sizeof(chName), kind, idx);
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"ok\":\"TEST\",\"ch\":\"%s\",\"ms\":%lu}",
             chName, static_cast<unsigned long>(actualMs));
    writeLine(buf);
    emitState(now, true);

  } else if (strcmp(cmd, "PING") == 0) {
    writeLine("PONG");

  } else if (strcmp(cmd, "STATUS") == 0) {
    emitState(now, true);

  } else if (strcmp(cmd, "MODE") == 0) {
    if (a1 == nullptr) {
      emitError("MODE needs servo|digital");
      return;
    }
    upperInPlace(a1);
    if (strcmp(a1, "SERVO") == 0) {
      ctrl_.setMode(OutMode::Servo, now);
    } else if (strcmp(a1, "DIGITAL") == 0) {
      ctrl_.setMode(OutMode::Digital, now);
    } else {
      emitError("MODE needs servo|digital");
      return;
    }
    emitAck("MODE");
    emitState(now, true);

  } else if (strcmp(cmd, "SET") == 0) {
    if (a1 == nullptr || a2 == nullptr) {
      emitError("SET needs key value");
      return;
    }
    const uint32_t v = static_cast<uint32_t>(strtoul(a2, nullptr, 10));
    upperInPlace(a1);
    if (strcmp(a1, "PICK_MS") == 0) {
      ctrl_.setPickMs(v);
    } else if (strcmp(a1, "DROP_MS") == 0) {
      ctrl_.setDropMs(v);
    } else if (strcmp(a1, "WATCHDOG") == 0) {
      ctrl_.setWatchdogMs(v);
    } else {
      emitError("unknown key");
      return;
    }
    emitAck("SET");
    emitState(now, true);

  } else if (strcmp(cmd, "HELP") == 0) {
    writeLine("PICK [ms] | DROP [ms] | STOP | TEST P1|P2|V1|V2 [ms] | "
              "SET pick_ms|drop_ms|watchdog N | MODE servo|digital | STATUS | PING");

  } else {
    emitError("unknown command");
  }
}

}  // namespace sucker
