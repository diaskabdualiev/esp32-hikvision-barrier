#include "ota.h"
#include "debug_log.h"

#include <Update.h>
#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_system.h>

static const uint32_t OTA_CONFIRM_TIMEOUT_MS = 5UL * 60UL * 1000UL;

RTC_DATA_ATTR static uint32_t s_crashCount = 0;
static Preferences s_prefs;
static bool s_pending = false;
static uint32_t s_pendingSince = 0;
static WebServer* s_srv = nullptr;
static std::function<bool()> s_check;
static bool s_authOk = false;
static String s_err;
static const char* s_version = "?";
static const char* s_build = "?";

static const char UPDATE_HTML[] PROGMEM = R"HTML(<!doctype html><html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Обновление прошивки</title>
<style>body{font:15px system-ui,sans-serif;max-width:520px;margin:40px auto;padding:0 16px}progress{width:100%}</style></head>
<body><h2>Обновление прошивки ESP32</h2><p>Файл <code>.pio/build/esp32dev/firmware.bin</code>. После загрузки плата перезагрузится сама.</p>
<input type="file" id="f" accept=".bin"><p><button id="b">Загрузить</button></p><progress id="p" value="0" max="100" hidden></progress><p id="s"></p>
<script>b.onclick=()=>{const x=f.files[0];if(!x)return;const fd=new FormData();fd.append('firmware',x,x.name);const r=new XMLHttpRequest();
r.open('POST','/update');p.hidden=false;r.upload.onprogress=e=>{p.value=e.loaded/e.total*100};
r.onload=()=>{s.textContent=r.status==200?'Готово, плата перезагружается. Через 20 секунд обновите страницу.':'Ошибка: '+r.responseText};
r.onerror=()=>{s.textContent='Соединение оборвалось'};r.send(fd);s.textContent='Загрузка…'}</script></body></html>)HTML";

void otaBootCheck() {
  esp_reset_reason_t rr = esp_reset_reason();
  bool crash = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT;
  if (crash) s_crashCount++;
  else s_crashCount = 0;
  const esp_partition_t* run = esp_ota_get_running_partition();
  dlog("[boot] reset_reason=%d crashes_in_row=%lu partition=%s", (int)rr, (unsigned long)s_crashCount,
       run ? run->label : "?");
  if (s_crashCount >= 3) {
    s_crashCount = 0;
    if (Update.canRollBack()) {
      dlog("[boot] crash loop, rolling back to previous firmware");
      Update.rollBack();
      delay(200);
      ESP.restart();
    } else {
      dlog("[boot] crash loop, but no previous firmware to roll back to");
    }
  }

  // Флаг "новая прошивка ждёт подтверждения" действует только для того раздела, в который она была
  // записана. Устаревший флаг (например, после ручной перепрошивки по USB) просто снимается.
  s_prefs.begin("ota", false);
  String target = s_prefs.getString("target", "");
  if (s_prefs.getBool("pending", false)) {
    if (run && target == run->label) {
      s_pending = true;
      s_pendingSince = millis();
      dlog("[ota] new firmware awaiting confirmation: any HTTP request via main network within %lu s, else rollback",
           (unsigned long)(OTA_CONFIRM_TIMEOUT_MS / 1000));
    } else {
      s_prefs.putBool("pending", false);
      dlog("[ota] stale pending flag for %s cleared", target.c_str());
    }
  }
}

void otaLoop() {
  if (!s_pending || millis() - s_pendingSince < OTA_CONFIRM_TIMEOUT_MS) return;
  s_pending = false;
  s_prefs.putBool("pending", false);
  if (Update.canRollBack()) {
    dlog("[ota] NOT confirmed within %lu s, rolling back to previous firmware", (unsigned long)(OTA_CONFIRM_TIMEOUT_MS / 1000));
    delay(200);
    Update.rollBack();
    ESP.restart();
  } else {
    dlog("[ota] not confirmed, but no previous firmware to roll back to; keeping this one");
  }
}

void otaMarkStable() {
  if (s_crashCount) {
    dlog("[boot] confirmed by http access, crash counter reset (was %lu)", (unsigned long)s_crashCount);
    s_crashCount = 0;
  }
  if (s_pending) {
    s_pending = false;
    s_prefs.putBool("pending", false);
    dlog("[ota] new firmware confirmed by http access");
  }
}

bool otaPending() { return s_pending; }

uint32_t otaPendingLeftMs() {
  if (!s_pending) return 0;
  uint32_t el = millis() - s_pendingSince;
  return el >= OTA_CONFIRM_TIMEOUT_MS ? 0 : OTA_CONFIRM_TIMEOUT_MS - el;
}

static void handleGet() {
  if (!s_check()) {
    s_srv->sendHeader("Location", "/login");
    s_srv->send(302, "text/plain", "");
    return;
  }
  s_srv->send_P(200, "text/html; charset=utf-8", UPDATE_HTML);
}

static void handlePostDone() {
  if (!s_authOk) {
    s_srv->send(401, "application/json", "{\"ok\":false,\"error\":\"auth\"}");
    return;
  }
  bool ok = s_err.isEmpty() && !Update.hasError();
  s_srv->sendHeader("Connection", "close");
  if (ok) {
    s_srv->send(200, "application/json", "{\"ok\":true,\"rebooting\":true,\"confirm_within_s\":300}");
    dlog("[ota] success, rebooting");
    delay(500);
    ESP.restart();
  } else {
    String j = "{\"ok\":false,\"error\":\"" + s_err + "\"}";
    s_srv->send(500, "application/json", j);
  }
}

static void handleUpload() {
  HTTPUpload& up = s_srv->upload();
  if (up.status == UPLOAD_FILE_START) {
    s_authOk = s_check();
    s_err = "";
    if (!s_authOk) {
      dlog("[ota] unauthorized upload rejected");
      return;
    }
    dlog("[ota] start %s", up.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      s_err = Update.errorString();
      dlog("[ota] begin failed: %s", s_err.c_str());
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (s_authOk && s_err.isEmpty()) {
      if (Update.write(up.buf, up.currentSize) != up.currentSize) {
        s_err = Update.errorString();
        dlog("[ota] write failed: %s", s_err.c_str());
      }
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (s_authOk && s_err.isEmpty()) {
      if (Update.end(true)) {
        const esp_partition_t* boot = esp_ota_get_boot_partition();
        s_prefs.putString("target", boot ? boot->label : "");
        s_prefs.putBool("pending", true);
        dlog("[ota] written %u bytes into %s", (unsigned)up.totalSize, boot ? boot->label : "?");
      } else {
        s_err = Update.errorString();
        dlog("[ota] end failed: %s", s_err.c_str());
      }
    }
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    s_err = "aborted";
    dlog("[ota] aborted");
  }
}

void otaRegister(WebServer& server, std::function<bool()> checkAuth) {
  s_srv = &server;
  s_check = checkAuth;
  server.on("/update", HTTP_GET, handleGet);
  server.on("/update", HTTP_POST, handlePostDone, handleUpload);
}

void otaSetVersion(const char* version, const char* build) {
  s_version = version;
  s_build = build;
}

void otaInfoJson(String& out) {
  const esp_partition_t* run = esp_ota_get_running_partition();
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  out += "{\"running\":\"";
  out += run ? run->label : "?";
  out += "\",\"next\":\"";
  out += next ? next->label : "?";
  out += "\",\"sketch_size\":";
  out += (unsigned long)ESP.getSketchSize();
  out += ",\"free_space\":";
  out += (unsigned long)ESP.getFreeSketchSpace();
  out += ",\"can_rollback\":";
  out += Update.canRollBack() ? "true" : "false";
  out += ",\"pending\":";
  out += s_pending ? "true" : "false";
  out += ",\"pending_left_s\":";
  out += (unsigned long)(otaPendingLeftMs() / 1000);
  out += ",\"version\":\"";
  out += s_version;
  out += "\",\"build\":\"";
  out += s_build;
  out += "\"}";
}
