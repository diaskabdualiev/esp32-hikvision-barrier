#include "config.h"
#include "settings.h"
#include "web_server.h"
#include "web_ui.h"
#include "net.h"
#include "ota.h"
#include "debug_log.h"

#include <WebServer.h>
#include <esp_system.h>

static WebServer server(WEB_PORT);
static BarrierClient* s_barrier = nullptr;
static EventLog* s_events = nullptr;
static uint32_t s_rebootAt = 0;

static String jsonEscape(const String& s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if ((uint8_t)c < 0x20) {
          char b[8];
          snprintf(b, sizeof(b), "\\u%04x", (unsigned)(uint8_t)c);
          o += b;
        } else {
          o += c;
        }
    }
  }
  return o;
}

// ---------- вход: сессия в cookie для браузера, Basic Auth для curl/автоматизации ----------
struct Session {
  char token[33];
  uint32_t lastSeen;
  bool used;
};
static Session s_sessions[4];
static const uint32_t SESSION_IDLE_MS = 8UL * 3600UL * 1000UL;
static uint8_t s_loginFails = 0;
static uint32_t s_loginFailAt = 0;

static bool cookieToken(String& out) {
  if (!server.hasHeader("Cookie")) return false;
  String c = server.header("Cookie");
  int i = c.indexOf("sid=");
  if (i < 0) return false;
  int e = c.indexOf(';', i);
  out = c.substring(i + 4, e < 0 ? c.length() : e);
  out.trim();
  return out.length() == 32;
}

static Session* findSession(const String& tok) {
  uint32_t now = millis();
  for (auto& x : s_sessions) {
    if (!x.used) continue;
    if (now - x.lastSeen > SESSION_IDLE_MS) {
      x.used = false;
      continue;
    }
    if (tok == x.token) {
      x.lastSeen = now;
      return &x;
    }
  }
  return nullptr;
}

static String newSession() {
  Session* slot = nullptr;
  for (auto& x : s_sessions)
    if (!x.used) {
      slot = &x;
      break;
    }
  if (!slot) {  // все заняты: вытесняем самую старую
    slot = &s_sessions[0];
    for (auto& x : s_sessions)
      if ((int32_t)(x.lastSeen - slot->lastSeen) < 0) slot = &x;
  }
  static const char* hex = "0123456789abcdef";
  for (int i = 0; i < 32; i += 8) {
    uint32_t r = esp_random();
    for (int k = 0; k < 8; k++) slot->token[i + k] = hex[(r >> (k * 4)) & 0xF];
  }
  slot->token[32] = 0;
  slot->lastSeen = millis();
  slot->used = true;
  return String(slot->token);
}

static bool checkAuth() {
  if (strlen(g_cfg.webUser) == 0) return true;
  String tok;
  if (cookieToken(tok) && findSession(tok)) return true;
  return server.authenticate(g_cfg.webUser, g_cfg.webPass);
}

static void noStore() { server.sendHeader("Cache-Control", "no-store"); }

static void redirect(const char* to) {
  server.sendHeader("Location", to);
  noStore();
  server.send(302, "text/plain", "");
}

// Успешный запрос по основной сети подтверждает отложенные сетевые настройки и новую прошивку.
static bool authOk() {
  netNoteHttpAccess();
  if (!netViaAp(server.client().localIP())) {
    settingsNetTouch();
    otaMarkStable();
  }
  return true;
}

// Страницы: без входа отправляем на форму. API: 401 без вызова окна браузера (curl шлёт пароль сам).
static bool auth() {
  if (checkAuth()) return authOk();
  noStore();
  server.send(401, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"auth\"}");
  return false;
}

static bool authPage() {
  if (checkAuth()) return authOk();
  redirect("/login");
  return false;
}

static void handleLoginGet() {
  if (strlen(g_cfg.webUser) == 0 || checkAuth()) {
    redirect("/");
    return;
  }
  noStore();
  server.sendHeader("Content-Encoding", "gzip");
  server.send_P(200, "text/html; charset=utf-8", (const char*)LOGIN_HTML_GZ, LOGIN_HTML_GZ_LEN);
}

static void handleLoginPost() {
  if (strlen(g_cfg.webUser) == 0) {
    redirect("/");
    return;
  }
  if (s_loginFails >= 5 && millis() - s_loginFailAt < 30000) {
    redirect("/login?e=2");
    return;
  }
  if (s_loginFails >= 5) s_loginFails = 0;
  String u = server.arg("user"), p = server.arg("pass");
  if (u == g_cfg.webUser && p == g_cfg.webPass) {
    s_loginFails = 0;
    String tok = newSession();
    server.sendHeader("Set-Cookie", "sid=" + tok + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=28800");
    dlog("[web] login ok from %s", server.client().remoteIP().toString().c_str());
    redirect("/");
    return;
  }
  s_loginFails++;
  s_loginFailAt = millis();
  dlog("[web] login failed (%u) from %s", (unsigned)s_loginFails, server.client().remoteIP().toString().c_str());
  delay(400);
  redirect("/login?e=1");
}

static void handleLogout() {
  String tok;
  if (cookieToken(tok)) {
    Session* x = findSession(tok);
    if (x) x->used = false;
  }
  server.sendHeader("Set-Cookie", "sid=; Path=/; HttpOnly; Max-Age=0");
  redirect("/login");
}

static void sendJson(int code, const String& body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json; charset=utf-8", body);
}

static void sendError(int code, const String& err) {
  String j = "{\"ok\":false,\"error\":\"" + jsonEscape(err) + "\"}";
  sendJson(code, j);
}

static void scheduleReboot(uint32_t inMs) { s_rebootAt = millis() + inMs; }

static const char* b2s(bool v) { return v ? "true" : "false"; }

static void handleRoot() {
  if (!authPage()) return;
  server.sendHeader("Cache-Control", "no-cache");
  server.sendHeader("Content-Encoding", "gzip");
  server.send_P(200, "text/html; charset=utf-8", (const char*)INDEX_HTML_GZ, INDEX_HTML_GZ_LEN);
}

static void handleStatus() {
  if (!auth()) return;
  BarrierStatus st = s_barrier->lastStatus();
  String j;
  j.reserve(2048);
  j += "{\"ble\":{\"state\":\"";
  j += s_barrier->stateName();
  j += "\",\"ready\":";
  j += b2s(s_barrier->isReady());
  j += ",\"connected\":";
  j += b2s(s_barrier->isConnected());
  j += ",\"device\":\"";
  j += jsonEscape(s_barrier->deviceName());
  j += "\",\"addr\":\"";
  j += jsonEscape(s_barrier->deviceAddr());
  j += "\",\"release_ms\":";
  j += (unsigned long)s_barrier->releaseRemainingMs();
  BarrierClient::AuthInfo ai = s_barrier->authInfo();
  j += ",\"auth_error\":\"";
  j += jsonEscape(s_barrier->authError());
  j += "\",\"locked\":";
  j += b2s(ai.locked);
  j += ",\"attempts_left\":";
  j += (unsigned)(ai.valid ? ai.attemptsLeft : 0);
  j += ",\"auth_known\":";
  j += b2s(ai.valid);
  j += ",\"rtc_known\":";
  j += b2s(s_barrier->rtcKnown());
  j += ",\"rtc_offset_s\":";
  j += (long)s_barrier->rtcOffsetSec();
  j += ",\"rtc_legacy_offset_s\":";
  j += (long)s_barrier->rtcLegacyOffset();
  j += ",\"rtc_legacy_until\":";
  j += (unsigned long)s_barrier->rtcLegacyUntil();
  j += ",\"rtc\":\"";
  if (s_barrier->rtcKnown()) {
    time_t bt = s_barrier->rtcAtConnect();
    struct tm lt;
    localtime_r(&bt, &lt);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &lt);
    j += buf;
  }
  j += "\"";
  j += "},\"status\":{\"valid\":";
  j += b2s(st.valid);
  j += ",\"position\":\"";
  j += positionName(st.position);
  j += "\",\"position_code\":";
  j += (unsigned)st.position;
  j += ",\"error\":";
  j += (unsigned)st.errorCode;
  j += ",\"error_name\":\"";
  j += errorName(st.errorCode);
  j += "\",\"protect\":";
  j += b2s(st.protect);
  j += ",\"induction\":";
  j += b2s(st.induction);
  j += ",\"open_in\":";
  j += b2s(st.openInput);
  j += ",\"close_in\":";
  j += b2s(st.closeInput);
  j += ",\"stop_in\":";
  j += b2s(st.stopInput);
  j += ",\"remotes\":";
  j += (unsigned)st.remoteCount;
  j += ",\"cars\":";
  j += (unsigned long)st.carCount;
  j += ",\"opens\":";
  j += (unsigned long)st.openCount;
  j += ",\"camera_latched\":";
  j += b2s(s_barrier->cameraLatched());
  j += "},\"net\":";
  netStatusJson(j);
  j += ",\"cfg\":{\"net_pending\":";
  j += b2s(settingsNetPending());
  j += ",\"net_pending_left_s\":";
  j += (unsigned long)(settingsNetPendingLeftMs() / 1000);
  j += ",\"raw\":";
  j += b2s(dlogRawEnabled());
  j += ",\"ota_pending\":";
  j += b2s(otaPending());
  j += "},\"sys\":{\"uptime_s\":";
  j += (unsigned long)(millis() / 1000);
  j += ",\"heap\":";
  j += (unsigned long)ESP.getFreeHeap();
  j += ",\"heap_min\":";
  j += (unsigned long)ESP.getMinFreeHeap();
  j += ",\"time\":\"";
  j += netTimeIso();
  j += "\",\"time_valid\":";
  j += b2s(netTimeValid());
  j += ",\"log_last\":";
  j += (unsigned long)dlogLastId();
  j += "},\"events\":";
  s_events->toJson(j);
  j += "}";
  sendJson(200, j);
}

static void handleCmd() {
  if (!auth()) return;
  String c = server.arg("c");
  BarrierCmd cmd;
  if (c == "open") cmd = BarrierCmd::Open;
  else if (c == "close") cmd = BarrierCmd::Close;
  else if (c == "stop") cmd = BarrierCmd::Stop;
  else if (c == "lock") cmd = BarrierCmd::Lock;
  else if (c == "unlock") cmd = BarrierCmd::Unlock;
  else {
    sendError(400, "bad_cmd");
    return;
  }
  if (!s_barrier->isReady()) {
    sendError(409, "ble_not_ready");
    return;
  }
  bool ok = s_barrier->command(cmd);
  dlog("[web] cmd %s from %s -> %s", c.c_str(), server.client().remoteIP().toString().c_str(), ok ? "ok" : "fail");
  if (ok) sendJson(200, "{\"ok\":true}");
  else sendError(502, "barrier_nack");
}

// Дата YYYY-MM-DD -> [год-2000, месяц, день, ч, м, с], как в приложении.
static bool parseDate(const String& d, uint8_t* out, bool endOfDay) {
  if (d.length() != 10 || d[4] != '-' || d[7] != '-') return false;
  int y = d.substring(0, 4).toInt(), m = d.substring(5, 7).toInt(), day = d.substring(8, 10).toInt();
  if (y < 2000 || y > 2099 || m < 1 || m > 12 || day < 1 || day > 31) return false;
  out[0] = (uint8_t)(y - 2000);
  out[1] = (uint8_t)m;
  out[2] = (uint8_t)day;
  out[3] = endOfDay ? 23 : 0;
  out[4] = endOfDay ? 59 : 0;
  out[5] = endOfDay ? 59 : 0;
  return true;
}

static void handleLogs() {
  if (!auth()) return;
  if (!s_barrier->isReady()) {
    sendError(409, "ble_not_ready");
    return;
  }
  String mode = server.arg("mode");
  if (mode.length() == 0) mode = "count";
  String text;
  bool ok = false, truncated = false;

  if (mode == "all") {
    ok = s_barrier->fetchLogs(text, 2, 0, nullptr, nullptr, &truncated);
  } else if (mode == "range") {
    uint8_t from[6], to[6];
    if (!parseDate(server.arg("from"), from, false) || !parseDate(server.arg("to"), to, true)) {
      sendError(400, "from/to: YYYY-MM-DD");
      return;
    }
    ok = s_barrier->fetchLogs(text, 0, 0, from, to, &truncated);
  } else {
    long n = server.arg("n").toInt();
    if (n < 1) n = 20;
    if (n > 20000) n = 20000;
    ok = s_barrier->fetchLogs(text, 1, (uint32_t)n, nullptr, nullptr, &truncated);
  }

  String j = "{\"ok\":";
  j += b2s(ok);
  j += ",\"truncated\":";
  j += b2s(truncated);
  j += ",\"bytes\":";
  j += (unsigned long)text.length();
  j += ",\"text\":\"";
  j += jsonEscape(text);
  j += "\"}";
  sendJson(ok ? 200 : 502, j);
}

static void handleRelease() {
  if (!auth()) return;
  long minutes = server.arg("min").toInt();
  if (minutes < 1) minutes = 5;
  if (minutes > 60) minutes = 60;
  s_barrier->release((uint32_t)minutes * 60000UL);
  String j = "{\"ok\":true,\"release_ms\":";
  j += (unsigned long)s_barrier->releaseRemainingMs();
  j += "}";
  sendJson(200, j);
}

static void handleSyncRtc() {
  if (!auth()) return;
  if (!s_barrier->isReady()) {
    sendError(409, "ble_not_ready");
    return;
  }
  if (!netTimeValid()) {
    sendError(409, "esp_clock_not_set");
    return;
  }
  bool ok = s_barrier->syncRtcNow();
  sendJson(ok ? 200 : 502, ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"barrier_rejected\"}");
}

// Ручная установка старого смещения: offset = часы шлагбаума минус реальное время (с), until = метка
// часов шлагбаума (unix, локальное время как календарь), до которой записи считать «старыми».
static void handleRtcLegacy() {
  if (!auth()) return;
  long off = server.arg("offset").toInt();
  unsigned long until = strtoul(server.arg("until").c_str(), nullptr, 10);
  if (off == 0 && until == 0) {
    sendError(400, "offset/until required");
    return;
  }
  s_barrier->setRtcLegacy(off, (time_t)until);
  sendJson(200, "{\"ok\":true}");
}

static void handleRetryAuth() {
  if (!auth()) return;
  s_barrier->retryAuthNow();
  sendJson(200, "{\"ok\":true}");
}

static void handleTime() {
  if (!auth()) return;
  uint32_t epoch = (uint32_t)strtoul(server.arg("epoch").c_str(), nullptr, 10);
  if (epoch < 1700000000UL) {
    sendError(400, "bad_epoch");
    return;
  }
  netSetTime(epoch);
  String j = "{\"ok\":true,\"time\":\"";
  j += netTimeIso();
  j += "\"}";
  sendJson(200, j);
}

// ---------- настройки ----------

static bool isSecretKey(const String& k) { return k == "password" || k == "appass" || k == "webpass"; }

static bool netFieldsChanged(const Settings& a, const Settings& b) {
  return a.ethDhcp != b.ethDhcp || strcmp(a.ethIp, b.ethIp) || strcmp(a.ethMask, b.ethMask) ||
         strcmp(a.ethGw, b.ethGw) || strcmp(a.ethDns, b.ethDns) || a.apMode != b.apMode || strcmp(a.apPass, b.apPass);
}

static void handleSettingsGet() {
  if (!auth()) return;
  String j;
  settingsToJson(j, false);
  sendJson(200, j);
}

static void handleSettingsPost() {
  if (!auth()) return;
  Settings before = g_cfg;
  String errs, err;
  for (int i = 0; i < server.args(); i++) {
    String k = server.argName(i);
    String v = server.arg(i);
    if (k == "plain") continue;
    if (isSecretKey(k) && v.length() == 0) continue;  // пустое = не менять
    v.trim();
    if (!settingsSet(k.c_str(), v, err)) errs += err + "; ";
  }
  if (errs.length()) {
    g_cfg = before;
    dlogSetRaw(g_cfg.rawLog);
    sendError(400, errs);
    return;
  }
  bool netChanged = netFieldsChanged(before, g_cfg);
  if (netChanged) {
    settingsSaveWithBackup();
    dlog("[cfg] network settings changed via web, rebooting; confirm within %lu s",
         (unsigned long)(NET_COMMIT_TIMEOUT_MS / 1000));
    String j = "{\"ok\":true,\"reboot\":true,\"pending\":true,\"timeout_s\":";
    j += (unsigned long)(NET_COMMIT_TIMEOUT_MS / 1000);
    j += "}";
    sendJson(200, j);
    scheduleReboot(800);
    return;
  }
  settingsSave();
  s_barrier->setPassword(g_cfg.barrierPassword);
  if (strcmp(before.tz, g_cfg.tz) || strcmp(before.ntp, g_cfg.ntp)) netApplyTime();
  sendJson(200, "{\"ok\":true}");
}

static void handleNetCommit() {
  if (!auth()) return;
  settingsNetCommit();
  sendJson(200, "{\"ok\":true}");
}

static void handleNetRevert() {
  if (!auth()) return;
  if (!settingsNetPending()) {
    sendError(409, "nothing_pending");
    return;
  }
  sendJson(200, "{\"ok\":true,\"reboot\":true}");
  delay(300);
  settingsNetRevertAndReboot();
}

static void handleReboot() {
  if (!auth()) return;
  dlog("[web] reboot requested");
  sendJson(200, "{\"ok\":true,\"reboot\":true}");
  scheduleReboot(500);
}

static void handleFactoryReset() {
  if (!auth()) return;
  if (server.arg("confirm") != "yes") {
    sendError(400, "confirm=yes required");
    return;
  }
  settingsReset();
  sendJson(200, "{\"ok\":true,\"reboot\":true}");
  scheduleReboot(500);
}

// ---------- отладка ----------

static void handleDebug() {
  if (!auth()) return;
  uint32_t since = (uint32_t)strtoul(server.arg("since").c_str(), nullptr, 10);
  long mx = server.arg("max").toInt();
  if (mx < 1 || mx > 200) mx = 80;
  String j;
  j.reserve(4096);
  j += "{\"last\":";
  j += (unsigned long)dlogLastId();
  j += ",\"raw\":";
  j += b2s(dlogRawEnabled());
  j += ",\"lines\":";
  dlogToJson(j, since, (size_t)mx);
  j += "}";
  sendJson(200, j);
}

static void handleDebugRaw() {
  if (!auth()) return;
  String on = server.arg("on");
  bool v = on == "1" || on == "true";
  g_cfg.rawLog = v;
  dlogSetRaw(v);
  settingsSave();
  dlog("[web] raw frame logging %s", v ? "ON" : "OFF");
  String j = "{\"ok\":true,\"raw\":";
  j += b2s(v);
  j += "}";
  sendJson(200, j);
}

static void handleRaw() {
  if (!auth()) return;
  String opS = server.arg("op");
  String dataS = server.arg("data");
  long timeout = server.arg("timeout").toInt();
  if (timeout < 200 || timeout > 20000) timeout = 3000;
  uint8_t op[1];
  if (hexToBytes(opS, op, 1) != 1) {
    sendError(400, "op: 2 hex digits");
    return;
  }
  uint8_t data[128];
  dataS.replace(" ", "");
  if (dataS.length() % 2) {
    sendError(400, "data: even hex length");
    return;
  }
  size_t n = hexToBytes(dataS, data, sizeof(data));
  if (n * 2 != dataS.length()) {
    sendError(400, "data: bad hex or too long (max 128 bytes)");
    return;
  }
  if (!s_barrier->isConnected()) {
    sendError(409, "ble_not_connected");
    return;
  }
  dlog("[raw] request op=0x%02X data=%s", op[0], dataS.c_str());
  BarrierFrame f;
  bool ok = s_barrier->rawRequest(op[0], data, n, f, (uint32_t)timeout);
  String hex = ok ? bytesToHex(f.data.data(), f.data.size()) : String("");
  dlog("[raw] reply %s %s", ok ? "ok" : "TIMEOUT", hex.c_str());
  String j = "{\"ok\":";
  j += b2s(ok);
  j += ",\"opcode\":\"";
  j += opS;
  j += "\",\"reply_hex\":\"";
  j += hex;
  j += "\",\"reply_len\":";
  j += (unsigned long)(ok ? f.data.size() : 0);
  j += ",\"frame_num\":";
  j += (unsigned)(ok ? f.frameNum : 0);
  j += "}";
  sendJson(ok ? 200 : 504, j);
}

static void handleOtaInfo() {
  if (!auth()) return;
  String j;
  otaInfoJson(j);
  sendJson(200, j);
}

static void handleNotFound() { sendError(404, "not_found"); }

void webBegin(BarrierClient* barrier, EventLog* events) {
  s_barrier = barrier;
  s_events = events;
  static const char* HDRS[] = {"Cookie"};
  server.collectHeaders(HDRS, 1);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/login", HTTP_GET, handleLoginGet);
  server.on("/login", HTTP_POST, handleLoginPost);
  server.on("/logout", HTTP_POST, handleLogout);
  server.on("/logout", HTTP_GET, handleLogout);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/cmd", HTTP_POST, handleCmd);
  server.on("/api/logs", HTTP_GET, handleLogs);
  server.on("/api/release", HTTP_POST, handleRelease);
  server.on("/api/time", HTTP_POST, handleTime);
  server.on("/api/retry_auth", HTTP_POST, handleRetryAuth);
  server.on("/api/sync_rtc", HTTP_POST, handleSyncRtc);
  server.on("/api/rtc_legacy", HTTP_POST, handleRtcLegacy);
  server.on("/api/settings", HTTP_GET, handleSettingsGet);
  server.on("/api/settings", HTTP_POST, handleSettingsPost);
  server.on("/api/net/commit", HTTP_POST, handleNetCommit);
  server.on("/api/net/revert", HTTP_POST, handleNetRevert);
  server.on("/api/reboot", HTTP_POST, handleReboot);
  server.on("/api/factory_reset", HTTP_POST, handleFactoryReset);
  server.on("/api/debug", HTTP_GET, handleDebug);
  server.on("/api/debug/raw", HTTP_POST, handleDebugRaw);
  server.on("/api/raw", HTTP_POST, handleRaw);
  server.on("/api/ota", HTTP_GET, handleOtaInfo);
  server.on("/favicon.ico", HTTP_GET, []() { server.send(204, "image/x-icon", ""); });
  otaRegister(server, checkAuth);
  server.onNotFound(handleNotFound);
  server.begin();
  dlog("[web] http://%s:%d/", netIp().c_str(), WEB_PORT);
}

void webLoop() {
  server.handleClient();
  if (s_rebootAt && (int32_t)(millis() - s_rebootAt) > 0) {
    s_rebootAt = 0;
    dlog("[sys] rebooting");
    delay(100);
    ESP.restart();
  }
}
