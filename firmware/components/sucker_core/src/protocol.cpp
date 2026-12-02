#include "sucker/protocol.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace sucker {
namespace {

constexpr size_t STATE_JSON_BUF_LEN = 640;

// ------------------------------ 字符串与 JSON 输出助手 ------------------------------

void copyStr(char* dst, size_t dstSize, const char* src) {
  if (!dst || dstSize == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

bool equalsIgnoreCase(const char* a, const char* b) {
  if (!a || !b) return false;
  while (*a && *b) {
    if (tolower(static_cast<unsigned char>(*a)) != tolower(static_cast<unsigned char>(*b))) {
      return false;
    }
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

struct StrBuilder {
  char*  buf;
  size_t cap;
  size_t len;

  StrBuilder(char* b, size_t c) : buf(b), cap(c), len(0) {
    if (buf && cap > 0) buf[0] = '\0';
  }

  void appendChar(char ch) {
    if (len + 1 < cap) {
      buf[len++] = ch;
      buf[len]   = '\0';
    }
  }

  void appendRaw(const char* s) {
    if (!s) return;
    while (*s && len + 1 < cap) {
      buf[len++] = *s++;
    }
    if (cap > 0) buf[len] = '\0';
  }

  void appendJsonString(const char* s) {
    appendChar('"');
    if (s) {
      for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
        switch (*p) {
          case '"':  appendRaw("\\\""); break;
          case '\\': appendRaw("\\\\"); break;
          case '\b': appendRaw("\\b");  break;
          case '\f': appendRaw("\\f");  break;
          case '\n': appendRaw("\\n");  break;
          case '\r': appendRaw("\\r");  break;
          case '\t': appendRaw("\\t");  break;
          default:
            if (*p < 0x20) {
              char esc[8];
              snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(*p));
              appendRaw(esc);
            } else {
              appendChar(static_cast<char>(*p));
            }
            break;
        }
      }
    }
    appendChar('"');
  }

  void appendU32(uint32_t v) {
    char tmp[16];
    snprintf(tmp, sizeof(tmp), "%lu", static_cast<unsigned long>(v));
    appendRaw(tmp);
  }

  void appendI32(int32_t v) {
    char tmp[16];
    snprintf(tmp, sizeof(tmp), "%ld", static_cast<long>(v));
    appendRaw(tmp);
  }

  void appendFloat1(float v) {
    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%.1f", static_cast<double>(v));
    appendRaw(tmp);
  }
};

void formatChannelList(char* out, size_t outSize, const uint8_t* channels, uint8_t n) {
  StrBuilder sb(out, outSize);
  for (uint8_t i = 0; i < n; ++i) {
    if (i > 0) sb.appendChar(',');
    sb.appendRaw("CH");
    sb.appendU32(channels[i]);
  }
}

void formatTestName(char* out, size_t outSize, uint8_t kind, uint8_t idx) {
  snprintf(out, outSize, "%c%u", (kind == 0) ? 'P' : 'V', static_cast<unsigned>(idx + 1));
}

bool parseStrictUint32(const char* s, uint32_t& out) {
  if (!s || *s == '\0') return false;
  uint32_t val = 0;
  for (const char* p = s; *p != '\0'; ++p) {
    if (*p < '0' || *p > '9') return false;
    const uint32_t digit = static_cast<uint32_t>(*p - '0');
    if (val > (0xFFFFFFFFUL - digit) / 10UL) {
      return false;
    }
    val = val * 10UL + digit;
  }
  out = val;
  return true;
}

bool parseTestTarget(const char* token, uint8_t& kind, uint8_t& idx) {
  if (!token || token[0] == '\0' || token[1] == '\0') return false;
  const char prefix = static_cast<char>(toupper(static_cast<unsigned char>(token[0])));
  if (prefix != 'P' && prefix != 'V') return false;
  uint32_t num = 0;
  if (!parseStrictUint32(token + 1, num) || num == 0 || num > N_ZONES) return false;
  kind = (prefix == 'P') ? 0 : 1;
  idx  = static_cast<uint8_t>(num - 1);
  return true;
}

// ------------------------------ 零堆分配单层 JSON 解析器 ------------------------------

enum class JsonValType : uint8_t {
  None = 0,
  String,
  Int,
  Bool,
  Null,
};

struct JsonField {
  char        key[24]  = "";
  JsonValType type     = JsonValType::None;
  char        str[68]  = "";
  int64_t     intVal   = 0;
  bool        boolVal  = false;
};

constexpr size_t MAX_JSON_FIELDS = 12;

struct FlatJsonObj {
  JsonField fields[MAX_JSON_FIELDS];
  size_t    count = 0;

  const JsonField* find(const char* key) const {
    for (size_t i = 0; i < count; ++i) {
      if (strcmp(fields[i].key, key) == 0) return &fields[i];
    }
    return nullptr;
  }
};

const char* skipWs(const char* p) {
  while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
  return p;
}

bool parseJsonString(const char*& p, char* out, size_t outSize) {
  if (*p != '"') return false;
  ++p;
  size_t len = 0;
  while (*p && *p != '"') {
    char ch = *p++;
    if (ch == '\\') {
      if (*p == '\0') return false;
      const char esc = *p++;
      switch (esc) {
        case '"':  ch = '"';  break;
        case '\\': ch = '\\'; break;
        case '/':  ch = '/';  break;
        case 'b':  ch = '\b'; break;
        case 'f':  ch = '\f'; break;
        case 'n':  ch = '\n'; break;
        case 'r':  ch = '\r'; break;
        case 't':  ch = '\t'; break;
        default:   return false;
      }
    } else if (static_cast<unsigned char>(ch) < 0x20) {
      return false;
    }
    if (len + 1 >= outSize) {
      return false;  // 超出缓冲区上限，拒绝静默截断（防止 Wi-Fi 密码截断）
    }
    out[len++] = ch;
  }
  if (*p != '"') return false;
  ++p;
  out[len] = '\0';
  return true;
}

bool parseFlatJsonObject(const char* input, FlatJsonObj& out) {
  out.count = 0;
  const char* p = skipWs(input);
  if (!p || *p != '{') return false;
  ++p;
  p = skipWs(p);
  if (*p == '}') {
    p = skipWs(p + 1);
    return *p == '\0';
  }

  while (*p) {
    if (out.count >= MAX_JSON_FIELDS) return false;
    JsonField& f = out.fields[out.count];
    f = JsonField{};

    if (!parseJsonString(p, f.key, sizeof(f.key))) return false;
    p = skipWs(p);
    if (*p != ':') return false;
    p = skipWs(p + 1);

    if (*p == '"') {
      f.type = JsonValType::String;
      if (!parseJsonString(p, f.str, sizeof(f.str))) return false;
    } else if (*p == '-' || (*p >= '0' && *p <= '9')) {
      f.type = JsonValType::Int;
      errno = 0;
      char* end = nullptr;
      const long long v = strtoll(p, &end, 10);
      if (errno == ERANGE || end == p || *end == '.' || *end == 'e' || *end == 'E') {
        return false;  // 指令参数仅支持整数，不接受浮点或溢出整数
      }
      f.intVal = static_cast<int64_t>(v);
      p = end;
    } else if (strncmp(p, "true", 4) == 0) {
      f.type    = JsonValType::Bool;
      f.boolVal = true;
      p += 4;
    } else if (strncmp(p, "false", 5) == 0) {
      f.type    = JsonValType::Bool;
      f.boolVal = false;
      p += 5;
    } else if (strncmp(p, "null", 4) == 0) {
      f.type = JsonValType::Null;
      p += 4;
    } else {
      return false;
    }

    ++out.count;
    p = skipWs(p);
    if (*p == ',') {
      p = skipWs(p + 1);
      if (*p == '}') return false;  // 禁止尾随逗号
      continue;
    }
    if (*p == '}') {
      p = skipWs(p + 1);
      return *p == '\0';
    }
    return false;
  }
  return false;
}

void appendIdPrefix(StrBuilder& sb, const JsonField* idField) {
  if (!idField) return;
  if (idField->type == JsonValType::Int) {
    sb.appendRaw("\"id\":");
    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(idField->intVal));
    sb.appendRaw(tmp);
    sb.appendChar(',');
  } else if (idField->type == JsonValType::String) {
    sb.appendRaw("\"id\":");
    sb.appendJsonString(idField->str);
    sb.appendChar(',');
  }
}

bool parseZoneField(const JsonField* f, uint8_t& outMask, char* outLabel, size_t labelCap) {
  if (!f || f->type == JsonValType::Null) {
    outMask = ZONE_MASK_ALL;
    copyStr(outLabel, labelCap, "all");
    return true;
  }
  if (f->type == JsonValType::String) {
    if (equalsIgnoreCase(f->str, "all")) {
      outMask = ZONE_MASK_ALL;
      copyStr(outLabel, labelCap, "all");
      return true;
    }
    uint32_t chNum = 0;
    if (parseStrictUint32(f->str, chNum) && chNum >= 1 && chNum <= N_ZONES) {
      outMask = static_cast<uint8_t>(1U << (chNum - 1));
      snprintf(outLabel, labelCap, "%lu", static_cast<unsigned long>(chNum));
      return true;
    }
    return false;
  }
  if (f->type == JsonValType::Int) {
    if (f->intVal >= 1 && f->intVal <= N_ZONES) {
      outMask = static_cast<uint8_t>(1U << (f->intVal - 1));
      snprintf(outLabel, labelCap, "%lld", static_cast<long long>(f->intVal));
      return true;
    }
    return false;
  }
  return false;
}

bool parseOptionalUintField(const JsonField* f, bool& hasVal, uint32_t& outVal) {
  if (!f || f->type == JsonValType::Null) {
    hasVal = false;
    outVal = 0;
    return true;
  }
  if (f->type != JsonValType::Int || f->intVal < 0 || f->intVal > 0xFFFFFFFFLL) {
    return false;
  }
  hasVal = true;
  outVal = static_cast<uint32_t>(f->intVal);
  return true;
}

}  // namespace

Protocol::Protocol(Controller&   ctrl,
                   WriteLineFn   broadcastFn,
                   void*         broadcastCtx,
                   WifiCommandFn wifiFn,
                   void*         wifiCtx)
    : ctrl_(ctrl),
      broadcastFn_(broadcastFn),
      broadcastCtx_(broadcastCtx),
      wifiFn_(wifiFn),
      wifiCtx_(wifiCtx) {}

void Protocol::setDeviceId(const char* deviceId) {
  copyStr(deviceId_, sizeof(deviceId_), deviceId);
}

void Protocol::setBoardName(const char* boardName) {
  copyStr(boardName_, sizeof(boardName_), boardName);
}

void Protocol::setNetStatus(const NetStatus& net) {
  net_ = net;
}

void Protocol::sendBroadcast(const char* line) {
  if (broadcastFn_) {
    broadcastFn_(line, broadcastCtx_);
  }
}

void Protocol::sendReply(WriteLineFn replyFn, void* replyCtx, const char* line) {
  if (replyFn) {
    replyFn(line, replyCtx);
  } else {
    sendBroadcast(line);
  }
}

void Protocol::emitErrorTo(WriteLineFn replyFn,
                           void*       replyCtx,
                           const char* code,
                           const char* detail) {
  char buf[256];
  StrBuilder sb(buf, sizeof(buf));
  sb.appendRaw("{\"err\":");
  sb.appendJsonString(code ? code : "error");
  if (detail && detail[0] != '\0') {
    sb.appendRaw(",\"detail\":");
    sb.appendJsonString(detail);
  }
  sb.appendChar('}');
  sendReply(replyFn, replyCtx, buf);
}

void Protocol::emitBoot(uint32_t now) {
  sendBroadcast("READY");

  char pumpPins[48];
  char valvePins[48];
  formatChannelList(pumpPins, sizeof(pumpPins), CH_PUMP, N_ZONES);
  formatChannelList(valvePins, sizeof(valvePins), CH_VALVE, N_ZONES);

  char buf[256];
  StrBuilder sb(buf, sizeof(buf));
  sb.appendRaw("{\"ev\":\"boot\",\"device_id\":");
  sb.appendJsonString(deviceId_);
  sb.appendRaw(",\"fw\":");
  sb.appendJsonString(FW_VERSION);
  sb.appendRaw(",\"board\":");
  sb.appendJsonString(boardName_);
  sb.appendRaw(",\"driver\":\"pca9685@0x");
  char addrHex[8];
  snprintf(addrHex, sizeof(addrHex), "%02X", static_cast<unsigned>(PCA9685_I2C_ADDR));
  sb.appendRaw(addrHex);
  sb.appendRaw("\",\"pump_pin\":");
  sb.appendJsonString(pumpPins);
  sb.appendRaw(",\"valve_pin\":");
  sb.appendJsonString(valvePins);
  sb.appendRaw(",\"zones\":");
  sb.appendU32(N_ZONES);
  sb.appendChar('}');
  sendBroadcast(buf);

  if (!ctrl_.driverReady()) {
    char detail[64];
    snprintf(detail, sizeof(detail), "pca9685 not found at 0x%02X", static_cast<unsigned>(PCA9685_I2C_ADDR));
    emitErrorTo(broadcastFn_, broadcastCtx_, "driver_not_ready", detail);
  }

  emitState(now, true);
}

size_t Protocol::formatStateJson(char* out, size_t outSize, uint32_t now) const {
  char testBuf[8] = "-";
  if (ctrl_.testActive()) {
    formatTestName(testBuf, sizeof(testBuf), ctrl_.testKind(), ctrl_.testIdx());
  }

  StrBuilder sb(out, outSize);
  sb.appendRaw("{\"ev\":\"state\",\"device_id\":");
  sb.appendJsonString(deviceId_);
  sb.appendRaw(",\"fw\":");
  sb.appendJsonString(FW_VERSION);
  sb.appendRaw(",\"board\":");
  sb.appendJsonString(boardName_);
  sb.appendRaw(",\"driver_ready\":");
  sb.appendRaw(ctrl_.driverReady() ? "true" : "false");

  sb.appendRaw(",\"pump\":[");
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (i > 0) sb.appendChar(',');
    sb.appendChar(ctrl_.pumpOn(i) ? '1' : '0');
  }
  sb.appendRaw("],\"valve\":[");
  for (uint8_t i = 0; i < N_ZONES; ++i) {
    if (i > 0) sb.appendChar(',');
    sb.appendChar(ctrl_.valveOn(i) ? '1' : '0');
  }
  sb.appendRaw("],\"test\":");
  sb.appendJsonString(testBuf);

  const VacuumReading& vac = ctrl_.vacuum();
  sb.appendRaw(",\"sensor\":{\"present\":");
  sb.appendRaw(vac.present ? "true" : "false");
  sb.appendRaw(",\"vacuum_kpa\":");
  if (vac.present && vac.hasVacuum) {
    sb.appendFloat1(vac.vacuumKpa);
  } else {
    sb.appendRaw("null");
  }
  sb.appendRaw(",\"gripped\":");
  if (vac.present && vac.hasGripped) {
    sb.appendRaw(vac.gripped ? "true" : "false");
  } else {
    sb.appendRaw("null");
  }
  sb.appendChar('}');

  sb.appendRaw(",\"config\":{\"pick_ms\":");
  sb.appendU32(ctrl_.pickMs());
  sb.appendRaw(",\"drop_ms\":");
  sb.appendU32(ctrl_.dropMs());
  sb.appendRaw(",\"watchdog_ms\":");
  sb.appendU32(ctrl_.watchdogMs());
  sb.appendRaw(",\"mode\":");
  sb.appendJsonString(ctrl_.outMode() == OutMode::Servo ? "servo" : "digital");
  sb.appendChar('}');

  sb.appendRaw(",\"net\":{\"mode\":");
  sb.appendJsonString(net_.mode);
  sb.appendRaw(",\"ssid\":");
  sb.appendJsonString(net_.ssid);
  sb.appendRaw(",\"ip\":");
  sb.appendJsonString(net_.ip);
  sb.appendRaw(",\"rssi\":");
  if (net_.hasRssi) {
    sb.appendI32(net_.rssi);
  } else {
    sb.appendRaw("null");
  }
  sb.appendRaw(",\"mdns\":");
  sb.appendJsonString(net_.mdns);
  sb.appendRaw(",\"ws_control\":");
  sb.appendRaw(net_.wsControl ? "true" : "false");
  sb.appendRaw(",\"ws_views\":");
  sb.appendU32(net_.wsViews);
  sb.appendRaw(",\"ws_clients\":");
  sb.appendU32(net_.wsClients);
  sb.appendChar('}');

  sb.appendRaw(",\"up\":");
  sb.appendU32(now);
  sb.appendChar('}');
  return sb.len;
}

void Protocol::emitState(uint32_t now, bool force) {
  if (!ctrl_.consumeStateDirty(force)) {
    return;
  }
  char buf[STATE_JSON_BUF_LEN];
  formatStateJson(buf, sizeof(buf), now);
  sendBroadcast(buf);
}

void Protocol::emitWatchdog(uint32_t now) {
  sendBroadcast("{\"ev\":\"watchdog\"}");
  emitState(now, true);
}

void Protocol::emitWifiReset(uint32_t now) {
  sendBroadcast("{\"ev\":\"wifi_reset\"}");
  emitState(now, true);
}

void Protocol::handleLine(const char* line,
                          uint32_t    now,
                          WriteLineFn replyFn,
                          void*       replyCtx,
                          AccessRole  role) {
  const char* p = skipWs(line);
  if (!p || *p == '\0') return;

  if (*p == '{') {
    handleJsonObject(p, nullptr, now, replyFn, replyCtx, role);
  } else {
    handleTextLine(p, now, replyFn, replyCtx, role);
  }
}

int Protocol::handleRest(const char* cmdName,
                         const char* jsonBody,
                         uint32_t    now,
                         WriteLineFn replyFn,
                         void*       replyCtx,
                         AccessRole  role) {
  const char* body = skipWs(jsonBody);
  if (!body || *body == '\0') {
    body = "{}";
  }
  return handleJsonObject(body, cmdName, now, replyFn, replyCtx, role);
}

int Protocol::handleJsonObject(const char* json,
                               const char* forcedCmd,
                               uint32_t    now,
                               WriteLineFn replyFn,
                               void*       replyCtx,
                               AccessRole  role) {
  FlatJsonObj obj;
  if (!parseFlatJsonObject(json, obj)) {
    emitErrorTo(replyFn, replyCtx, "invalid_json", "malformed JSON object");
    return 400;
  }

  const JsonField* idField = obj.find("id");
  auto sendErr = [&](int httpCode, const char* code, const char* detail) -> int {
    char buf[256];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"err\":");
    sb.appendJsonString(code);
    if (detail && detail[0] != '\0') {
      sb.appendRaw(",\"detail\":");
      sb.appendJsonString(detail);
    }
    sb.appendChar('}');
    sendReply(replyFn, replyCtx, buf);
    return httpCode;
  };

  const char* cmd = forcedCmd;
  if (!cmd || cmd[0] == '\0') {
    const JsonField* cmdField = obj.find("cmd");
    if (!cmdField || cmdField->type != JsonValType::String || cmdField->str[0] == '\0') {
      return sendErr(400, "missing_cmd", "field 'cmd' is required");
    }
    cmd = cmdField->str;
  }

  if (equalsIgnoreCase(cmd, "status")) {
    // 铁律：只读查询绝不刷新 lastCmdAt（绝不喂看门狗）
    char stateBuf[STATE_JSON_BUF_LEN];
    formatStateJson(stateBuf, sizeof(stateBuf), now);
    sendReply(replyFn, replyCtx, stateBuf);
    return 200;
  }

  if (equalsIgnoreCase(cmd, "stop") || equalsIgnoreCase(cmd, "off")) {
    // 物理安全优先：急停对所有角色（control / view / HTTP）永远放行
    ctrl_.stop(now);
    char buf[96];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"ok\":\"stop\"}");
    sendReply(replyFn, replyCtx, buf);
    emitState(now, true);
    return 200;
  }

  const bool isControlCmd =
      equalsIgnoreCase(cmd, "ping") || equalsIgnoreCase(cmd, "pick") ||
      equalsIgnoreCase(cmd, "drop") || equalsIgnoreCase(cmd, "test") ||
      equalsIgnoreCase(cmd, "config") || equalsIgnoreCase(cmd, "wifi");
  if (isControlCmd && role != AccessRole::Full) {
    // 绝不调用 ctrl_.touch(now)，防止只读连接或被拦截请求喂看门狗
    if (role == AccessRole::ViewOnly) {
      return sendErr(403, "readonly_role", "view role only allows status and stop");
    }
    return sendErr(409, "control_busy", "a WebSocket control client is active");
  }

  if (equalsIgnoreCase(cmd, "ping")) {
    ctrl_.touch(now);
    char buf[128];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"ok\":\"ping\",\"up\":");
    sb.appendU32(now);
    sb.appendChar('}');
    sendReply(replyFn, replyCtx, buf);
    return 200;
  }

  if (equalsIgnoreCase(cmd, "pick")) {
    uint8_t mask = 0;
    char chLabel[8] = "";
    if (!parseZoneField(obj.find("ch"), mask, chLabel, sizeof(chLabel))) {
      return sendErr(400, "invalid_channel", "ch must be 'all' or 1..N");
    }
    bool hasMs = false;
    uint32_t ms = 0;
    if (!parseOptionalUintField(obj.find("ms"), hasMs, ms)) {
      return sendErr(400, "invalid_param", "ms must be a non-negative integer");
    }
    ctrl_.pick(mask, ms, hasMs, now);

    char buf[128];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"ok\":\"pick\",\"ch\":");
    if (strcmp(chLabel, "all") == 0) {
      sb.appendJsonString("all");
    } else {
      sb.appendRaw(chLabel);
    }
    sb.appendChar('}');
    sendReply(replyFn, replyCtx, buf);
    emitState(now, true);
    return 200;
  }

  if (equalsIgnoreCase(cmd, "drop")) {
    uint8_t mask = 0;
    char chLabel[8] = "";
    if (!parseZoneField(obj.find("ch"), mask, chLabel, sizeof(chLabel))) {
      return sendErr(400, "invalid_channel", "ch must be 'all' or 1..N");
    }
    bool hasMs = false;
    uint32_t ms = 0;
    if (!parseOptionalUintField(obj.find("ms"), hasMs, ms)) {
      return sendErr(400, "invalid_param", "ms must be a non-negative integer");
    }
    ctrl_.drop(mask, ms, hasMs, now);

    char buf[128];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"ok\":\"drop\",\"ch\":");
    if (strcmp(chLabel, "all") == 0) {
      sb.appendJsonString("all");
    } else {
      sb.appendRaw(chLabel);
    }
    sb.appendChar('}');
    sendReply(replyFn, replyCtx, buf);
    emitState(now, true);
    return 200;
  }

  if (equalsIgnoreCase(cmd, "test")) {
    const JsonField* tf = obj.find("target");
    uint8_t kind = 0;
    uint8_t idx  = 0;
    if (!tf || tf->type != JsonValType::String || !parseTestTarget(tf->str, kind, idx)) {
      return sendErr(400, "invalid_target", "target must be P1..PN or V1..VN");
    }
    bool hasMs = false;
    uint32_t reqMs = TEST_DEFAULT_MS;
    if (!parseOptionalUintField(obj.find("ms"), hasMs, reqMs)) {
      return sendErr(400, "invalid_param", "ms must be a non-negative integer");
    }
    const uint32_t actualMs = ctrl_.testChannel(kind, idx, hasMs ? reqMs : TEST_DEFAULT_MS, now);

    char chName[8];
    formatTestName(chName, sizeof(chName), kind, idx);
    char buf[128];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"ok\":\"test\",\"target\":");
    sb.appendJsonString(chName);
    sb.appendRaw(",\"ms\":");
    sb.appendU32(actualMs);
    sb.appendChar('}');
    sendReply(replyFn, replyCtx, buf);
    emitState(now, true);
    return 200;
  }

  if (equalsIgnoreCase(cmd, "config")) {
    ConfigPatch patch;
    if (!parseOptionalUintField(obj.find("pick_ms"), patch.hasPickMs, patch.pickMs)) {
      return sendErr(400, "invalid_param", "pick_ms must be non-negative integer");
    }
    if (!parseOptionalUintField(obj.find("drop_ms"), patch.hasDropMs, patch.dropMs)) {
      return sendErr(400, "invalid_param", "drop_ms must be non-negative integer");
    }
    const JsonField* wdField = obj.find("watchdog_ms");
    if (!wdField) wdField = obj.find("watchdog");
    if (!parseOptionalUintField(wdField, patch.hasWatchdogMs, patch.watchdogMs)) {
      return sendErr(400, "invalid_param", "watchdog_ms must be non-negative integer");
    }
    const JsonField* modeField = obj.find("mode");
    if (modeField && modeField->type != JsonValType::Null) {
      if (modeField->type != JsonValType::String) {
        return sendErr(400, "invalid_param", "mode must be 'servo' or 'digital'");
      }
      if (equalsIgnoreCase(modeField->str, "servo")) {
        patch.hasMode = true;
        patch.mode    = OutMode::Servo;
      } else if (equalsIgnoreCase(modeField->str, "digital")) {
        patch.hasMode = true;
        patch.mode    = OutMode::Digital;
      } else {
        return sendErr(400, "invalid_param", "mode must be 'servo' or 'digital'");
      }
    }

    ctrl_.applyConfig(patch, now);
    char buf[128];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"ok\":\"config\",\"watchdog_ms\":");
    sb.appendU32(ctrl_.watchdogMs());
    sb.appendChar('}');
    sendReply(replyFn, replyCtx, buf);
    emitState(now, true);
    return 200;
  }

  if (equalsIgnoreCase(cmd, "wifi")) {
    if (!wifiFn_) {
      return sendErr(503, "wifi_unavailable", "wifi manager not attached");
    }
    WifiCommand wcmd;
    const JsonField* actionField = obj.find("action");
    if (actionField && actionField->type != JsonValType::Null) {
      if (actionField->type != JsonValType::String) {
        return sendErr(400, "invalid_param", "action must be 'set' or 'reset'");
      }
      if (equalsIgnoreCase(actionField->str, "reset")) {
        wcmd.action = WifiAction::Reset;
      } else if (equalsIgnoreCase(actionField->str, "set")) {
        wcmd.action = WifiAction::Set;
      } else {
        return sendErr(400, "invalid_param", "action must be 'set' or 'reset'");
      }
    }

    if (wcmd.action == WifiAction::Set) {
      const JsonField* ssidField = obj.find("ssid");
      if (!ssidField || ssidField->type != JsonValType::String || ssidField->str[0] == '\0') {
        return sendErr(400, "invalid_param", "ssid is required");
      }
      if (strlen(ssidField->str) >= sizeof(wcmd.ssid)) {
        return sendErr(400, "invalid_param", "ssid exceeds 32 bytes");
      }
      copyStr(wcmd.ssid, sizeof(wcmd.ssid), ssidField->str);

      const JsonField* passField = obj.find("password");
      if (passField && passField->type != JsonValType::Null) {
        if (passField->type != JsonValType::String) {
          return sendErr(400, "invalid_param", "password must be string");
        }
        if (strlen(passField->str) >= sizeof(wcmd.password)) {
          return sendErr(400, "invalid_param", "password exceeds 64 bytes");
        }
        copyStr(wcmd.password, sizeof(wcmd.password), passField->str);
        wcmd.hasPassword = true;
      }

      const JsonField* hostField = obj.find("hostname");
      if (hostField && hostField->type != JsonValType::Null) {
        if (hostField->type != JsonValType::String || hostField->str[0] == '\0') {
          return sendErr(400, "invalid_param", "hostname must be non-empty string");
        }
        if (strlen(hostField->str) >= sizeof(wcmd.hostname)) {
          return sendErr(400, "invalid_param", "hostname exceeds 32 bytes");
        }
        copyStr(wcmd.hostname, sizeof(wcmd.hostname), hostField->str);
        wcmd.hasHostname = true;
      }
    }

    char errDetail[96] = "";
    if (!wifiFn_(wcmd, errDetail, sizeof(errDetail), wifiCtx_)) {
      return sendErr(400, "wifi_failed", errDetail[0] ? errDetail : "wifi command rejected");
    }

    char buf[128];
    StrBuilder sb(buf, sizeof(buf));
    sb.appendChar('{');
    appendIdPrefix(sb, idField);
    sb.appendRaw("\"ok\":\"wifi\",\"action\":");
    sb.appendJsonString(wcmd.action == WifiAction::Reset ? "reset" : "set");
    sb.appendChar('}');
    sendReply(replyFn, replyCtx, buf);
    return 200;
  }

  return sendErr(404, "unknown_command", cmd);
}

void Protocol::handleTextLine(const char* line,
                              uint32_t    now,
                              WriteLineFn replyFn,
                              void*       replyCtx,
                              AccessRole  role) {
  char copy[SERIAL_LINE_BUF_LEN];
  copyStr(copy, sizeof(copy), line);

  char* tokens[4] = {};
  size_t ntok = 0;
  char* p = copy;
  while (*p && ntok < 4) {
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0') break;
    tokens[ntok++] = p;
    while (*p && *p != ' ' && *p != '\t') ++p;
    if (*p) *p++ = '\0';
  }
  if (ntok == 0) return;

  const char* cmd = tokens[0];
  const char* a1  = (ntok > 1) ? tokens[1] : nullptr;
  const char* a2  = (ntok > 2) ? tokens[2] : nullptr;

  if (equalsIgnoreCase(cmd, "STATUS")) {
    // 只读查询绝不喂看门狗
    char stateBuf[STATE_JSON_BUF_LEN];
    formatStateJson(stateBuf, sizeof(stateBuf), now);
    sendReply(replyFn, replyCtx, stateBuf);
    return;
  }

  if (equalsIgnoreCase(cmd, "STOP") || equalsIgnoreCase(cmd, "OFF")) {
    // 急停对所有角色永远放行
    ctrl_.stop(now);
    sendReply(replyFn, replyCtx, "{\"ok\":\"stop\"}");
    emitState(now, true);
    return;
  }

  if (equalsIgnoreCase(cmd, "HELP")) {
    sendReply(replyFn, replyCtx,
              "JSON: {\"cmd\":\"pick|drop|stop|test|status|ping|config|wifi\",...} | "
              "TEXT: PICK[1|2] [ms] | DROP[1|2] [ms] | STOP | TEST P1|P2|V1|V2 [ms] | "
              "SET pick_ms|drop_ms|watchdog N | MODE servo|digital | WIFI <ssid> [pass] | WIFI RESET | STATUS | PING");
    return;
  }

  const bool isControlText =
      equalsIgnoreCase(cmd, "PING") || strncasecmp(cmd, "PICK", 4) == 0 ||
      strncasecmp(cmd, "DROP", 4) == 0 || equalsIgnoreCase(cmd, "TEST") ||
      equalsIgnoreCase(cmd, "MODE") || equalsIgnoreCase(cmd, "SET") ||
      equalsIgnoreCase(cmd, "WIFI");
  if (isControlText && role != AccessRole::Full) {
    if (role == AccessRole::ViewOnly) {
      emitErrorTo(replyFn, replyCtx, "readonly_role", "view role only allows status and stop");
    } else {
      emitErrorTo(replyFn, replyCtx, "control_busy", "a WebSocket control client is active");
    }
    return;
  }

  if (equalsIgnoreCase(cmd, "PING")) {
    ctrl_.touch(now);
    sendReply(replyFn, replyCtx, "PONG");
    return;
  }

  // 支持 PICK / PICK1 / PICK2 ...
  if (strncasecmp(cmd, "PICK", 4) == 0) {
    uint8_t mask = ZONE_MASK_ALL;
    if (cmd[4] != '\0') {
      uint32_t zone = 0;
      if (!parseStrictUint32(cmd + 4, zone) || zone < 1 || zone > N_ZONES) {
        emitErrorTo(replyFn, replyCtx, "invalid_channel", "use PICK or PICK1..PICKN");
        return;
      }
      mask = static_cast<uint8_t>(1U << (zone - 1));
    }
    bool hasMs = false;
    uint32_t ms = 0;
    if (a1 != nullptr) {
      if (!parseStrictUint32(a1, ms)) {
        emitErrorTo(replyFn, replyCtx, "invalid_param", "ms must be non-negative integer");
        return;
      }
      hasMs = true;
    }
    ctrl_.pick(mask, ms, hasMs, now);
    sendReply(replyFn, replyCtx, "{\"ok\":\"pick\"}");
    emitState(now, true);
    return;
  }

  // 支持 DROP / DROP1 / DROP2 ...
  if (strncasecmp(cmd, "DROP", 4) == 0) {
    uint8_t mask = ZONE_MASK_ALL;
    if (cmd[4] != '\0') {
      uint32_t zone = 0;
      if (!parseStrictUint32(cmd + 4, zone) || zone < 1 || zone > N_ZONES) {
        emitErrorTo(replyFn, replyCtx, "invalid_channel", "use DROP or DROP1..DROPN");
        return;
      }
      mask = static_cast<uint8_t>(1U << (zone - 1));
    }
    bool hasMs = false;
    uint32_t ms = 0;
    if (a1 != nullptr) {
      if (!parseStrictUint32(a1, ms)) {
        emitErrorTo(replyFn, replyCtx, "invalid_param", "ms must be non-negative integer");
        return;
      }
      hasMs = true;
    }
    ctrl_.drop(mask, ms, hasMs, now);
    sendReply(replyFn, replyCtx, "{\"ok\":\"drop\"}");
    emitState(now, true);
    return;
  }

  if (equalsIgnoreCase(cmd, "TEST")) {
    uint8_t kind = 0;
    uint8_t idx  = 0;
    if (!a1 || !parseTestTarget(a1, kind, idx)) {
      emitErrorTo(replyFn, replyCtx, "invalid_target", "TEST needs P1|P2|V1|V2");
      return;
    }
    uint32_t reqMs = TEST_DEFAULT_MS;
    if (a2 != nullptr && !parseStrictUint32(a2, reqMs)) {
      emitErrorTo(replyFn, replyCtx, "invalid_param", "ms must be non-negative integer");
      return;
    }
    const uint32_t actualMs = ctrl_.testChannel(kind, idx, reqMs, now);
    char chName[8];
    formatTestName(chName, sizeof(chName), kind, idx);
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"ok\":\"test\",\"target\":\"%s\",\"ms\":%lu}",
             chName, static_cast<unsigned long>(actualMs));
    sendReply(replyFn, replyCtx, buf);
    emitState(now, true);
    return;
  }

  if (equalsIgnoreCase(cmd, "MODE")) {
    if (!a1) {
      emitErrorTo(replyFn, replyCtx, "invalid_param", "MODE needs servo|digital");
      return;
    }
    if (equalsIgnoreCase(a1, "servo")) {
      ctrl_.setMode(OutMode::Servo, now);
    } else if (equalsIgnoreCase(a1, "digital")) {
      ctrl_.setMode(OutMode::Digital, now);
    } else {
      emitErrorTo(replyFn, replyCtx, "invalid_param", "MODE needs servo|digital");
      return;
    }
    sendReply(replyFn, replyCtx, "{\"ok\":\"mode\"}");
    emitState(now, true);
    return;
  }

  if (equalsIgnoreCase(cmd, "SET")) {
    if (!a1 || !a2) {
      emitErrorTo(replyFn, replyCtx, "invalid_param", "SET needs key value");
      return;
    }
    uint32_t val = 0;
    if (!parseStrictUint32(a2, val)) {
      emitErrorTo(replyFn, replyCtx, "invalid_param", "value must be non-negative integer");
      return;
    }
    ConfigPatch patch;
    if (equalsIgnoreCase(a1, "pick_ms")) {
      patch.hasPickMs = true;
      patch.pickMs    = val;
    } else if (equalsIgnoreCase(a1, "drop_ms")) {
      patch.hasDropMs = true;
      patch.dropMs    = val;
    } else if (equalsIgnoreCase(a1, "watchdog") || equalsIgnoreCase(a1, "watchdog_ms")) {
      patch.hasWatchdogMs = true;
      patch.watchdogMs    = val;
    } else {
      emitErrorTo(replyFn, replyCtx, "unknown_key", a1);
      return;
    }
    ctrl_.applyConfig(patch, now);
    sendReply(replyFn, replyCtx, "{\"ok\":\"config\"}");
    emitState(now, true);
    return;
  }

  if (equalsIgnoreCase(cmd, "WIFI")) {
    if (!wifiFn_) {
      emitErrorTo(replyFn, replyCtx, "wifi_unavailable", "wifi manager not attached");
      return;
    }
    if (!a1) {
      emitErrorTo(replyFn, replyCtx, "invalid_param", "WIFI <ssid> [password] | WIFI RESET");
      return;
    }
    WifiCommand wcmd;
    if (equalsIgnoreCase(a1, "RESET") && !a2) {
      wcmd.action = WifiAction::Reset;
    } else {
      if (strlen(a1) >= sizeof(wcmd.ssid)) {
        emitErrorTo(replyFn, replyCtx, "invalid_param", "ssid exceeds 32 bytes");
        return;
      }
      if (a2 && strlen(a2) >= sizeof(wcmd.password)) {
        emitErrorTo(replyFn, replyCtx, "invalid_param", "password exceeds 64 bytes");
        return;
      }
      wcmd.action = WifiAction::Set;
      copyStr(wcmd.ssid, sizeof(wcmd.ssid), a1);
      if (a2) {
        copyStr(wcmd.password, sizeof(wcmd.password), a2);
        wcmd.hasPassword = true;
      }
    }
    char errDetail[96] = "";
    if (!wifiFn_(wcmd, errDetail, sizeof(errDetail), wifiCtx_)) {
      emitErrorTo(replyFn, replyCtx, "wifi_failed", errDetail[0] ? errDetail : "wifi rejected");
      return;
    }
    sendReply(replyFn, replyCtx, wcmd.action == WifiAction::Reset
                                     ? "{\"ok\":\"wifi\",\"action\":\"reset\"}"
                                     : "{\"ok\":\"wifi\",\"action\":\"set\"}");
    return;
  }

  // 未知命令/串口杂波：绝不调用 ctrl_.touch(now)
  emitErrorTo(replyFn, replyCtx, "unknown_command", cmd);
}

}  // namespace sucker
