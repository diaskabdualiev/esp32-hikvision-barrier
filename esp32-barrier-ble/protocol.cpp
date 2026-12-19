#include "protocol.h"
#include "mbedtls/sha256.h"

uint16_t barrierCrc16(const uint8_t* data, size_t len) {
  uint16_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (int b = 0; b < 8; b++) {
      if (crc & 0x8000) {
        crc = (uint16_t)((crc << 1) ^ 0x1021);
      } else {
        crc = (uint16_t)(crc << 1);
      }
    }
  }
  return crc;
}

static void putU32LE(std::vector<uint8_t>& v, uint32_t x) {
  v.push_back((uint8_t)(x));
  v.push_back((uint8_t)(x >> 8));
  v.push_back((uint8_t)(x >> 16));
  v.push_back((uint8_t)(x >> 24));
}

static uint32_t getU32LE(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

std::vector<uint8_t> buildRequest(uint8_t opcode, const uint8_t* payload, size_t payloadLen,
                                 uint16_t frameNum) {
  // body = opcode | frame | len | 0000 | len | data
  std::vector<uint8_t> body;
  body.push_back(opcode);
  body.push_back((uint8_t)(frameNum));
  body.push_back((uint8_t)(frameNum >> 8));
  putU32LE(body, (uint32_t)payloadLen);
  body.push_back(0);
  body.push_back(0);
  putU32LE(body, (uint32_t)payloadLen);
  if (payload && payloadLen) {
    body.insert(body.end(), payload, payload + payloadLen);
  }

  uint16_t crc = barrierCrc16(body.data(), body.size());

  std::vector<uint8_t> frame;
  const uint8_t hdr[] = {0x55, 0x66, 0xAA, 0xBB, 0x01};
  frame.insert(frame.end(), hdr, hdr + 5);
  frame.push_back((uint8_t)(crc));        // LE
  frame.push_back((uint8_t)(crc >> 8));
  frame.insert(frame.end(), body.begin(), body.end());
  const uint8_t tail[] = {0x77, 0x88, 0xCC, 0xDD};
  frame.insert(frame.end(), tail, tail + 4);
  return frame;
}

BarrierFrame parseFrame(const uint8_t* buf, size_t len) {
  BarrierFrame f;
  // Ищем заголовок
  int start = -1;
  for (size_t i = 0; i + 9 < len; i++) {
    if (buf[i] == 0x55 && buf[i + 1] == 0x66 && buf[i + 2] == 0xAA && buf[i + 3] == 0xBB &&
        buf[i + 4] == 0x01) {
      start = (int)i;
      break;
    }
  }
  if (start < 0) return f;

  const uint8_t* p = buf + start;
  size_t remain = len - (size_t)start;
  if (remain < 14) return f;

  f.opcode = p[7];
  f.frameNum = (uint16_t)p[8] | ((uint16_t)p[9] << 8);
  uint32_t dataLen = getU32LE(p + 10);
  // Приложение читает data сразу после первого len (offset 14 от 55).
  size_t dataOff = 14;
  if (remain < dataOff + dataLen + 4) {
    // Иногда в ответе как в запросе есть 00 00 + второй len.
    if (remain >= 20 && p[14] == 0x00 && p[15] == 0x00) {
      dataOff = 20;
    }
  }
  if (remain < dataOff + dataLen + 4) return f;

  const uint8_t* tail = p + dataOff + dataLen;
  if (!(tail[0] == 0x77 && tail[1] == 0x88 && tail[2] == 0xCC && tail[3] == 0xDD)) {
    // Попробовать вариант с запасным смещением
    if (dataOff == 14 && remain >= 20 + dataLen + 4) {
      dataOff = 20;
      tail = p + dataOff + dataLen;
      if (!(tail[0] == 0x77 && tail[1] == 0x88 && tail[2] == 0xCC && tail[3] == 0xDD)) {
        return f;
      }
    } else {
      return f;
    }
  }

  f.data.assign(p + dataOff, p + dataOff + dataLen);
  f.ok = true;
  return f;
}

String bytesToHex(const uint8_t* data, size_t len) {
  static const char* hex = "0123456789ABCDEF";
  String s;
  s.reserve(len * 2);
  for (size_t i = 0; i < len; i++) {
    s += hex[data[i] >> 4];
    s += hex[data[i] & 0x0F];
  }
  return s;
}

size_t hexToBytes(const String& hex, uint8_t* out, size_t maxLen) {
  size_t n = 0;
  auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i + 1 < (size_t)hex.length() && n < maxLen; i += 2) {
    int hi = nib(hex[i]);
    int lo = nib(hex[i + 1]);
    if (hi < 0 || lo < 0) break;
    out[n++] = (uint8_t)((hi << 4) | lo);
  }
  return n;
}

void encodePassword(const char* password, bool isNewType, std::vector<uint8_t>& out) {
  out.clear();
  if (!password) return;
  if (isNewType) {
    for (const char* p = password; *p; p++) {
      out.push_back((uint8_t)(*p));
    }
  } else {
    // Старый тип: каждая цифра как байт 0x0N. "123456" -> 01 02 03 04 05 06
    for (const char* p = password; *p; p++) {
      if (*p >= '0' && *p <= '9') {
        out.push_back((uint8_t)(*p - '0'));
      } else {
        out.push_back((uint8_t)(*p));
      }
    }
  }
}

void makeAuthHash(const char* password, bool isNewType, const uint8_t* random, size_t randomLen,
                  uint8_t sha256Out[32]) {
  std::vector<uint8_t> pwd;
  encodePassword(password, isNewType, pwd);
  std::vector<uint8_t> msg = pwd;
  if (random && randomLen) {
    msg.insert(msg.end(), random, random + randomLen);
  }
  mbedtls_sha256(msg.data(), msg.size(), sha256Out, 0);
}

BarrierStatus parseStatus(const uint8_t* data, size_t len) {
  BarrierStatus s;
  if (!data || len < 8) return s;
  // Если плата отвечает тем же layout, что запрос: 00 00 + len4 + payload
  if (len >= 14 && data[0] == 0x00 && data[1] == 0x00) {
    data += 6;
    len -= 6;
  }
  s.position = (BarrierPosition)data[0];
  s.errorCode = data[1];
  s.protect = data[2] == 0x01;
  s.induction = data[3] == 0x01;
  s.openInput = data[4] == 0x01;
  s.closeInput = data[5] == 0x01;
  s.stopInput = data[6] == 0x01;
  s.remoteCount = data[7];
  if (len >= 12) s.carCount = getU32LE(data + 8);
  if (len >= 16) s.openCount = getU32LE(data + 12);
  s.valid = true;
  return s;
}

const char* positionName(BarrierPosition p) {
  switch (p) {
    case BarrierPosition::Middle:
      return "middle";
    case BarrierPosition::Open:
      return "open";
    case BarrierPosition::Closed:
      return "closed";
    default:
      return "unknown";
  }
}

const char* errorName(uint8_t code) {
  switch (code) {
    case 0x00:
      return "ok";
    case 0x01:
      return "overcurrent_hw";
    case 0x02:
      return "overcurrent_sw";
    case 0x03:
      return "blocked_or_overload";
    case 0x04:
      return "overload";
    case 0x05:
      return "encoder";
    case 0x06:
      return "overvoltage";
    case 0x07:
      return "undervoltage";
    case 0x0d:
      return "limit_exception";
    case 0x0e:
      return "anti_learning";
    case 0x10:
      return "stop_port_short";
    case 0x11:
      return "fall_port_short";
    case 0x17:
      return "brake_resistor";
    case 0x18:
      return "hall_signal";
    case 0x64:
      return "rise_timeout";
    case 0x65:
      return "fall_timeout";
    case 0x66:
      return "learn_timeout";
    default:
      return "unknown_error";
  }
}

const char* sourceGuess(const BarrierStatus& st) {
  if (st.openInput) return "camera";
  return "remote_or_button";
}
