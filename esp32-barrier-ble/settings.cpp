#include "settings.h"
#include "config.h"
#include "debug_log.h"

#include <Preferences.h>

static const uint32_t CFG_MAGIC = 0xBA221E01;
static const uint16_t CFG_VERSION = 2;  // не менять без миграции: иначе удалённая плата потеряет сеть
static const char* NS = "barrier";

Settings g_cfg;
static Preferences prefs;
static bool s_pending = false;
static uint32_t s_pendingSince = 0;

static void cpy(char* dst, size_t n, const char* src) {
  strncpy(dst, src ? src : "", n - 1);
  dst[n - 1] = 0;
}

void settingsDefaults(Settings& s) {
  memset(&s, 0, sizeof(s));
  s.magic = CFG_MAGIC;
  s.version = CFG_VERSION;
  cpy(s.barrierPassword, sizeof(s.barrierPassword), BARRIER_PASSWORD);
  cpy(s.barrierName, sizeof(s.barrierName), BARRIER_NAME);
  s.pollMs = STATUS_POLL_MS;
  s.ethDhcp = strlen(NET_STATIC_IP) == 0;
  cpy(s.ethIp, 16, NET_STATIC_IP);
  cpy(s.ethMask, 16, NET_NETMASK);
  cpy(s.ethGw, 16, NET_GATEWAY);
  cpy(s.ethDns, 16, NET_DNS);
  s.apMode = AP_FALLBACK;
  cpy(s.apPass, sizeof(s.apPass), AP_PASSWORD);
  s.heal = HEAL_JUMPER;
  cpy(s.webUser, sizeof(s.webUser), WEB_USER);
  cpy(s.webPass, sizeof(s.webPass), WEB_PASS);
  cpy(s.webhook, sizeof(s.webhook), WEBHOOK_URL);
  cpy(s.tz, sizeof(s.tz), TZ_POSIX);
  cpy(s.ntp, sizeof(s.ntp), NTP_SERVER);
  s.rawLog = 0;
  s.rtcSync = 0;  // по умолчанию часы шлагбаума не трогаем, только кнопкой
}

void settingsLoad() {
  settingsDefaults(g_cfg);
  prefs.begin(NS, false);
  Settings tmp;
  size_t n = prefs.getBytes("cfg", &tmp, sizeof(tmp));
  if (n == sizeof(tmp) && tmp.magic == CFG_MAGIC && tmp.version == CFG_VERSION) {
    g_cfg = tmp;
    dlog("[cfg] loaded from nvs");
  } else {
    dlog("[cfg] defaults (nvs empty or version mismatch)");
  }
  s_pending = prefs.getBool("net_pending", false);
  if (s_pending) {
    s_pendingSince = millis();
    dlog("[cfg] network change pending: confirm by opening web UI within %lu s, else rollback",
         (unsigned long)(NET_COMMIT_TIMEOUT_MS / 1000));
  }
  dlogSetRaw(g_cfg.rawLog);
}

bool settingsSave() {
  g_cfg.magic = CFG_MAGIC;
  g_cfg.version = CFG_VERSION;
  size_t n = prefs.putBytes("cfg", &g_cfg, sizeof(g_cfg));
  dlog("[cfg] saved (%u bytes)", (unsigned)n);
  return n == sizeof(g_cfg);
}

void settingsReset() {
  settingsDefaults(g_cfg);
  prefs.remove("cfg_prev");
  prefs.putBool("net_pending", false);
  settingsSave();
  dlog("[cfg] factory reset");
}

bool settingsSaveWithBackup() {
  // Если предыдущее изменение ещё не подтверждено, резерв не трогаем: откат идёт к последним рабочим.
  if (!s_pending) {
    Settings prev;
    size_t n = prefs.getBytes("cfg", &prev, sizeof(prev));
    if (n != sizeof(prev)) settingsDefaults(prev);
    prefs.putBytes("cfg_prev", &prev, sizeof(prev));
  }
  prefs.putBool("net_pending", true);
  s_pending = true;
  s_pendingSince = millis();
  return settingsSave();
}

bool settingsNetPending() { return s_pending; }

void settingsNetCommit() {
  if (!s_pending) return;
  s_pending = false;
  prefs.putBool("net_pending", false);
  prefs.remove("cfg_prev");
  dlog("[cfg] network change confirmed");
}

void settingsNetRevertAndReboot() {
  Settings prev;
  size_t n = prefs.getBytes("cfg_prev", &prev, sizeof(prev));
  prefs.putBool("net_pending", false);
  prefs.remove("cfg_prev");
  if (n == sizeof(prev) && prev.magic == CFG_MAGIC) {
    prefs.putBytes("cfg", &prev, sizeof(prev));
    dlog("[cfg] network change NOT confirmed, rolled back, rebooting");
  } else {
    dlog("[cfg] no backup to roll back to, keeping current, rebooting");
  }
  delay(200);
  ESP.restart();
}

uint32_t settingsNetPendingLeftMs() {
  if (!s_pending) return 0;
  uint32_t el = millis() - s_pendingSince;
  return el >= NET_COMMIT_TIMEOUT_MS ? 0 : NET_COMMIT_TIMEOUT_MS - el;
}

void settingsNetTouch() {
  if (s_pending) settingsNetCommit();
}

void settingsLoop() {
  if (s_pending && millis() - s_pendingSince > NET_COMMIT_TIMEOUT_MS) settingsNetRevertAndReboot();
}

// ---------- key/value ----------

static const char* const KEYS[] = {"password", "name",   "poll",    "ethdhcp", "ethip", "ethmask", "ethgw",
                                   "ethdns",   "apmode", "appass",  "heal",    "webuser", "webpass", "webhook",
                                   "tz",       "ntp",    "raw",     "rtcsync"};

const char* const* settingsKeys(size_t& count) {
  count = sizeof(KEYS) / sizeof(KEYS[0]);
  return KEYS;
}

static bool validIpOrEmpty(const String& v) {
  if (v.length() == 0) return true;
  IPAddress ip;
  return ip.fromString(v);
}

static bool setBool(uint8_t& dst, const String& v) {
  String s = v;
  s.toLowerCase();
  if (s == "1" || s == "true" || s == "on" || s == "yes") dst = 1;
  else if (s == "0" || s == "false" || s == "off" || s == "no") dst = 0;
  else return false;
  return true;
}

bool settingsSet(const char* key, const String& value, String& err) {
  String k = key;
  k.toLowerCase();
  Settings& s = g_cfg;
  if (k == "password") {
    if (value.length() > 16) { err = "password: max 16"; return false; }
    cpy(s.barrierPassword, sizeof(s.barrierPassword), value.c_str());
  } else if (k == "name") {
    cpy(s.barrierName, sizeof(s.barrierName), value.c_str());
  } else if (k == "poll") {
    long p = value.toInt();
    if (p < 200 || p > 5000) { err = "poll: 200..5000"; return false; }
    s.pollMs = (uint16_t)p;
  } else if (k == "ethdhcp") {
    if (!setBool(s.ethDhcp, value)) { err = "ethdhcp: 0|1"; return false; }
  } else if (k == "ethip" || k == "ethmask" || k == "ethgw" || k == "ethdns") {
    if (!validIpOrEmpty(value)) { err = k + ": bad ip"; return false; }
    char* dst = k == "ethip" ? s.ethIp : k == "ethmask" ? s.ethMask : k == "ethgw" ? s.ethGw : s.ethDns;
    cpy(dst, 16, value.c_str());
  } else if (k == "apmode") {
    String v = value; v.toLowerCase();
    if (v == "fallback" || v == "0") s.apMode = AP_FALLBACK;
    else if (v == "always" || v == "1") s.apMode = AP_ALWAYS;
    else if (v == "never" || v == "2") s.apMode = AP_NEVER;
    else { err = "apmode: fallback|always|never"; return false; }
  } else if (k == "appass") {
    if (value.length() && value.length() < 8) { err = "appass: min 8 chars"; return false; }
    cpy(s.apPass, sizeof(s.apPass), value.c_str());
  } else if (k == "heal") {
    String v = value; v.toLowerCase();
    if (v == "off" || v == "0") s.heal = HEAL_OFF;
    else if (v == "jumper" || v == "1") s.heal = HEAL_JUMPER;
    else if (v == "always" || v == "2") s.heal = HEAL_ALWAYS;
    else { err = "heal: off|jumper|always"; return false; }
  } else if (k == "webuser") {
    cpy(s.webUser, sizeof(s.webUser), value.c_str());
  } else if (k == "webpass") {
    cpy(s.webPass, sizeof(s.webPass), value.c_str());
  } else if (k == "webhook") {
    cpy(s.webhook, sizeof(s.webhook), value.c_str());
  } else if (k == "tz") {
    cpy(s.tz, sizeof(s.tz), value.c_str());
  } else if (k == "ntp") {
    cpy(s.ntp, sizeof(s.ntp), value.c_str());
  } else if (k == "rtcsync") {
    uint8_t b = 0;
    if (!setBool(b, value)) { err = "rtcsync: 0|1"; return false; }
    s.rtcSync = b ? RTC_SYNC_ON : 0;
  } else if (k == "raw") {
    if (!setBool(s.rawLog, value)) { err = "raw: 0|1"; return false; }
    dlogSetRaw(s.rawLog);
  } else {
    err = "unknown key: " + k;
    return false;
  }
  return true;
}

static void jstr(String& out, const char* k, const char* v, bool comma = true) {
  out += '"';
  out += k;
  out += "\":\"";
  for (const char* p = v; *p; p++) {
    if (*p == '"' || *p == '\\') out += '\\';
    out += *p;
  }
  out += '"';
  if (comma) out += ',';
}
static void jnum(String& out, const char* k, unsigned long v, bool comma = true) {
  out += '"';
  out += k;
  out += "\":";
  out += v;
  if (comma) out += ',';
}

void settingsToJson(String& out, bool includeSecrets) {
  const Settings& s = g_cfg;
  out += '{';
  jstr(out, "password", includeSecrets ? s.barrierPassword : "");
  jnum(out, "password_set", strlen(s.barrierPassword) > 0);
  jstr(out, "name", s.barrierName);
  jnum(out, "poll", s.pollMs);
  jnum(out, "ethdhcp", s.ethDhcp);
  jstr(out, "ethip", s.ethIp);
  jstr(out, "ethmask", s.ethMask);
  jstr(out, "ethgw", s.ethGw);
  jstr(out, "ethdns", s.ethDns);
  jstr(out, "apmode", s.apMode == AP_FALLBACK ? "fallback" : s.apMode == AP_ALWAYS ? "always" : "never");
  jnum(out, "appass_set", strlen(s.apPass) > 0);
  jstr(out, "heal", s.heal == HEAL_OFF ? "off" : s.heal == HEAL_JUMPER ? "jumper" : "always");
  jstr(out, "webuser", s.webUser);
  jnum(out, "webpass_set", strlen(s.webPass) > 0);
  jstr(out, "webhook", s.webhook);
  jstr(out, "tz", s.tz);
  jstr(out, "ntp", s.ntp);
  jnum(out, "raw", s.rawLog);
  jnum(out, "rtcsync", s.rtcSync == RTC_SYNC_ON);
  jnum(out, "net_pending", settingsNetPending());
  jnum(out, "net_pending_left_s", settingsNetPendingLeftMs() / 1000, false);
  out += '}';
}
