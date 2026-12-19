#include "barrier_client.h"
#include "settings.h"
#include "debug_log.h"
#include <time.h>
#include <Preferences.h>

static const uint32_t SCAN_SECONDS = 5;
static const uint8_t SCAN_LOG_MAX = 8;
static const uint32_t BAD_PASSWORD_HOLD_MS = 15UL * 60UL * 1000UL;
static const uint8_t DIRECT_TRIES_MAX = 3;   // после стольких неудач возвращаемся к сканированию  // сколько чужих устройств печатать за один скан

static bool isAck02000000(const std::vector<uint8_t>& d);

BarrierClient* BarrierClient::self_ = nullptr;

void BarrierClient::AdvertisedCb::onResult(BLEAdvertisedDevice advertisedDevice) {
  if (parent_->foundDevice_) return;
  String name = advertisedDevice.haveName() ? String(advertisedDevice.getName().c_str()) : "";
  String uuid = advertisedDevice.haveServiceUUID() ? String(advertisedDevice.getServiceUUID().toString().c_str()) : "";
  bool matchUuid = false;
  if (advertisedDevice.haveServiceUUID()) {
    if (advertisedDevice.isAdvertisingService(parent_->serviceUuid_)) matchUuid = true;
    String u = uuid;
    u.toUpperCase();
    if (u.indexOf("5443") >= 0) matchUuid = true;
  }
  bool matchName = parent_->preferredName_.length() && name.indexOf(parent_->preferredName_) >= 0;

  if (!matchUuid && !matchName) {
    // Показываем, что видно в эфире (помогает понять, светится ли шлагбаум). Безымянные устройства
    // без сервиса — телефоны и наушники, их печатаем только в режиме сырых логов.
    bool interesting = name.length() || uuid.length() || dlogRawEnabled();
    if (interesting && parent_->scanLogged_ < SCAN_LOG_MAX) {
      parent_->scanLogged_++;
      dlog("[scan] seen %s rssi=%d name=\"%s\" uuid=%s", advertisedDevice.getAddress().toString().c_str(),
           advertisedDevice.getRSSI(), name.c_str(), uuid.length() ? uuid.c_str() : "-");
    }
    return;
  }
  if (!name.length() && !matchUuid) return;

  dlog("[scan] FOUND %s %s rssi=%d uuid_match=%d addr_type=%d", name.c_str(),
       advertisedDevice.getAddress().toString().c_str(), advertisedDevice.getRSSI(), matchUuid,
       (int)advertisedDevice.getAddressType());
  parent_->foundAddr_ = advertisedDevice.getAddress().toString().c_str();
  parent_->foundAddrType_ = advertisedDevice.getAddressType();
  parent_->foundName_ = name;
  parent_->foundDevice_ = true;
  advertisedDevice.getScan()->stop();
}

void BarrierClient::ClientCb::onConnect(BLEClient*) { parent_->connected_ = true; }

void BarrierClient::ClientCb::onDisconnect(BLEClient*) {
  parent_->connected_ = false;
  parent_->writeChar_ = nullptr;
  parent_->notifyChar_ = nullptr;
  parent_->state_ = BarrierClient::State::Idle;
  parent_->lastScan_ = millis();
  dlog("[ble] disconnected, will rescan");
}

void BarrierClient::notifyThunk(BLERemoteCharacteristic*, uint8_t* data, size_t len, bool) {
  if (self_) self_->onNotify(data, len);
}

void BarrierClient::scanDoneThunk(BLEScanResults) {
  if (self_) self_->scanDone_ = true;
}

void BarrierClient::onNotify(uint8_t* data, size_t len) {
  if (!rxMux_) return;
  if (dlogRawEnabled()) dlogHex("[rx]", data, len);
  xSemaphoreTake(rxMux_, portMAX_DELAY);
  rxBuf_.insert(rxBuf_.end(), data, data + len);
  BarrierFrame f = parseFrame(rxBuf_.data(), rxBuf_.size());
  if (f.ok) {
    lastFrame_ = f;
    gotFrame_ = true;
    rxBuf_.clear();
  } else if (rxBuf_.size() > 512) {
    dlog("[rx] buffer overflow without valid frame, dropping %u bytes", (unsigned)rxBuf_.size());
    rxBuf_.clear();
  }
  xSemaphoreGive(rxMux_);
  if (f.ok && dlogRawEnabled()) {
    dlog("[rx] frame op=0x%02X n=%u data=%s", f.opcode, (unsigned)f.frameNum,
         bytesToHex(f.data.data(), f.data.size()).c_str());
  }
}

bool BarrierClient::begin(const char* password, const char* preferredName) {
  self_ = this;
  password_ = password ? password : "";
  preferredName_ = preferredName ? preferredName : "";
  rxMux_ = xSemaphoreCreateMutex();
  advCb_ = new AdvertisedCb(this);
  clientCb_ = new ClientCb(this);

  BLEDevice::init("esp32-barrier");
  BLEDevice::setMTU(517);
  scan_ = BLEDevice::getScan();
  scan_->setAdvertisedDeviceCallbacks(advCb_, false);
  scan_->setInterval(1349);
  scan_->setWindow(449);
  scan_->setActiveScan(true);

  state_ = State::Idle;
  dlog("[ble] init ok, looking for service 0x5443%s%s", preferredName_.length() ? " name~" : "",
       preferredName_.c_str());
  startScan();
  return true;
}

// Неблокирующий скан: завершение приходит в scanDoneThunk, находка — в AdvertisedCb.
void BarrierClient::startScan() {
  directTries_ = 0;
  foundDevice_ = false;
  scanDone_ = false;
  scanLogged_ = 0;
  foundAddr_ = "";
  state_ = State::Scanning;
  stateAt_ = millis();
  lastScan_ = millis();
  if (!scan_->start(SCAN_SECONDS, scanDoneThunk, false)) {
    dlog("[ble] scan start failed");
    scanDone_ = true;
  }
}

bool BarrierClient::connectTo() {
  if (client_) {
    client_->disconnect();
    delete client_;
    client_ = nullptr;
  }
  client_ = BLEDevice::createClient();
  client_->setClientCallbacks(clientCb_);

  BLEAddress addr(foundAddr_.c_str());
  dlog("[ble] connecting %s (%s)", foundName_.c_str(), foundAddr_.c_str());
  if (!client_->connect(addr, foundAddrType_)) {
    dlog("[ble] connect failed");
    return false;
  }
  // Кадры длиннее 20 байт: как и приложение, просим большой MTU.
  client_->setMTU(517);
  delay(300);
  dlog("[ble] connected, mtu=%u", (unsigned)client_->getMTU());

  BLERemoteService* svc = client_->getService(serviceUuid_);
  if (!svc) {
    dlog("[ble] no service 5443 on this device");
    client_->disconnect();
    return false;
  }
  writeChar_ = svc->getCharacteristic(writeUuid_);
  notifyChar_ = svc->getCharacteristic(notifyUuid_);
  if (!writeChar_ || !notifyChar_) {
    dlog("[ble] missing characteristic 5441/5440");
    client_->disconnect();
    return false;
  }
  dlog("[ble] 5441 write=%d writeNR=%d | 5440 notify=%d indicate=%d", writeChar_->canWrite(),
       writeChar_->canWriteNoResponse(), notifyChar_->canNotify(), notifyChar_->canIndicate());
  if (notifyChar_->canNotify()) {
    notifyChar_->registerForNotify(notifyThunk, true);
  } else if (notifyChar_->canIndicate()) {
    notifyChar_->registerForNotify(notifyThunk, false);
  }
  connected_ = true;
  knownDevice_ = true;
  directTries_ = 0;
  return true;
}

bool BarrierClient::sendOpcode(uint8_t opcode, const uint8_t* payload, size_t len, BarrierFrame& reply,
                              uint32_t timeoutMs) {
  if (!writeChar_ || !connected_) return false;

  std::vector<uint8_t> frame = buildRequest(opcode, payload, len);
  xSemaphoreTake(rxMux_, portMAX_DELAY);
  gotFrame_ = false;
  rxBuf_.clear();
  lastFrame_.ok = false;
  xSemaphoreGive(rxMux_);

  if (dlogRawEnabled()) dlogHex("[tx]", frame.data(), frame.size());
  // Как Android-приложение: запись с подтверждением, если характеристика её поддерживает.
  bool withResponse = writeChar_->canWrite();
  writeChar_->writeValue(frame.data(), (int)frame.size(), withResponse);

  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    xSemaphoreTake(rxMux_, portMAX_DELAY);
    bool got = gotFrame_;
    BarrierFrame f = lastFrame_;
    xSemaphoreGive(rxMux_);
    if (got && f.ok && f.opcode == opcode) {
      reply = f;
      return true;
    }
    if (!connected_) return false;
    delay(10);
  }
  dlog("[ble] timeout waiting reply to opcode 0x%02X", opcode);
  return false;
}

bool BarrierClient::readRtc(struct tm& out) {
  uint8_t z = 0x00;
  BarrierFrame f;
  if (!sendOpcode(0x16, &z, 1, f)) return false;
  if (f.data.size() < 6) {
    dlog("[rtc] short reply: %s", bytesToHex(f.data.data(), f.data.size()).c_str());
    return false;
  }
  memset(&out, 0, sizeof(out));
  out.tm_year = 100 + f.data[0];  // 2000 + N
  out.tm_mon = (int)f.data[1] - 1;
  out.tm_mday = f.data[2];
  out.tm_hour = f.data[3];
  out.tm_min = f.data[4];
  out.tm_sec = f.data[5];
  out.tm_isdst = -1;
  return true;
}

bool BarrierClient::writeRtc(const struct tm& t) {
  uint8_t d[6] = {(uint8_t)(t.tm_year - 100), (uint8_t)(t.tm_mon + 1), (uint8_t)t.tm_mday,
                  (uint8_t)t.tm_hour,         (uint8_t)t.tm_min,      (uint8_t)t.tm_sec};
  BarrierFrame f;
  if (!sendOpcode(0x15, d, 6, f)) return false;
  bool ok = isAck02000000(f.data);
  dlog("[rtc] set %04d-%02d-%02d %02d:%02d:%02d -> %s", 1900 + t.tm_year, t.tm_mon + 1, t.tm_mday, t.tm_hour,
       t.tm_min, t.tm_sec, ok ? "ok" : "rejected");
  return ok;
}

void BarrierClient::setRtcLegacy(long offsetSec, time_t untilBarrierTime) {
  rtcLegacyOff_ = offsetSec;
  rtcLegacyUntil_ = untilBarrierTime;
  Preferences pr;
  pr.begin("rtc", false);
  pr.putLong("legacy_off", offsetSec);
  pr.putULong("legacy_until", (uint32_t)untilBarrierTime);
  pr.end();
  dlog("[rtc] legacy offset %ld s applies to journal records before barrier time %lu", offsetSec,
       (unsigned long)untilBarrierTime);
}

void BarrierClient::loadRtcLegacy() {
  Preferences pr;
  if (!pr.begin("rtc", true)) return;
  rtcLegacyOff_ = pr.getLong("legacy_off", 0);
  rtcLegacyUntil_ = (time_t)pr.getULong("legacy_until", 0);
  pr.end();
}

// Выставить часы шлагбаума по часам ESP32. Требует, чтобы время ESP32 было реальным.
bool BarrierClient::syncRtcNow() {
  time_t now = time(nullptr);
  if (now < 1700000000) {
    dlog("[rtc] ESP32 clock is not set, cannot sync barrier");
    return false;
  }
  // Запоминаем, как часы шли до перевода: старые записи журнала останутся с прежними метками.
  if (rtcKnown_ && (rtcOffset_ > 86400 || rtcOffset_ < -86400)) {
    struct tm cur;
    if (readRtc(cur)) setRtcLegacy(rtcOffset_, mktime(&cur));
  }
  struct tm lt;
  localtime_r(&now, &lt);
  if (!writeRtc(lt)) return false;
  struct tm check;
  if (readRtc(check)) {
    time_t bt = mktime(&check);
    rtcAtConnect_ = bt;
    rtcOffset_ = (long)(bt - time(nullptr));
    rtcKnown_ = true;
  }
  return true;
}

bool BarrierClient::rawRequest(uint8_t opcode, const uint8_t* data, size_t len, BarrierFrame& reply,
                               uint32_t timeoutMs) {
  return sendOpcode(opcode, data, len, reply, timeoutMs);
}

void BarrierClient::setPassword(const char* password) {
  String p = password ? password : "";
  if (p == password_) return;
  password_ = p;
  authError_ = "";
  auth_ = AuthInfo{};
  dlog("[ble] password changed, reconnecting");
  release(1000);
}

void BarrierClient::retryAuthNow() {
  authError_ = "";
  auth_ = AuthInfo{};
  holdUntil_ = millis();
  lastScan_ = millis() - 3000;
  dlog("[ble] manual auth retry requested");
}

static bool isAck02000000(const std::vector<uint8_t>& d) {
  return d.size() >= 4 && d[0] == 0x02 && d[1] == 0x00 && d[2] == 0x00 && d[3] == 0x00;
}

// Opcode 0x27: [статус, осталось попыток, время блокировки 4 байта LE (секунды)].
// Статус 0x02 = заблокирован, 0x00 = можно пробовать.
bool BarrierClient::readAuthInfo(AuthInfo& out) {
  uint8_t z = 0x00;
  BarrierFrame f;
  if (!sendOpcode(0x27, &z, 1, f)) return false;
  if (f.data.size() < 6) {
    dlog("[auth] 0x27 short reply: %s", bytesToHex(f.data.data(), f.data.size()).c_str());
    return false;
  }
  out.valid = true;
  out.locked = f.data[0] == 0x02;
  out.attemptsLeft = f.data[1];
  out.lockSeconds = (uint32_t)f.data[2] | ((uint32_t)f.data[3] << 8) | ((uint32_t)f.data[4] << 16) |
                    ((uint32_t)f.data[5] << 24);
  return true;
}

bool BarrierClient::authenticate() {
  uint8_t z = 0x00;
  BarrierFrame f;

  if (!sendOpcode(0x24, &z, 1, f)) return false;
  dlog("[auth] 0x24 has_password reply=%s", bytesToHex(f.data.data(), f.data.size()).c_str());
  if (!isAck02000000(f.data)) {
    authError_ = "На шлагбауме не задан пароль. Задайте его в приложении Barrier.";
    dlog("[auth] barrier has no password yet; set it in the Barrier app first");
    holdUntil_ = millis() + BAD_PASSWORD_HOLD_MS;
    return false;
  }

  bool isNew = false;
  if (sendOpcode(0x26, &z, 1, f)) {
    isNew = isAck02000000(f.data);
    dlog("[auth] 0x26 reply=%s -> password type %s", bytesToHex(f.data.data(), f.data.size()).c_str(),
         isNew ? "new(16 chars)" : "old(6 digits)");
  } else {
    dlog("[auth] 0x26 no reply, assuming old password type");
  }

  // Как приложение: перед отправкой пароля спрашиваем, не заблокирован ли шлагбаум.
  AuthInfo info;
  if (readAuthInfo(info)) {
    auth_ = info;
    if (info.locked) {
      authError_ = "Шлагбаум заблокирован после неверных паролей";
      dlog("[auth] LOCKED, retry in %lu s; not spending an attempt", (unsigned long)info.lockSeconds);
      holdUntil_ = millis() + (info.lockSeconds + 10) * 1000UL;
      return false;
    }
    dlog("[auth] 0x27 ok, attempts left: %u", (unsigned)info.attemptsLeft);
  }

  if (!sendOpcode(0x22, &z, 1, f)) return false;
  std::vector<uint8_t> random = f.data;
  dlog("[auth] random(%u)=%s", (unsigned)random.size(), bytesToHex(random.data(), random.size()).c_str());

  uint8_t hash[32];
  makeAuthHash(password_.c_str(), isNew, random.data(), random.size(), hash);
  if (!sendOpcode(0x23, hash, 32, f, 4000)) return false;
  dlog("[auth] 0x23 reply=%s", bytesToHex(f.data.data(), f.data.size()).c_str());
  if (isAck02000000(f.data)) {
    authError_ = "";
    auth_ = AuthInfo{};
    dlog("[auth] ok");
    return true;
  }

  // Пароль отвергнут. Повторять его бессмысленно и вредно: попытки ограничены.
  if (readAuthInfo(info)) {
    auth_ = info;
    if (info.locked) {
      authError_ = "Шлагбаум заблокирован после неверных паролей";
      dlog("[auth] WRONG PASSWORD -> locked, retry in %lu s", (unsigned long)info.lockSeconds);
      holdUntil_ = millis() + (info.lockSeconds + 10) * 1000UL;
      return false;
    }
    dlog("[auth] WRONG PASSWORD, %u attempt(s) left before lockout", (unsigned)info.attemptsLeft);
  } else {
    dlog("[auth] WRONG PASSWORD");
  }
  authError_ = "Неверный пароль. Проверьте пароль из приложения Barrier.";
  dlog("[auth] pausing %lu min; change the password to retry immediately",
       (unsigned long)(BAD_PASSWORD_HOLD_MS / 60000));
  holdUntil_ = millis() + BAD_PASSWORD_HOLD_MS;
  return false;
}

void BarrierClient::handleStatus(const BarrierStatus& st) {
  status_ = st;
  if (!st.valid) return;

  // Импульсы камеры на входах Open и Close короче времени хода стрелы: запоминаем их,
  // пока стрела не дошла до соответствующего конца.
  if (st.openInput && st.position != BarrierPosition::Open) cameraLatched_ = true;
  if (st.closeInput && st.position != BarrierPosition::Closed) cameraCloseLatched_ = true;

  if (lastPos_ != BarrierPosition::Unknown && st.position != lastPos_) {
    const char* ev = nullptr;
    if (st.position == BarrierPosition::Open) ev = "open";
    else if (st.position == BarrierPosition::Closed) ev = "close";
    else if (st.position == BarrierPosition::Middle) ev = "moving";
    bool rising = st.position == BarrierPosition::Open ||
                  (st.position == BarrierPosition::Middle && lastPos_ == BarrierPosition::Closed);
    bool falling = st.position == BarrierPosition::Closed ||
                   (st.position == BarrierPosition::Middle && lastPos_ == BarrierPosition::Open);
    const char* src = "remote_or_button";
    if (rising && (cameraLatched_ || st.openInput)) src = "camera";
    else if (falling && (cameraCloseLatched_ || st.closeInput)) src = "camera";
    if (ev && eventCb_) eventCb_(ev, st, src);
    if (st.position == BarrierPosition::Open) cameraLatched_ = false;
    if (st.position == BarrierPosition::Closed) cameraCloseLatched_ = false;
  }
  lastPos_ = st.position;
}

void BarrierClient::loop() {
  switch (state_) {
    case State::Idle:
      if ((int32_t)(holdUntil_ - millis()) > 0) break;  // отпущен для телефона / пауза после ошибки
      if (millis() - lastScan_ <= 2000) break;
      // Шлагбаум рекламируется редко: скан после разрыва может занять минуты.
      // Если адрес уже known, пробуем подключиться напрямую.
      if (knownDevice_ && foundAddr_.length() && directTries_ < DIRECT_TRIES_MAX) {
        directTries_++;
        lastScan_ = millis();
        dlog("[ble] direct reconnect to %s (try %u/%u)", foundAddr_.c_str(), directTries_, DIRECT_TRIES_MAX);
        state_ = State::Connecting;
        break;
      }
      startScan();
      break;

    case State::Scanning:
      if (foundDevice_) {
        state_ = State::Connecting;
        break;
      }
      if (scanDone_) {
        state_ = State::Idle;
        lastScan_ = millis();
        break;
      }
      if (millis() - stateAt_ > (SCAN_SECONDS + 3) * 1000) {
        scan_->stop();
        state_ = State::Idle;
        lastScan_ = millis();
      }
      break;

    case State::Connecting:
      if (!connectTo()) {
        state_ = State::Idle;
        lastScan_ = millis();
        break;
      }
      state_ = State::Subscribing;
      stateAt_ = millis();
      break;

    case State::Subscribing:
      // Плате нужно чуть времени после подписки на notify, как в приложении.
      if (millis() - stateAt_ > 800) {
        state_ = State::Auth;
      }
      break;

    case State::Auth:
      if (authenticate()) {
        state_ = State::Ready;
        lastPoll_ = 0;
        pollFails_ = 0;
        rtcChecked_ = false;
        lastPos_ = BarrierPosition::Unknown;
        dlog("[ble] ready, polling status every %u ms", (unsigned)g_cfg.pollMs);
      } else {
        if (client_) client_->disconnect();
        state_ = State::Idle;
        lastScan_ = millis();  // holdUntil_ уже выставлен в authenticate(), если нужна пауза
      }
      break;

    case State::Ready: {
      if (!connected_) {
        state_ = State::Idle;
        break;
      }
      if (!rtcChecked_) {
        rtcChecked_ = true;
        struct tm bt;
        if (readRtc(bt)) {
          struct tm copy = bt;
          time_t bsec = mktime(&copy);
          rtcAtConnect_ = bsec;
          rtcKnown_ = true;
          time_t now = time(nullptr);
          rtcOffset_ = now > 1700000000 ? (long)(bsec - now) : 0;
          dlog("[rtc] barrier clock %04d-%02d-%02d %02d:%02d:%02d (offset %ld s)", 1900 + bt.tm_year, bt.tm_mon + 1,
               bt.tm_mday, bt.tm_hour, bt.tm_min, bt.tm_sec, rtcOffset_);
          // Часы шлагбаума уезжают (с завода стоит 2018 год), из-за этого журнал бесполезен.
          if (g_cfg.rtcSync == RTC_SYNC_ON && now > 1700000000 && (rtcOffset_ > 60 || rtcOffset_ < -60)) {
            dlog("[rtc] offset %ld s is too big, syncing barrier clock", rtcOffset_);
            syncRtcNow();
          }
        }
      }
      if (millis() - lastPoll_ >= g_cfg.pollMs) {
        lastPoll_ = millis();
        uint8_t z = 0x00;
        BarrierFrame f;
        if (sendOpcode(0x11, &z, 1, f, 1500)) {
          pollFails_ = 0;
          BarrierStatus st = parseStatus(f.data.data(), f.data.size());
          if (!st.valid) dlog("[ble] status reply too short: %s", bytesToHex(f.data.data(), f.data.size()).c_str());
          handleStatus(st);
        } else if (connected_) {
          // Слишком частый опрос шлагбаум не тянет: даём паузу, а не долбим дальше.
          if (++pollFails_ >= 3) {
            dlog("[ble] %u status polls failed in a row, backing off 5 s", (unsigned)pollFails_);
            lastPoll_ = millis() + 5000 - g_cfg.pollMs;
            pollFails_ = 0;
          }
        }
      }
      break;
    }

    default:
      break;
  }
}

const char* BarrierClient::stateName() const {
  switch (state_) {
    case State::Idle:
      return (int32_t)(holdUntil_ - millis()) > 0 ? "released" : "idle";
    case State::Scanning:
      return "scanning";
    case State::Connecting:
      return "connecting";
    case State::Subscribing:
      return "subscribing";
    case State::Auth:
      return "auth";
    case State::Ready:
      return "ready";
    default:
      return "error";
  }
}

void BarrierClient::release(uint32_t ms) {
  holdUntil_ = millis() + ms;
  if (state_ == State::Scanning) scan_->stop();
  if (client_ && connected_) client_->disconnect();
  connected_ = false;
  writeChar_ = nullptr;
  notifyChar_ = nullptr;
  state_ = State::Idle;
  lastScan_ = millis();
  status_ = BarrierStatus{};
  dlog("[ble] released for %lu s", (unsigned long)(ms / 1000));
}

uint32_t BarrierClient::releaseRemainingMs() const {
  int32_t left = (int32_t)(holdUntil_ - millis());
  return left > 0 ? (uint32_t)left : 0;
}

bool BarrierClient::command(BarrierCmd cmd) {
  uint8_t b = (uint8_t)cmd;
  BarrierFrame f;
  if (!sendOpcode(0x13, &b, 1, f)) return false;
  bool ok = isAck02000000(f.data);
  dlog("[cmd] 0x13 %02X -> %s (%s)", b, ok ? "ack" : "nack", bytesToHex(f.data.data(), f.data.size()).c_str());
  return ok;
}

bool BarrierClient::fetchLogs(String& textOut, uint8_t mode, uint32_t count, const uint8_t* from,
                              const uint8_t* to, bool* truncated) {
  if (!writeChar_ || !connected_) return false;
  const size_t MAX_TEXT = 24000;  // потолок по памяти: журнал может быть на тысячи записей
  if (truncated) *truncated = false;

  std::vector<uint8_t> payload;
  if (mode == 0) {
    if (!from || !to) return false;
    payload.push_back(0x00);
    payload.insert(payload.end(), from, from + 6);
    payload.insert(payload.end(), to, to + 6);
  } else if (mode == 1) {
    payload.push_back(0x01);
    payload.push_back((uint8_t)count);
    payload.push_back((uint8_t)(count >> 8));
    payload.push_back((uint8_t)(count >> 16));
    payload.push_back((uint8_t)(count >> 24));
  } else if (mode == 2) {
    payload.push_back(0x02);
  } else {
    return false;
  }

  std::vector<uint8_t> frame = buildRequest(0x12, payload.data(), payload.size());
  xSemaphoreTake(rxMux_, portMAX_DELAY);
  gotFrame_ = false;
  rxBuf_.clear();
  xSemaphoreGive(rxMux_);
  if (dlogRawEnabled()) dlogHex("[tx]", frame.data(), frame.size());
  dlog("[log] request mode=%u payload=%s", (unsigned)mode, bytesToHex(payload.data(), payload.size()).c_str());
  writeChar_->writeValue(frame.data(), (int)frame.size(), writeChar_->canWrite());

  String acc;
  uint32_t t0 = millis();
  uint32_t lastData = t0;
  while (millis() - t0 < 60000) {
    xSemaphoreTake(rxMux_, portMAX_DELAY);
    bool got = gotFrame_;
    BarrierFrame f = lastFrame_;
    gotFrame_ = false;
    xSemaphoreGive(rxMux_);
    if (got && f.ok && f.opcode == 0x12) {
      lastData = millis();
      if (f.data.size() >= 4 && f.data[0] == 0x07 && f.data[1] == 0 && f.data[2] == 0 && f.data[3] == 0) {
        dlog("[log] retrieval failed (07): нет записей за период или шлагбаум занят");
        return false;
      }
      if (f.data.size() >= 4 && f.data[0] == 0x02 && f.data[1] == 0 && f.data[2] == 0 && f.data[3] == 0) {
        textOut = acc;
        dlog("[log] done, %u bytes", (unsigned)acc.length());
        return true;
      }
      if (acc.length() < MAX_TEXT) {
        for (uint8_t b : f.data) acc += (char)b;
      } else if (truncated && !*truncated) {
        *truncated = true;
        dlog("[log] output truncated at %u bytes", (unsigned)MAX_TEXT);
      }
    }
    if (!connected_) break;
    if (millis() - lastData > 8000) {  // поток закончился без финального ack
      dlog("[log] no more data for 8 s, finishing with %u bytes", (unsigned)acc.length());
      break;
    }
    delay(5);
  }
  textOut = acc;
  return acc.length() > 0;
}
