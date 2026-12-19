#pragma once

#include <Arduino.h>

// Журнал отладки: печать в Serial + кольцевой буфер для веб-страницы (/api/debug).
// Потокобезопасен: вызывается и из loop(), и из задачи BLE.
void dlogBegin();
void dlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void dlogHex(const char* prefix, const uint8_t* data, size_t len);  // одна строка hex

bool dlogRawEnabled();
void dlogSetRaw(bool on);

uint32_t dlogLastId();
// Строки с id > since, старые -> новые, не больше maxLines. JSON-массив объектов {id,t,m}.
void dlogToJson(String& out, uint32_t since, size_t maxLines);
