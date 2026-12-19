#pragma once

#include <Arduino.h>
#include "protocol.h"

// Кольцевой буфер последних событий open/close/moving для веб-страницы.
struct EventRec {
  uint32_t id = 0;
  String ts;
  const char* event = "";
  const char* source = "";
  BarrierPosition position = BarrierPosition::Unknown;
  uint32_t openCount = 0;
  uint32_t carCount = 0;
  uint8_t error = 0;
};

class EventLog {
 public:
  explicit EventLog(size_t capacity) : cap_(capacity ? capacity : 1) { buf_ = new EventRec[cap_]; }

  void add(const String& ts, const char* event, const BarrierStatus& st, const char* source) {
    EventRec& e = buf_[head_];
    e.id = next_++;
    e.ts = ts;
    e.event = event;
    e.source = source;
    e.position = st.position;
    e.openCount = st.openCount;
    e.carCount = st.carCount;
    e.error = st.errorCode;
    head_ = (head_ + 1) % cap_;
    if (count_ < cap_) count_++;
  }

  size_t size() const { return count_; }

  // Старые -> новые.
  void toJson(String& out) const {
    out += '[';
    for (size_t i = 0; i < count_; i++) {
      const EventRec& e = buf_[(head_ + cap_ - count_ + i) % cap_];
      if (i) out += ',';
      out += "{\"id\":";
      out += (unsigned long)e.id;
      out += ",\"ts\":\"";
      out += e.ts;
      out += "\",\"event\":\"";
      out += e.event;
      out += "\",\"source\":\"";
      out += e.source;
      out += "\",\"position\":\"";
      out += positionName(e.position);
      out += "\",\"opens\":";
      out += (unsigned long)e.openCount;
      out += ",\"cars\":";
      out += (unsigned long)e.carCount;
      out += ",\"error\":";
      out += (unsigned)e.error;
      out += ",\"error_name\":\"";
      out += errorName(e.error);
      out += "\"}";
    }
    out += ']';
  }

 private:
  EventRec* buf_;
  size_t cap_;
  size_t head_ = 0;
  size_t count_ = 0;
  uint32_t next_ = 1;
};
