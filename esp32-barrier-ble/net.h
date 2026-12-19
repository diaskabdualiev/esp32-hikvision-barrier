#pragma once

#include <Arduino.h>

// Сеть строго по Ethernet (настройки в NVS). Wi‑Fi — только сервисная точка доступа.
// Исправность Ethernet: есть линк и адрес, и (шлюз отвечает по ARP за последние 90 с, либо
// по HTTP заходили за последние 3 мин). Шлюз опрашивается ARP-запросом раз в 15 с.
// apmode fallback: точка доступа поднимается, если Ethernet неисправен 60 с, или 2 ч не было
// HTTP-запросов, или ждут подтверждения новые сетевые настройки. Гаснет, когда всё в порядке.
// Самовосстановление (heal): Ethernet неисправен HEAL_AFTER_HOURS -> перейти на DHCP и перезагрузиться.
bool netBegin();
void netLoop();

bool netIsUp();              // Ethernet с адресом
bool netHealthy();           // + шлюз/HTTP в норме
String netIp();              // eth, иначе ap, иначе 0.0.0.0
String netMac();
const char* netModeName();   // "ethernet" | "ap" | "none"
bool netViaAp(IPAddress localAddr);
void netNoteHttpAccess();
void netStatusJson(String& out);
void netApplyTime();

bool netTimeValid();
String netTimeIso();
void netSetTime(uint32_t epoch);
