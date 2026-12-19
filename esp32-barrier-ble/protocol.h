#pragma once

#include <Arduino.h>
#include <vector>

// Кадр приложения Barrier:
// 55 66 AA BB 01 | CRC16-LE | opcode | frame | len_le | 00 00 | len_le | data | 77 88 CC DD
// CRC-16/CCITT (poly 0x1021, init 0) по полям начиная с opcode.

struct BarrierFrame {
  uint8_t opcode = 0;
  uint16_t frameNum = 0;
  std::vector<uint8_t> data;
  bool ok = false;
};

uint16_t barrierCrc16(const uint8_t* data, size_t len);
std::vector<uint8_t> buildRequest(uint8_t opcode, const uint8_t* payload, size_t payloadLen,
                                 uint16_t frameNum = 0);
BarrierFrame parseFrame(const uint8_t* buf, size_t len);

String bytesToHex(const uint8_t* data, size_t len);
size_t hexToBytes(const String& hex, uint8_t* out, size_t maxLen);

// SHA256( password_encoded || random_bytes )
void encodePassword(const char* password, bool isNewType, std::vector<uint8_t>& out);
void makeAuthHash(const char* password, bool isNewType, const uint8_t* random, size_t randomLen,
                  uint8_t sha256Out[32]);

enum class BarrierPosition : uint8_t {
  Unknown = 0x00,
  Middle = 0x01,
  Open = 0x02,
  Closed = 0x03
};

enum class BarrierCmd : uint8_t {
  Open = 0x01,
  Close = 0x02,
  Stop = 0x03,
  Lock = 0x04,
  Unlock = 0x05
};

struct BarrierStatus {
  BarrierPosition position = BarrierPosition::Unknown;
  uint8_t errorCode = 0;       // 0x00 = норма, см. таблицу ошибок
  bool protect = false;        // анти-падение
  bool induction = false;      // петля / радар
  bool openInput = false;      // вход Open (камера)
  bool closeInput = false;
  bool stopInput = false;
  uint8_t remoteCount = 0;
  uint32_t carCount = 0;
  uint32_t openCount = 0;
  bool valid = false;
};

BarrierStatus parseStatus(const uint8_t* data, size_t len);
const char* positionName(BarrierPosition p);
const char* errorName(uint8_t code);
const char* sourceGuess(const BarrierStatus& st);  // camera / remote_or_button
