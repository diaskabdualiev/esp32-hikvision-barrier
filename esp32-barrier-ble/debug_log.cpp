#include "debug_log.h"
#include <stdarg.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const size_t DBG_LINES = 64;
static const size_t DBG_LINE_LEN = 144;

struct DbgLine {
  uint32_t id;
  uint32_t ms;
  char text[DBG_LINE_LEN];
};

static DbgLine s_lines[DBG_LINES];
static size_t s_head = 0;
static size_t s_count = 0;
static uint32_t s_nextId = 1;
static bool s_raw = false;
static SemaphoreHandle_t s_mux = nullptr;

void dlogBegin() {
  if (!s_mux) s_mux = xSemaphoreCreateMutex();
}

static void push(const char* text) {
  Serial.println(text);
  if (!s_mux) return;
  if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(50)) != pdTRUE) return;
  DbgLine& l = s_lines[s_head];
  l.id = s_nextId++;
  l.ms = millis();
  strncpy(l.text, text, DBG_LINE_LEN - 1);
  l.text[DBG_LINE_LEN - 1] = 0;
  s_head = (s_head + 1) % DBG_LINES;
  if (s_count < DBG_LINES) s_count++;
  xSemaphoreGive(s_mux);
}

void dlog(const char* fmt, ...) {
  char buf[DBG_LINE_LEN];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  push(buf);
}

void dlogHex(const char* prefix, const uint8_t* data, size_t len) {
  char buf[DBG_LINE_LEN];
  size_t n = snprintf(buf, sizeof(buf), "%s(%u) ", prefix, (unsigned)len);
  static const char* hex = "0123456789ABCDEF";
  for (size_t i = 0; i < len && n + 3 < sizeof(buf); i++) {
    buf[n++] = hex[data[i] >> 4];
    buf[n++] = hex[data[i] & 0x0F];
  }
  if (n + 3 >= sizeof(buf) && len * 2 + 8 > sizeof(buf)) {
    buf[n++] = '.';
    buf[n++] = '.';
  }
  buf[n] = 0;
  push(buf);
}

bool dlogRawEnabled() { return s_raw; }
void dlogSetRaw(bool on) { s_raw = on; }

uint32_t dlogLastId() { return s_nextId - 1; }

static void jsonEscapeInto(String& out, const char* s) {
  for (; *s; s++) {
    char c = *s;
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if ((uint8_t)c < 0x20) out += ' ';
    else out += c;
  }
}

void dlogToJson(String& out, uint32_t since, size_t maxLines) {
  out += '[';
  if (!s_mux || xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) != pdTRUE) {
    out += ']';
    return;
  }
  size_t start = (s_head + DBG_LINES - s_count) % DBG_LINES;
  size_t emitted = 0;
  // Пропускаем старые, оставляем не больше maxLines последних.
  size_t skip = 0;
  size_t total = 0;
  for (size_t i = 0; i < s_count; i++) {
    if (s_lines[(start + i) % DBG_LINES].id > since) total++;
  }
  if (total > maxLines) skip = total - maxLines;
  for (size_t i = 0; i < s_count; i++) {
    const DbgLine& l = s_lines[(start + i) % DBG_LINES];
    if (l.id <= since) continue;
    if (skip) {
      skip--;
      continue;
    }
    if (emitted++) out += ',';
    out += "{\"id\":";
    out += (unsigned long)l.id;
    out += ",\"t\":";
    out += (unsigned long)l.ms;
    out += ",\"m\":\"";
    jsonEscapeInto(out, l.text);
    out += "\"}";
  }
  xSemaphoreGive(s_mux);
  out += ']';
}
