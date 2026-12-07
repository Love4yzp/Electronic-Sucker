#include "sucker/protocol.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace sucker {
namespace {

constexpr size_t STATE_JSON_BUF_LEN = 640;
constexpr size_t MAX_JSON_FIELDS    = 12;

bool eqCI(const char* a, const char* b) {
  if (!a || !b) return false;
  while (*a && *b) {
    if (tolower(static_cast<unsigned char>(*a++)) != tolower(static_cast<unsigned char>(*b++))) return false;
  }
  return *a == '\0' && *b == '\0';
}

const char* skipWs(const char* p) {
  while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
  return p;
}

struct StrBuilder {
  char* buf; size_t cap, len = 0;
  StrBuilder(char* b, size_t c) : buf(b), cap(c) { if (buf && cap) buf[0] = '\0'; }
  void ch(char c) { if (len + 1 < cap) { buf[len++] = c; buf[len] = '\0'; } }
  void raw(const char* s) {
    if (!s) return;
    while (*s && len + 1 < cap) buf[len++] = *s++;
    if (cap) buf[len] = '\0';
  }
  void fmt(const char* pat, ...) {
    if (len + 1 >= cap) return;
    va_list ap; va_start(ap, pat);
    const int n = vsnprintf(buf + len, cap - len, pat, ap);
    va_end(ap);
    if (n > 0) len += static_cast<size_t>(n) < cap - len ? static_cast<size_t>(n) : cap - len - 1;
  }
  void str(const char* s) {
    ch('"');
    for (const auto* p = reinterpret_cast<const unsigned char*>(s ? s : ""); *p; ++p) {
      switch (*p) {
        case '"': raw("\\\""); break;  case '\\': raw("\\\\"); break;
        case '\b': raw("\\b"); break;  case '\f': raw("\\f"); break;
        case '\n': raw("\\n"); break;  case '\r': raw("\\r"); break;
        case '\t': raw("\\t"); break;
        default:
          if (*p < 0x20) fmt("\\u%04x", static_cast<unsigned>(*p));
          else ch(static_cast<char>(*p));
      }
    }
    ch('"');
  }
};

bool parseStrictU32(const char* s, uint32_t& out) {
  if (!s || !*s) return false;
  uint32_t v = 0;
  for (const char* p = s; *p; ++p) {
    if (*p < '0' || *p > '9') return false;
    const uint32_t d = static_cast<uint32_t>(*p - '0');
    if (v > (0xFFFFFFFFUL - d) / 10UL) return false;
    v = v * 10UL + d;
  }
  out = v;
  return true;
}

bool parseTestTarget(const char* tok, uint8_t& kind, uint8_t& idx) {
  if (!tok || !tok[0] || !tok[1]) return false;
  const char pfx = static_cast<char>(toupper(static_cast<unsigned char>(tok[0])));
  uint32_t num = 0;
  if ((pfx != 'P' && pfx != 'V') || !parseStrictU32(tok + 1, num) || num == 0 || num > N_ZONES) return false;
  kind = (pfx == 'P') ? 0 : 1;
  idx  = static_cast<uint8_t>(num - 1);
  return true;
}

enum class JType : uint8_t { None, String, Int, Bool, Null };

struct JField {
  char key[24] = "", str[68] = "";
  JType type = JType::None;
  int64_t intVal = 0;
  bool boolVal = false;
};

struct FlatJson {
  JField fields[MAX_JSON_FIELDS];
  size_t count = 0;

  const JField* find(const char* k) const {
    for (size_t i = 0; i < count; ++i) if (strcmp(fields[i].key, k) == 0) return &fields[i];
    return nullptr;
  }
  bool addStr(const char* k, const char* v) {
    if (count >= MAX_JSON_FIELDS || !v || strlen(v) >= sizeof(fields[0].str)) return false;
    JField& f = fields[count++]; f = JField{}; f.type = JType::String;
    copyStr(f.key, sizeof(f.key), k); copyStr(f.str, sizeof(f.str), v);
    return true;
  }
  void addInt(const char* k, int64_t v) {
    if (count >= MAX_JSON_FIELDS) return;
    JField& f = fields[count++]; f = JField{}; f.type = JType::Int; f.intVal = v;
    copyStr(f.key, sizeof(f.key), k);
  }
};

bool parseJsonStr(const char*& p, char* out, size_t cap) {
  if (*p++ != '"') return false;
  size_t len = 0;
  while (*p && *p != '"') {
    char c = *p++;
    if (c == '\\') {
      switch (*p++) {
        case '"': c = '"'; break;  case '\\': c = '\\'; break; case '/': c = '/'; break;
        case 'b': c = '\b'; break; case 'f': c = '\f'; break;  case 'n': c = '\n'; break;
        case 'r': c = '\r'; break; case 't': c = '\t'; break;
        default: return false;
      }
    } else if (static_cast<unsigned char>(c) < 0x20) return false;
    if (len + 1 >= cap) return false;  // 拒绝静默截断（防 Wi-Fi 密码截断）
    out[len++] = c;
  }
  if (*p != '"') return false;
  ++p; out[len] = '\0';
  return true;
}

bool parseFlatJson(const char* input, FlatJson& out) {
  out.count = 0;
  const char* p = skipWs(input);
  if (!p || *p != '{') return false;
  p = skipWs(p + 1);
  if (*p == '}') return *skipWs(p + 1) == '\0';

  while (*p) {
    if (out.count >= MAX_JSON_FIELDS) return false;
    JField& f = out.fields[out.count]; f = JField{};
    if (!parseJsonStr(p, f.key, sizeof(f.key))) return false;
    p = skipWs(p); if (*p != ':') return false; p = skipWs(p + 1);

    if (*p == '"') {
      f.type = JType::String;
      if (!parseJsonStr(p, f.str, sizeof(f.str))) return false;
    } else if (*p == '-' || (*p >= '0' && *p <= '9')) {
      f.type = JType::Int; errno = 0; char* end = nullptr;
      const long long v = strtoll(p, &end, 10);
      if (errno == ERANGE || end == p || *end == '.' || *end == 'e' || *end == 'E') return false;
      f.intVal = static_cast<int64_t>(v); p = end;
    } else if (strncmp(p, "true", 4) == 0)  { f.type = JType::Bool; f.boolVal = true;  p += 4; }
    else if (strncmp(p, "false", 5) == 0)   { f.type = JType::Bool; f.boolVal = false; p += 5; }
    else if (strncmp(p, "null", 4) == 0)    { f.type = JType::Null; p += 4; }
    else return false;

    ++out.count; p = skipWs(p);
    if (*p == ',') { p = skipWs(p + 1); if (*p == '}') return false; continue; }
    return *p == '}' && *skipWs(p + 1) == '\0';
  }
  return false;
}

bool parseZoneField(const JField* f, uint8_t& mask, char* label, size_t cap) {
  if (!f || f->type == JType::Null) { mask = ZONE_MASK_ALL; copyStr(label, cap, "all"); return true; }
  uint32_t n = 0;
  if (f->type == JType::String) {
    if (eqCI(f->str, "all")) { mask = ZONE_MASK_ALL; copyStr(label, cap, "all"); return true; }
    if (!parseStrictU32(f->str, n) || n < 1 || n > N_ZONES) return false;
  } else if (f->type == JType::Int && f->intVal >= 1 && f->intVal <= N_ZONES) {
    n = static_cast<uint32_t>(f->intVal);
  } else {
    return false;
  }
  mask = static_cast<uint8_t>(1U << (n - 1));
  snprintf(label, cap, "%lu", static_cast<unsigned long>(n));
  return true;
}

bool parseOptU32(const JField* f, bool& hasVal, uint32_t& out) {
  if (!f || f->type == JType::Null) { hasVal = false; out = 0; return true; }
  if (f->type != JType::Int || f->intVal < 0 || f->intVal > 0xFFFFFFFFLL) return false;
  hasVal = true; out = static_cast<uint32_t>(f->intVal);
  return true;
}

bool parseModeStr(const char* s, OutMode& mode) {
  if (eqCI(s, "servo")) { mode = OutMode::Servo; return true; }
  if (eqCI(s, "digital")) { mode = OutMode::Digital; return true; }
  return false;
}

}  // namespace

Protocol::Protocol(Controller& ctrl, WriteLineFn broadcastFn, void* broadcastCtx,
                   WifiCommandFn wifiFn, void* wifiCtx)
    : ctrl_(ctrl), broadcastFn_(broadcastFn), broadcastCtx_(broadcastCtx),
      wifiFn_(wifiFn), wifiCtx_(wifiCtx) {}

void Protocol::emitErrorTo(WriteLineFn replyFn, void* replyCtx, const char* code, const char* detail) {
  char buf[256]; StrBuilder sb(buf, sizeof(buf));
  sb.raw("{\"err\":"); sb.str(code ? code : "error");
  if (detail && detail[0]) { sb.raw(",\"detail\":"); sb.str(detail); }
  sb.ch('}');
  sendReply(replyFn, replyCtx, buf);
}

void Protocol::emitBoot(uint32_t now) {
  sendBroadcast("READY");
  auto fmtChs = [](char* out, size_t cap, const uint8_t* chs) {
    StrBuilder s(out, cap);
    for (uint8_t i = 0; i < N_ZONES; ++i) s.fmt("%sCH%u", i ? "," : "", chs[i]);
  };
  char pumpPins[48], valvePins[48], buf[256];
  fmtChs(pumpPins, sizeof(pumpPins), CH_PUMP);
  fmtChs(valvePins, sizeof(valvePins), CH_VALVE);

  StrBuilder sb(buf, sizeof(buf));
  sb.raw("{\"ev\":\"boot\",\"device_id\":"); sb.str(deviceId_);
  sb.raw(",\"fw\":"); sb.str(FW_VERSION); sb.raw(",\"board\":"); sb.str(boardName_);
  sb.fmt(",\"driver\":\"pca9685@0x%02X\",\"pump_pin\":", static_cast<unsigned>(PCA9685_I2C_ADDR));
  sb.str(pumpPins); sb.raw(",\"valve_pin\":"); sb.str(valvePins);
  sb.fmt(",\"zones\":%u}", static_cast<unsigned>(N_ZONES));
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
    snprintf(testBuf, sizeof(testBuf), "%c%u", ctrl_.testKind() == 0 ? 'P' : 'V',
             static_cast<unsigned>(ctrl_.testIdx() + 1));
  }
  StrBuilder sb(out, outSize);
  sb.raw("{\"ev\":\"state\",\"device_id\":"); sb.str(deviceId_);
  sb.raw(",\"fw\":"); sb.str(FW_VERSION); sb.raw(",\"board\":"); sb.str(boardName_);
  sb.fmt(",\"driver_ready\":%s,\"pump\":[", ctrl_.driverReady() ? "true" : "false");
  for (uint8_t i = 0; i < N_ZONES; ++i) { if (i) sb.ch(','); sb.ch(ctrl_.pumpOn(i) ? '1' : '0'); }
  sb.raw("],\"valve\":[");
  for (uint8_t i = 0; i < N_ZONES; ++i) { if (i) sb.ch(','); sb.ch(ctrl_.valveOn(i) ? '1' : '0'); }
  sb.raw("],\"test\":"); sb.str(testBuf);

  const VacuumReading& v = ctrl_.vacuum();
  sb.fmt(",\"sensor\":{\"present\":%s,\"vacuum_kpa\":", v.present ? "true" : "false");
  if (v.present && v.hasVacuum) sb.fmt("%.1f", static_cast<double>(v.vacuumKpa)); else sb.raw("null");
  sb.raw(",\"gripped\":");
  if (v.present && v.hasGripped) sb.raw(v.gripped ? "true" : "false"); else sb.raw("null");

  sb.fmt("},\"config\":{\"pick_ms\":%lu,\"drop_ms\":%lu,\"watchdog_ms\":%lu,\"mode\":",
         static_cast<unsigned long>(ctrl_.pickMs()), static_cast<unsigned long>(ctrl_.dropMs()),
         static_cast<unsigned long>(ctrl_.watchdogMs()));
  sb.str(ctrl_.outMode() == OutMode::Servo ? "servo" : "digital");

  sb.raw("},\"net\":{\"mode\":"); sb.str(net_.mode); sb.raw(",\"ssid\":"); sb.str(net_.ssid);
  sb.raw(",\"ip\":"); sb.str(net_.ip); sb.raw(",\"rssi\":");
  if (net_.hasRssi) sb.fmt("%d", static_cast<int>(net_.rssi)); else sb.raw("null");
  sb.raw(",\"mdns\":"); sb.str(net_.mdns);
  sb.fmt(",\"ws_control\":%s,\"ws_views\":%u,\"ws_clients\":%u},\"up\":%lu}",
         net_.wsControl ? "true" : "false", static_cast<unsigned>(net_.wsViews),
         static_cast<unsigned>(net_.wsClients), static_cast<unsigned long>(now));
  return sb.len;
}

void Protocol::emitState(uint32_t now, bool force) {
  if (!ctrl_.consumeStateDirty(force)) return;
  char buf[STATE_JSON_BUF_LEN];
  formatStateJson(buf, sizeof(buf), now);
  sendBroadcast(buf);
}

void Protocol::emitWatchdog(uint32_t now) { sendBroadcast("{\"ev\":\"watchdog\"}"); emitState(now, true); }
void Protocol::emitWifiReset(uint32_t now) { sendBroadcast("{\"ev\":\"wifi_reset\"}"); emitState(now, true); }

void Protocol::handleLine(const char* line, uint32_t now, WriteLineFn replyFn, void* replyCtx, AccessRole role) {
  const char* p = skipWs(line);
  if (!p || !*p) return;
  if (*p == '{') handleJsonObject(p, nullptr, now, replyFn, replyCtx, role);
  else handleTextLine(p, now, replyFn, replyCtx, role);
}

int Protocol::handleRest(const char* cmdName, const char* jsonBody, uint32_t now,
                         WriteLineFn replyFn, void* replyCtx, AccessRole role) {
  const char* body = skipWs(jsonBody);
  return handleJsonObject((body && *body) ? body : "{}", cmdName, now, replyFn, replyCtx, role);
}

int Protocol::executeObj(const void* flatObjPtr, const char* cmd, uint32_t now,
                         WriteLineFn replyFn, void* replyCtx, AccessRole role, bool textMode) {
  const auto& obj       = *static_cast<const FlatJson*>(flatObjPtr);
  const JField* idField = obj.find("id");

  auto sendObj = [&](int code, const char* key, const char* val, const char* extraKey = nullptr,
                     const char* extraVal = nullptr, bool rawExtra = false) -> int {
    char buf[256]; StrBuilder sb(buf, sizeof(buf));
    sb.ch('{');
    if (idField && idField->type == JType::Int) sb.fmt("\"id\":%lld,", static_cast<long long>(idField->intVal));
    else if (idField && idField->type == JType::String) { sb.raw("\"id\":"); sb.str(idField->str); sb.ch(','); }
    sb.ch('"'); sb.raw(key); sb.raw("\":"); sb.str(val);
    if (extraKey && extraVal && extraVal[0]) {
      sb.raw(",\""); sb.raw(extraKey); sb.raw("\":");
      if (rawExtra) sb.raw(extraVal); else sb.str(extraVal);
    } else if (!extraKey && extraVal) {
      sb.raw(extraVal);
    }
    sb.ch('}');
    sendReply(replyFn, replyCtx, buf);
    return code;
  };
  auto sendErr = [&](int code, const char* err, const char* detail = nullptr) {
    return sendObj(code, "err", err, detail ? "detail" : nullptr, detail);
  };
  auto sendOk = [&](const char* okName, const char* extraRaw = nullptr) {
    return sendObj(200, "ok", okName, nullptr, extraRaw);
  };

  if (eqCI(cmd, "status")) {
    char stateBuf[STATE_JSON_BUF_LEN];
    formatStateJson(stateBuf, sizeof(stateBuf), now);
    sendReply(replyFn, replyCtx, stateBuf);
    return 200;
  }
  if (eqCI(cmd, "stop") || eqCI(cmd, "off")) {
    ctrl_.stop(now); sendOk("stop"); emitState(now, true); return 200;
  }

  const bool isPick = eqCI(cmd, "pick"), isDrop = eqCI(cmd, "drop");
  const bool isMode = textMode && eqCI(cmd, "mode");
  if (!isPick && !isDrop && !isMode && !eqCI(cmd, "ping") && !eqCI(cmd, "test") &&
      !eqCI(cmd, "config") && !eqCI(cmd, "wifi")) {
    return sendErr(404, "unknown_command", cmd);
  }
  if (role != AccessRole::Full) {
    return role == AccessRole::ViewOnly
               ? sendErr(403, "readonly_role", "view role only allows status and stop")
               : sendErr(409, "control_busy", "a WebSocket control client is active");
  }

  if (eqCI(cmd, "ping")) {
    ctrl_.touch(now);
    if (textMode) { sendReply(replyFn, replyCtx, "PONG"); return 200; }
    char extra[32]; snprintf(extra, sizeof(extra), ",\"up\":%lu", static_cast<unsigned long>(now));
    return sendOk("ping", extra);
  }

  if (isPick || isDrop) {
    uint8_t mask = 0; char chLabel[8] = ""; bool hasMs = false; uint32_t ms = 0;
    if (!parseZoneField(obj.find("ch"), mask, chLabel, sizeof(chLabel))) {
      return sendErr(400, "invalid_channel", "ch must be 'all' or 1..N");
    }
    if (!parseOptU32(obj.find("ms"), hasMs, ms)) return sendErr(400, "invalid_param", "invalid ms");
    if (isPick) ctrl_.pick(mask, ms, hasMs, now); else ctrl_.drop(mask, ms, hasMs, now);
    char extra[32];
    snprintf(extra, sizeof(extra), strcmp(chLabel, "all") == 0 ? ",\"ch\":\"all\"" : ",\"ch\":%s", chLabel);
    sendOk(isPick ? "pick" : "drop", textMode ? nullptr : extra);
    emitState(now, true);
    return 200;
  }

  if (eqCI(cmd, "test")) {
    const JField* tf = obj.find("target");
    uint8_t kind = 0, idx = 0; bool hasMs = false; uint32_t reqMs = TEST_DEFAULT_MS;
    if (!tf || tf->type != JType::String || !parseTestTarget(tf->str, kind, idx)) {
      return sendErr(400, "invalid_target", "target must be P1..PN or V1..VN");
    }
    if (!parseOptU32(obj.find("ms"), hasMs, reqMs)) return sendErr(400, "invalid_param", "invalid ms");
    char extra[48];
    snprintf(extra, sizeof(extra), ",\"target\":\"%c%u\",\"ms\":%lu", kind == 0 ? 'P' : 'V',
             static_cast<unsigned>(idx + 1),
             static_cast<unsigned long>(ctrl_.testChannel(kind, idx, hasMs ? reqMs : TEST_DEFAULT_MS, now)));
    sendOk("test", extra); emitState(now, true);
    return 200;
  }

  if (eqCI(cmd, "config") || isMode) {
    ConfigPatch p;
    const JField* wd = obj.find("watchdog_ms") ? obj.find("watchdog_ms") : obj.find("watchdog");
    if (!parseOptU32(obj.find("pick_ms"), p.hasPickMs, p.pickMs) ||
        !parseOptU32(obj.find("drop_ms"), p.hasDropMs, p.dropMs) ||
        !parseOptU32(wd, p.hasWatchdogMs, p.watchdogMs)) {
      return sendErr(400, "invalid_param", "invalid timing param");
    }
    const JField* mf = obj.find("mode");
    if (isMode || (mf && mf->type != JType::Null)) {
      if (!mf || mf->type != JType::String || !parseModeStr(mf->str, p.mode)) {
        return sendErr(400, "invalid_param", "mode must be 'servo' or 'digital'");
      }
      p.hasMode = true;
    }
    ctrl_.applyConfig(p, now);
    char extra[32];
    snprintf(extra, sizeof(extra), ",\"watchdog_ms\":%lu", static_cast<unsigned long>(ctrl_.watchdogMs()));
    sendOk(isMode ? "mode" : "config", textMode ? nullptr : extra);
    emitState(now, true);
    return 200;
  }

  // wifi
  if (!wifiFn_) return sendErr(503, "wifi_unavailable", "wifi manager not attached");
  WifiCommand wcmd;
  const JField* af = obj.find("action");
  if (af && af->type != JType::Null) {
    if (af->type != JType::String) return sendErr(400, "invalid_param", "invalid action");
    if (eqCI(af->str, "reset")) wcmd.action = WifiAction::Reset;
    else if (!eqCI(af->str, "set")) return sendErr(400, "invalid_param", "invalid action");
  }
  if (wcmd.action == WifiAction::Set) {
    auto readStr = [&](const char* k, char* dst, size_t cap, bool req, bool nonEmpty, bool* present) -> bool {
      const JField* f = obj.find(k);
      if (!f || f->type == JType::Null) return !req;
      if (f->type != JType::String || (nonEmpty && !f->str[0]) || strlen(f->str) >= cap) return false;
      copyStr(dst, cap, f->str);
      if (present) *present = true;
      return true;
    };
    if (!readStr("ssid", wcmd.ssid, sizeof(wcmd.ssid), true, true, nullptr) ||
        !readStr("password", wcmd.password, sizeof(wcmd.password), false, false, &wcmd.hasPassword) ||
        !readStr("hostname", wcmd.hostname, sizeof(wcmd.hostname), false, true, &wcmd.hasHostname)) {
      return sendErr(400, "invalid_param", "invalid wifi credentials");
    }
  }
  char errDetail[96] = "";
  if (!wifiFn_(wcmd, errDetail, sizeof(errDetail), wifiCtx_)) {
    return sendErr(400, "wifi_failed", errDetail[0] ? errDetail : "wifi command rejected");
  }
  return sendOk("wifi", wcmd.action == WifiAction::Reset ? ",\"action\":\"reset\"" : ",\"action\":\"set\"");
}

int Protocol::handleJsonObject(const char* json, const char* forcedCmd, uint32_t now,
                               WriteLineFn replyFn, void* replyCtx, AccessRole role) {
  FlatJson obj;
  if (!parseFlatJson(json, obj)) { emitErrorTo(replyFn, replyCtx, "invalid_json", "malformed JSON object"); return 400; }
  const char* cmd = forcedCmd;
  if (!cmd || !cmd[0]) {
    const JField* cf = obj.find("cmd");
    if (!cf || cf->type != JType::String || !cf->str[0]) {
      emitErrorTo(replyFn, replyCtx, "missing_cmd", "field 'cmd' is required");
      return 400;
    }
    cmd = cf->str;
  }
  return executeObj(&obj, cmd, now, replyFn, replyCtx, role, false);
}

void Protocol::handleTextLine(const char* line, uint32_t now, WriteLineFn replyFn,
                              void* replyCtx, AccessRole role) {
  char copy[SERIAL_LINE_BUF_LEN]; copyStr(copy, sizeof(copy), line);
  char* tok[4] = {}; size_t ntok = 0;
  for (char* p = copy; *p && ntok < 4;) {
    while (*p == ' ' || *p == '\t') ++p;
    if (!*p) break;
    tok[ntok++] = p;
    while (*p && *p != ' ' && *p != '\t') ++p;
    if (*p) *p++ = '\0';
  }
  if (!ntok) return;

  const char *cmd = tok[0], *a1 = ntok > 1 ? tok[1] : nullptr, *a2 = ntok > 2 ? tok[2] : nullptr;
  if (eqCI(cmd, "HELP")) {
    sendReply(replyFn, replyCtx,
              "JSON: {\"cmd\":\"pick|drop|stop|test|status|ping|config|wifi\",...} | "
              "TEXT: PICK[1|2] [ms] | DROP[1|2] [ms] | STOP | TEST P1|P2|V1|V2 [ms] | "
              "SET pick_ms|drop_ms|watchdog N | MODE servo|digital | WIFI <ssid> [pass] | WIFI RESET | STATUS | PING");
    return;
  }

  FlatJson obj;
  auto addU32 = [&](const char* k, const char* s) {
    uint32_t v = 0;
    if (!parseStrictU32(s, v)) { emitErrorTo(replyFn, replyCtx, "invalid_param", "invalid integer"); return false; }
    obj.addInt(k, v); return true;
  };

  if (strncasecmp(cmd, "PICK", 4) == 0 || strncasecmp(cmd, "DROP", 4) == 0) {
    if (cmd[4] && !obj.addStr("ch", cmd + 4)) { emitErrorTo(replyFn, replyCtx, "invalid_channel"); return; }
    if (a1 && role == AccessRole::Full && !addU32("ms", a1)) return;
    cmd = (cmd[0] == 'P' || cmd[0] == 'p') ? "pick" : "drop";
  } else if (eqCI(cmd, "TEST")) {
    if (a1) obj.addStr("target", a1);
    if (a2 && role == AccessRole::Full && !addU32("ms", a2)) return;
  } else if (eqCI(cmd, "MODE")) {
    if (a1) obj.addStr("mode", a1);
  } else if (eqCI(cmd, "SET")) {
    if (role == AccessRole::Full) {
      if (!a1 || !a2) { emitErrorTo(replyFn, replyCtx, "invalid_param", "SET needs key value"); return; }
      const char* k = eqCI(a1, "pick_ms") ? "pick_ms" : eqCI(a1, "drop_ms") ? "drop_ms"
                    : (eqCI(a1, "watchdog") || eqCI(a1, "watchdog_ms")) ? "watchdog_ms" : nullptr;
      if (!k) { emitErrorTo(replyFn, replyCtx, "unknown_key", a1); return; }
      if (!addU32(k, a2)) return;
    }
    cmd = "config";
  } else if (eqCI(cmd, "WIFI")) {
    if (a1 && eqCI(a1, "RESET") && !a2) obj.addStr("action", "reset");
    else if (a1 && (!obj.addStr("ssid", a1) || (a2 && !obj.addStr("password", a2)))) {
      emitErrorTo(replyFn, replyCtx, "invalid_param", "ssid/password too long"); return;
    }
  }
  executeObj(&obj, cmd, now, replyFn, replyCtx, role, true);
}

}  // namespace sucker
