#pragma once

#include <Arduino.h>
#include <WebServer.h>
#include <functional>

// Защита от плохой прошивки:
//  1) 3 краха подряд (panic/watchdog) -> откат на предыдущий слот;
//  2) после OTA новая прошивка должна за OTA_CONFIRM_TIMEOUT_MS получить HTTP-запрос по основной
//     сети (otaMarkStable), иначе откат. Тот же запрос обнуляет счётчик крахов.
void otaBootCheck();
void otaLoop();
void otaMarkStable();
bool otaPending();
uint32_t otaPendingLeftMs();
// /update: GET — простая форма, POST multipart "firmware" — прошивка. checkAuth не должен слать ответ.
void otaRegister(WebServer& server, std::function<bool()> checkAuth);
// version/build берутся из основного файла: он перекомпилируется при смене FW_VERSION.
void otaSetVersion(const char* version, const char* build);
void otaInfoJson(String& out);
