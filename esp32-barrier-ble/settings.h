#pragma once

#include <Arduino.h>

// Настройки в NVS (Preferences). Значения по умолчанию берутся из config.h.
// Сетевые изменения применяются "с подтверждением": если после перезагрузки в течение
// NET_COMMIT_TIMEOUT_MS никто не зашёл по HTTP (не через сервисную точку доступа),
// откатываемся на предыдущие настройки. Так нельзя потерять устройство удалённо.

enum ApMode : uint8_t { AP_FALLBACK = 0, AP_ALWAYS = 1, AP_NEVER = 2 };
enum HealMode : uint8_t { HEAL_OFF = 0, HEAL_JUMPER = 1, HEAL_ALWAYS = 2 };

struct Settings {
  uint32_t magic;
  uint16_t version;

  char barrierPassword[24];
  char barrierName[32];
  uint16_t pollMs;

  uint8_t ethDhcp;
  char ethIp[16], ethMask[16], ethGw[16], ethDns[16];

  uint8_t apMode;    // ApMode
  char apPass[65];
  uint8_t heal;      // HealMode

  char webUser[24], webPass[32];
  char webhook[128];
  char tz[40];
  char ntp[48];
  uint8_t rawLog;
  // Лежит в бывшем байте выравнивания: sizeof(Settings) остался 472, поэтому CFG_VERSION не меняли
  // и старые прошивки читают эту структуру. Новые поля добавлять так же или делать миграцию.
  uint8_t rtcSync;   // RTC_SYNC_ON = синхронизировать часы шлагбаума автоматически
};

// Любое значение, кроме этого, считается «выкл»: старые блоки NVS могли хранить здесь что угодно.
static const uint8_t RTC_SYNC_ON = 0x5A;

extern Settings g_cfg;

static const uint32_t NET_COMMIT_TIMEOUT_MS = 5UL * 60UL * 1000UL;

void settingsLoad();
bool settingsSave();
void settingsReset();               // заводские (из config.h) + сохранить
void settingsDefaults(Settings& s);

// key=value: см. settingsKeys(). Возвращает false при неизвестном ключе/невалидном значении.
bool settingsSet(const char* key, const String& value, String& err);
const char* const* settingsKeys(size_t& count);
void settingsToJson(String& out, bool includeSecrets);

// Сохранить с "подтверждением": текущие настройки уходят в резерв, новые применяются после перезагрузки.
bool settingsSaveWithBackup();
bool settingsNetPending();
void settingsNetCommit();
void settingsNetRevertAndReboot();
uint32_t settingsNetPendingLeftMs();
void settingsNetTouch();            // вызывать при подтверждённом доступе по основной сети
void settingsLoop();
