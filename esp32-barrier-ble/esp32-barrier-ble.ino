#include <Arduino.h>
#include <WiFiClient.h>

#include "config.h"
#include "settings.h"
#include "debug_log.h"
#include "protocol.h"
#include "barrier_client.h"
#include "event_log.h"
#include "net.h"
#include "web_server.h"
#include "ota.h"

#define FW_VERSION "0.6.3"

BarrierClient barrier;
EventLog events(EVENT_LOG_SIZE);
static uint32_t lastStatusPrint_ = 0;

#if USE_LIMIT_GPIO
volatile uint32_t gpioOpenMs = 0;
volatile uint32_t gpioCloseMs = 0;
void IRAM_ATTR onRiseLimit() { gpioOpenMs = millis(); }
void IRAM_ATTR onFallLimit() { gpioCloseMs = millis(); }
#endif

static String eventJson(const String& ts, const char* event, const BarrierStatus& st, const char* source) {
  String j = "{";
  j += "\"ts\":\"" + ts + "\",";
  j += "\"event\":\"" + String(event) + "\",";
  j += "\"position\":\"" + String(positionName(st.position)) + "\",";
  j += "\"source\":\"" + String(source) + "\",";
  j += "\"open_count\":" + String(st.openCount) + ",";
  j += "\"car_count\":" + String(st.carCount) + ",";
  j += "\"camera_input\":" + String(st.openInput ? "true" : "false") + ",";
  j += "\"error\":\"0x" + String(st.errorCode, HEX) + "\",";
  j += "\"error_name\":\"" + String(errorName(st.errorCode)) + "\"";
  j += "}";
  return j;
}

// Простой HTTP POST без HTTPClient: тот тянет TLS-стек (+170 KB флеша). Только http://host[:port]/path.
static void postWebhook(const String& body) {
  if (strlen(g_cfg.webhook) == 0 || !netIsUp()) return;
  String url = g_cfg.webhook;
  if (!url.startsWith("http://")) {
    dlog("[webhook] only http:// is supported");
    return;
  }
  url = url.substring(7);
  int slash = url.indexOf('/');
  String hostPort = slash >= 0 ? url.substring(0, slash) : url;
  String path = slash >= 0 ? url.substring(slash) : "/";
  int colon = hostPort.indexOf(':');
  String host = colon >= 0 ? hostPort.substring(0, colon) : hostPort;
  uint16_t port = colon >= 0 ? (uint16_t)hostPort.substring(colon + 1).toInt() : 80;

  WiFiClient client;
  client.setTimeout(3);
  if (!client.connect(host.c_str(), port, 3000)) {
    dlog("[webhook] connect %s:%u failed", host.c_str(), port);
    return;
  }
  client.printf("POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                path.c_str(), host.c_str(), (unsigned)body.length());
  client.print(body);
  uint32_t t0 = millis();
  while (client.connected() && !client.available() && millis() - t0 < 3000) delay(10);
  String status = client.readStringUntil('\n');
  client.stop();
  dlog("[webhook] %s", status.length() ? status.c_str() : "no response");
}

static void onBarrierEvent(const char* event, const BarrierStatus& st, const char* source) {
  String ts = netTimeIso();
  events.add(ts, event, st, source);
  String j = eventJson(ts, event, st, source);
  dlog("[event] %s", j.c_str());
  postWebhook(j);
}

static void printStatus(const BarrierStatus& st) {
  Serial.printf("pos=%s err=%s open_in=%d close_in=%d ind=%d remotes=%u opens=%u cars=%u\n",
                positionName(st.position), errorName(st.errorCode), st.openInput, st.closeInput,
                st.induction, st.remoteCount, (unsigned)st.openCount, (unsigned)st.carCount);
}

static void handleSerial() {
  if (!Serial.available()) return;
  String line = Serial.readStringUntil('\n');
  line.trim();
  String lower = line;
  lower.toLowerCase();
  if (lower == "help") {
    Serial.println("status | open | close | stop | lock | unlock | logs | release | net | ble");
    Serial.println("cfg | set <key> <value> | save | reboot | reset | raw on|off | commit | retry");
    size_t n;
    const char* const* keys = settingsKeys(n);
    Serial.print("keys:");
    for (size_t i = 0; i < n; i++) Serial.printf(" %s", keys[i]);
    Serial.println();
  } else if (lower == "status") {
    printStatus(barrier.lastStatus());
  } else if (lower == "open") {
    Serial.println(barrier.command(BarrierCmd::Open) ? "ok" : "fail");
  } else if (lower == "close") {
    Serial.println(barrier.command(BarrierCmd::Close) ? "ok" : "fail");
  } else if (lower == "stop") {
    Serial.println(barrier.command(BarrierCmd::Stop) ? "ok" : "fail");
  } else if (lower == "lock") {
    Serial.println(barrier.command(BarrierCmd::Lock) ? "ok" : "fail");
  } else if (lower == "unlock") {
    Serial.println(barrier.command(BarrierCmd::Unlock) ? "ok" : "fail");
  } else if (lower == "logs") {
    String logs;
    if (barrier.fetchLogs(logs, 1, 20, nullptr, nullptr, nullptr)) {
      Serial.println("----- logs -----");
      Serial.println(logs);
      Serial.println("----- end -----");
    } else {
      Serial.println("log fail");
    }
  } else if (lower == "release") {
    barrier.release(5 * 60000UL);
  } else if (lower == "net") {
    String j;
    netStatusJson(j);
    Serial.println(j);
    Serial.printf("time=%s heap=%u\n", netTimeIso().c_str(), (unsigned)ESP.getFreeHeap());
  } else if (lower == "ble") {
    BarrierClient::AuthInfo ai = barrier.authInfo();
    Serial.printf("state=%s device=%s addr=%s auth_err=%s locked=%d attempts_left=%u retry_in=%lus\n",
                  barrier.stateName(), barrier.deviceName().c_str(), barrier.deviceAddr().c_str(),
                  barrier.authError(), ai.locked, (unsigned)ai.attemptsLeft,
                  (unsigned long)(barrier.authRetryLeftMs() / 1000));
  } else if (lower == "retry") {
    barrier.retryAuthNow();
  } else if (lower == "cfg") {
    String j;
    settingsToJson(j, true);
    Serial.println(j);
  } else if (lower.startsWith("set ")) {
    int sp = line.indexOf(' ', 4);
    String key = sp > 0 ? line.substring(4, sp) : line.substring(4);
    String val = sp > 0 ? line.substring(sp + 1) : "";
    key.trim();
    val.trim();
    String err;
    if (settingsSet(key.c_str(), val, err)) Serial.println("ok (не забудьте: save, затем reboot для сети)");
    else Serial.println("error: " + err);
  } else if (lower == "save") {
    Serial.println(settingsSave() ? "saved" : "save failed");
    barrier.setPassword(g_cfg.barrierPassword);
  } else if (lower == "reboot") {
    delay(100);
    ESP.restart();
  } else if (lower == "reset") {
    settingsReset();
    Serial.println("factory defaults saved, rebooting");
    delay(200);
    ESP.restart();
  } else if (lower == "raw on" || lower == "raw off") {
    g_cfg.rawLog = lower.endsWith("on");
    dlogSetRaw(g_cfg.rawLog);
    settingsSave();
  } else if (lower == "commit") {
    settingsNetCommit();
    Serial.println("ok");
  } else if (line.length()) {
    Serial.println("? (help)");
  }
}

// Замкнуть FACTORY_RESET_PIN на GND при включении и держать 3 с — настройки из config.h.
static void checkFactoryResetPin() {
#if FACTORY_RESET_PIN >= 0
  pinMode(FACTORY_RESET_PIN, INPUT_PULLUP);
  delay(20);
  if (digitalRead(FACTORY_RESET_PIN) != LOW) return;
  dlog("[boot] reset pin low, hold 3 s for factory reset...");
  uint32_t t0 = millis();
  while (digitalRead(FACTORY_RESET_PIN) == LOW) {
    if (millis() - t0 > 3000) {
      settingsReset();
      dlog("[boot] FACTORY RESET done");
      return;
    }
    delay(50);
  }
#endif
}

void setup() {
  Serial.begin(115200);
  delay(200);
  dlogBegin();
  Serial.println();
  dlog("DS-TMG320 BLE bridge v%s (%s %s)", FW_VERSION, __DATE__, __TIME__);

  otaSetVersion(FW_VERSION, __DATE__ " " __TIME__);
  otaBootCheck();
  settingsLoad();
  checkFactoryResetPin();

#if USE_LIMIT_GPIO
  pinMode(PIN_RISING_LIMIT, INPUT_PULLUP);
  pinMode(PIN_FALLING_LIMIT, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_RISING_LIMIT), onRiseLimit, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_FALLING_LIMIT), onFallLimit, FALLING);
  dlog("[gpio] limit pins enabled (INPUT_PULLUP, contact to GND)");
#endif

  netBegin();
  webBegin(&barrier, &events);
  barrier.loadRtcLegacy();
  barrier.onEvent(onBarrierEvent);
  barrier.begin(g_cfg.barrierPassword, g_cfg.barrierName);
}

void loop() {
  barrier.loop();
  netLoop();
  webLoop();
  settingsLoop();
  otaLoop();
  handleSerial();

  if (millis() - lastStatusPrint_ > 5000 && barrier.isReady()) {
    lastStatusPrint_ = millis();
    BarrierStatus st = barrier.lastStatus();
    if (st.valid) printStatus(st);
  }

#if USE_LIMIT_GPIO
  static uint32_t seenOpen = 0, seenClose = 0;
  if (gpioOpenMs != seenOpen) {
    seenOpen = gpioOpenMs;
    dlog("{\"ts\":\"%s\",\"event\":\"open\",\"source\":\"gpio_limit\"}", netTimeIso().c_str());
  }
  if (gpioCloseMs != seenClose) {
    seenClose = gpioCloseMs;
    dlog("{\"ts\":\"%s\",\"event\":\"close\",\"source\":\"gpio_limit\"}", netTimeIso().c_str());
  }
#endif
}
