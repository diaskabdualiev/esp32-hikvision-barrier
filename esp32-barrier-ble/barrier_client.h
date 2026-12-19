#pragma once

#include "protocol.h"
#include <BLEDevice.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

class BarrierClient {
 public:
  bool begin(const char* password, const char* preferredName = "");
  void loop();

  bool isReady() const { return state_ == State::Ready; }
  bool isConnected() const { return connected_; }
  const char* stateName() const;  // idle | released | scanning | connecting | subscribing | auth | ready | error
  const String& deviceName() const { return foundName_; }
  const String& deviceAddr() const { return foundAddr_; }

  BarrierStatus lastStatus() const { return status_; }
  bool cameraLatched() const { return cameraLatched_; }

  // Состояние авторизации (opcode 0x27): блокировка после нескольких неверных паролей.
  struct AuthInfo {
    bool valid = false;
    bool locked = false;
    uint8_t attemptsLeft = 0;
    uint32_t lockSeconds = 0;
  };
  AuthInfo authInfo() const { return auth_; }
  const char* authError() const { return authError_; }
  uint32_t authRetryLeftMs() const { return releaseRemainingMs(); }
  void retryAuthNow();  // сбросить паузу и попробовать снова

  bool command(BarrierCmd cmd);
  // mode 0 = диапазон дат (from/to: [год-2000, мес, день, час, мин, сек]), 1 = последние count, 2 = все.
  // Возвращает текст журнала; truncated = ответ обрезан по лимиту памяти.
  bool fetchLogs(String& textOut, uint8_t mode, uint32_t count = 20, const uint8_t* from = nullptr,
                 const uint8_t* to = nullptr, bool* truncated = nullptr);
  // Часы контроллера шлагбаума (opcode 0x16 / 0x15): [год-2000, мес, день, час, мин, сек].
  bool readRtc(struct tm& out);
  bool writeRtc(const struct tm& t);
  // Прочитанное при подключении время шлагбаума и расхождение с часами ESP32 (секунды).
  bool rtcKnown() const { return rtcKnown_; }
  time_t rtcAtConnect() const { return rtcAtConnect_; }
  long rtcOffsetSec() const { return rtcOffset_; }
  bool syncRtcNow();
  // Смещение часов шлагбаума ДО их перевода (секунды, barrier - real) и значение часов шлагбаума в момент
  // перевода: записи журнала со временем раньше этой границы пересчитываются старым смещением.
  long rtcLegacyOffset() const { return rtcLegacyOff_; }
  time_t rtcLegacyUntil() const { return rtcLegacyUntil_; }
  void setRtcLegacy(long offsetSec, time_t untilBarrierTime);
  void loadRtcLegacy();

  // Любой opcode для отладки (/api/raw). Требует подключения (авторизация не обязательна).
  bool rawRequest(uint8_t opcode, const uint8_t* data, size_t len, BarrierFrame& reply, uint32_t timeoutMs = 3000);
  // Сменить пароль на лету: переподключение и новая авторизация.
  void setPassword(const char* password);

  // Отключиться от шлагбаума и не сканировать ms миллисекунд (чтобы подключился телефон).
  void release(uint32_t ms);
  uint32_t releaseRemainingMs() const;

  typedef void (*EventCb)(const char* event, const BarrierStatus& st, const char* source);
  void onEvent(EventCb cb) { eventCb_ = cb; }

 private:
  enum class State {
    Idle,
    Scanning,
    Connecting,
    Subscribing,
    Auth,
    Ready,
    Error
  };

  class AdvertisedCb : public BLEAdvertisedDeviceCallbacks {
   public:
    explicit AdvertisedCb(BarrierClient* parent) : parent_(parent) {}
    void onResult(BLEAdvertisedDevice advertisedDevice) override;

   private:
    BarrierClient* parent_;
  };

  class ClientCb : public BLEClientCallbacks {
   public:
    explicit ClientCb(BarrierClient* parent) : parent_(parent) {}
    void onConnect(BLEClient* c) override;
    void onDisconnect(BLEClient* c) override;

   private:
    BarrierClient* parent_;
  };

  static void notifyThunk(BLERemoteCharacteristic* c, uint8_t* data, size_t len, bool isNotify);
  static void scanDoneThunk(BLEScanResults results);
  void onNotify(uint8_t* data, size_t len);

  bool sendOpcode(uint8_t opcode, const uint8_t* payload, size_t len, BarrierFrame& reply,
                  uint32_t timeoutMs = 3000);
  bool authenticate();
  bool readAuthInfo(AuthInfo& out);
  void handleStatus(const BarrierStatus& st);
  void startScan();
  bool connectTo();

  BLEUUID serviceUuid_ = BLEUUID((uint16_t)0x5443);
  BLEUUID writeUuid_ = BLEUUID((uint16_t)0x5441);
  BLEUUID notifyUuid_ = BLEUUID((uint16_t)0x5440);

  BLEScan* scan_ = nullptr;
  BLEClient* client_ = nullptr;
  BLERemoteCharacteristic* writeChar_ = nullptr;
  BLERemoteCharacteristic* notifyChar_ = nullptr;
  AdvertisedCb* advCb_ = nullptr;
  ClientCb* clientCb_ = nullptr;

  String password_;
  String preferredName_;
  String foundAddr_;
  String foundName_;
  esp_ble_addr_type_t foundAddrType_ = BLE_ADDR_TYPE_PUBLIC;

  State state_ = State::Idle;
  volatile bool connected_ = false;
  volatile bool foundDevice_ = false;
  volatile bool scanDone_ = false;
  uint32_t stateAt_ = 0;
  uint32_t lastPoll_ = 0;
  uint32_t lastScan_ = 0;
  uint32_t holdUntil_ = 0;
  uint8_t scanLogged_ = 0;
  bool knownDevice_ = false;      // адрес шлагбаума уже проверен успешным подключением
  uint8_t directTries_ = 0;       // подряд неудачных прямых подключений
  uint8_t pollFails_ = 0;

  std::vector<uint8_t> rxBuf_;
  volatile bool gotFrame_ = false;
  BarrierFrame lastFrame_;
  SemaphoreHandle_t rxMux_ = nullptr;

  BarrierStatus status_;
  AuthInfo auth_;
  const char* authError_ = "";
  BarrierPosition lastPos_ = BarrierPosition::Unknown;
  bool cameraLatched_ = false;       // вход Open был активен, пока стрела шла вверх
  bool cameraCloseLatched_ = false;  // вход Close был активен, пока стрела шла вниз
  bool rtcKnown_ = false;
  time_t rtcAtConnect_ = 0;
  long rtcOffset_ = 0;
  bool rtcChecked_ = false;
  long rtcLegacyOff_ = 0;
  time_t rtcLegacyUntil_ = 0;
  EventCb eventCb_ = nullptr;

  static BarrierClient* self_;
};
