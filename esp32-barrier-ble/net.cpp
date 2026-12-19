#include "config.h"
#include "settings.h"
#include "net.h"
#include "debug_log.h"

#include <WiFi.h>
#include <ETH.h>
#include <time.h>
#include <sys/time.h>
#include <esp_system.h>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"

static const uint32_t AP_FALLBACK_MS = 60000;
static const uint32_t AP_IDLE_MS = 2UL * 3600UL * 1000UL;
static const uint32_t GW_PROBE_MS = 15000;
static const uint32_t GW_OK_WINDOW_MS = 90000;
static const uint32_t HTTP_OK_WINDOW_MS = 180000;
static const uint32_t PENDING_CONFIRM_BY_GW_MS = 30000;
#ifndef HEAL_AFTER_MINUTES
#define HEAL_AFTER_MINUTES (HEAL_AFTER_HOURS * 60)
#endif
static const uint32_t HEAL_AFTER_MS = (uint32_t)HEAL_AFTER_MINUTES * 60000UL;
static const IPAddress AP_IP(192, 168, 4, 1);

static bool s_ethStarted = false;
static volatile bool s_ethLink = false;
static bool s_apStarted = false;
static char s_apSsid[32] = {0};
static char s_apReason[48] = {0};

static uint32_t s_bootAt = 0;
static uint32_t s_lastGoodNet = 0;
static uint32_t s_lastHttp = 0;
static uint32_t s_lastEval = 0;
static uint32_t s_gwProbeAt = 0;
static volatile uint32_t s_gwSeen = 0;     // millis последнего ARP-ответа шлюза, 0 = не видели
static uint32_t s_unhealthySince = 0;
static bool s_healthy = true;
static bool s_jumper = false;
static bool s_ntpStarted = false;

static void onNetEvent(arduino_event_id_t ev) {
  switch (ev) {
    case ARDUINO_EVENT_ETH_START:
      ETH.setHostname(NET_HOSTNAME);
      break;
    case ARDUINO_EVENT_ETH_CONNECTED:
      s_ethLink = true;
      dlog("[eth] link up %uMbps %s", (unsigned)ETH.linkSpeed(), ETH.fullDuplex() ? "full" : "half");
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      dlog("[eth] ip %s mask %s gw %s", ETH.localIP().toString().c_str(), ETH.subnetMask().toString().c_str(),
           ETH.gatewayIP().toString().c_str());
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
      s_ethLink = false;
      dlog("[eth] link down");
      break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      dlog("[ap] client connected");
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      dlog("[ap] client disconnected");
      break;
    default:
      break;
  }
}

static bool ethHasIp() { return s_ethStarted && s_ethLink && (uint32_t)ETH.localIP() != 0; }

// Выполняется в потоке lwIP (tcpip_callback): смотрим ARP-таблицу и шлём новый запрос.
static void arpProbeCb(void* arg) {
  esp_netif_t* en = esp_netif_get_handle_from_ifkey("ETH_DEF");
  if (!en) return;
  struct netif* nif = (struct netif*)esp_netif_get_netif_impl(en);
  if (!nif) return;
  ip4_addr_t gw;
  ip4_addr_set_u32(&gw, (uint32_t)(uintptr_t)arg);
  struct eth_addr* ethRet = nullptr;
  const ip4_addr_t* ipRet = nullptr;
  if (etharp_find_addr(nif, &gw, &ethRet, &ipRet) >= 0) s_gwSeen = millis();
  etharp_request(nif, &gw);
}

static void startAp(const char* reason) {
  if (s_apStarted) return;
  s_apStarted = true;
  strncpy(s_apReason, reason, sizeof(s_apReason) - 1);
  WiFi.mode(WIFI_AP);
  uint8_t mac[6] = {0};
  esp_efuse_mac_get_default(mac);
  snprintf(s_apSsid, sizeof(s_apSsid), "%s-%02X%02X", NET_HOSTNAME, mac[4], mac[5]);
  WiFi.softAPConfig(AP_IP, AP_IP, IPAddress(255, 255, 255, 0));
  const char* pass = strlen(g_cfg.apPass) >= 8 ? g_cfg.apPass : nullptr;
  bool ok = WiFi.softAP(s_apSsid, pass);
  dlog("[ap] %s (%s) ssid=%s pass=%s ip=%s", ok ? "started" : "FAILED", reason, s_apSsid, pass ? "yes" : "open",
       AP_IP.toString().c_str());
}

static void stopAp() {
  if (!s_apStarted) return;
  WiFi.softAPdisconnect(false);
  WiFi.mode(WIFI_OFF);
  s_apStarted = false;
  s_apReason[0] = 0;
  dlog("[ap] stopped, network is fine");
}

void netApplyTime() {
  setenv("TZ", g_cfg.tz, 1);
  tzset();
  if (strlen(g_cfg.ntp) && netIsUp()) {
    configTzTime(g_cfg.tz, g_cfg.ntp);
    s_ntpStarted = true;
  }
}

bool netBegin() {
  setenv("TZ", g_cfg.tz, 1);
  tzset();
  WiFi.onEvent(onNetEvent);
  s_bootAt = s_lastGoodNet = s_lastHttp = millis();
#if HEAL_JUMPER_PIN >= 0
  pinMode(HEAL_JUMPER_PIN, INPUT_PULLUP);
#endif

  dlog("[eth] init phy_addr=%d power=%d mdc=%d mdio=%d", NET_ETH_PHY_ADDR, NET_ETH_PHY_POWER, NET_ETH_MDC,
       NET_ETH_MDIO);
  if (ETH.begin(NET_ETH_PHY_ADDR, NET_ETH_PHY_POWER, NET_ETH_MDC, NET_ETH_MDIO, ETH_PHY_LAN8720, NET_ETH_CLK_MODE)) {
    s_ethStarted = true;
    IPAddress ip, gw, mask, dns;
    if (!g_cfg.ethDhcp && ip.fromString(g_cfg.ethIp)) {
      gw.fromString(g_cfg.ethGw);
      if (!mask.fromString(g_cfg.ethMask)) mask = IPAddress(255, 255, 255, 0);
      if (!dns.fromString(g_cfg.ethDns)) dns = gw;
      ETH.config(ip, gw, mask, dns);
      dlog("[eth] static %s/%s gw %s", ip.toString().c_str(), mask.toString().c_str(), gw.toString().c_str());
    } else {
      dlog("[eth] dhcp");
    }
    uint32_t t0 = millis();
    while (!s_ethLink && millis() - t0 < 5000) delay(50);
    if (!s_ethLink) dlog("[eth] no link yet (cable?)");
  } else {
    dlog("[eth] PHY not detected, check NET_ETH_* in config.h");
  }
  if (g_cfg.apMode == AP_ALWAYS) startAp("apmode=always");
  return s_ethStarted;
}

void netLoop() {
  uint32_t now = millis();
  if (now - s_lastEval < 1000) return;
  s_lastEval = now;

  bool hasIp = ethHasIp();
  IPAddress gw = hasIp ? ETH.gatewayIP() : IPAddress();
  bool gwSet = hasIp && (uint32_t)gw != 0 && gw != ETH.localIP();

  if (gwSet && now - s_gwProbeAt >= GW_PROBE_MS) {
    s_gwProbeAt = now;
    tcpip_callback(arpProbeCb, (void*)(uintptr_t)(uint32_t)gw);
  }
  bool gwOk = !gwSet || (s_gwSeen && now - s_gwSeen < GW_OK_WINDOW_MS) || now - s_bootAt < GW_OK_WINDOW_MS;
  bool httpOk = now - s_lastHttp < HTTP_OK_WINDOW_MS;
  bool healthy = hasIp && (gwOk || httpOk);

  if (healthy != s_healthy) {
    s_healthy = healthy;
    if (healthy) dlog("[net] ethernet healthy");
    else
      dlog("[net] ethernet UNHEALTHY: link=%d ip=%s gw=%s arp_reply=%s", (int)s_ethLink,
           ETH.localIP().toString().c_str(), gw.toString().c_str(),
           s_gwSeen ? String((now - s_gwSeen) / 1000).c_str() : "never");
  }
  if (healthy) {
    s_lastGoodNet = now;
    s_unhealthySince = 0;
  } else if (!s_unhealthySince) {
    s_unhealthySince = now;
  }

  if (hasIp && !s_ntpStarted && strlen(g_cfg.ntp)) {
    configTzTime(g_cfg.tz, g_cfg.ntp);
    s_ntpStarted = true;
  }

  // Новые сетевые настройки подтверждаются и тем, что шлюз отвечает на них.
  if (settingsNetPending() && gwSet && s_gwSeen && now - s_bootAt > PENDING_CONFIRM_BY_GW_MS &&
      now - s_gwSeen < GW_OK_WINDOW_MS) {
    dlog("[net] gateway %s answers on new settings, confirming them", gw.toString().c_str());
    settingsNetCommit();
  }

  // Сервисная точка доступа.
  const char* apWhy = nullptr;
  if (g_cfg.apMode == AP_ALWAYS) apWhy = "apmode=always";
  else if (g_cfg.apMode == AP_FALLBACK) {
    if (settingsNetPending()) apWhy = "network change pending";
    else if (!healthy && now - s_lastGoodNet > AP_FALLBACK_MS) apWhy = "ethernet unhealthy";
    else if (now - s_lastHttp > AP_IDLE_MS) apWhy = "no http requests for 2 h";
  }
  if (apWhy && !s_apStarted) startAp(apWhy);
  else if (!apWhy && s_apStarted) stopAp();

  // Самовосстановление.
#if HEAL_JUMPER_PIN >= 0
  bool jumper = digitalRead(HEAL_JUMPER_PIN) == LOW;
#else
  bool jumper = false;
#endif
  if (jumper != s_jumper) {
    s_jumper = jumper;
    dlog("[heal] jumper GPIO%d %s", HEAL_JUMPER_PIN, jumper ? "installed" : "removed");
  }
  bool healOn = g_cfg.heal == HEAL_ALWAYS || (g_cfg.heal == HEAL_JUMPER && jumper);
  if (healOn && s_unhealthySince && now - s_unhealthySince > HEAL_AFTER_MS) {
    if (!g_cfg.ethDhcp) {
      dlog("[heal] ethernet unhealthy for %lu min: switching to DHCP and rebooting",
           (unsigned long)((now - s_unhealthySince) / 60000));
      g_cfg.ethDhcp = 1;
      settingsSave();
      delay(300);
      ESP.restart();
    } else {
      static bool said = false;
      if (!said) {
        said = true;
        dlog("[heal] ethernet unhealthy for %lu min, already DHCP; only the access point can help",
             (unsigned long)((now - s_unhealthySince) / 60000));
      }
    }
  }
}

bool netIsUp() { return ethHasIp(); }
bool netHealthy() { return s_healthy; }

String netIp() {
  if (ethHasIp()) return ETH.localIP().toString();
  if (s_apStarted) return AP_IP.toString();
  return "0.0.0.0";
}

String netMac() { return s_ethStarted ? ETH.macAddress() : WiFi.macAddress(); }

const char* netModeName() {
  if (ethHasIp()) return "ethernet";
  if (s_apStarted) return "ap";
  return "none";
}

bool netViaAp(IPAddress localAddr) { return s_apStarted && localAddr == AP_IP; }

void netNoteHttpAccess() { s_lastHttp = millis(); }

static const char* b2s(bool v) { return v ? "true" : "false"; }

void netStatusJson(String& out) {
  uint32_t now = millis();
  out += "{\"mode\":\"";
  out += netModeName();
  out += "\",\"ip\":\"";
  out += netIp();
  out += "\",\"mac\":\"";
  out += netMac();
  out += "\",\"up\":";
  out += b2s(netIsUp());
  out += ",\"healthy\":";
  out += b2s(s_healthy);
  out += ",\"eth\":{\"started\":";
  out += b2s(s_ethStarted);
  out += ",\"link\":";
  out += b2s(s_ethLink);
  out += ",\"dhcp\":";
  out += b2s(g_cfg.ethDhcp);
  out += ",\"ip\":\"";
  out += s_ethStarted ? ETH.localIP().toString() : String("");
  out += "\",\"gw\":\"";
  out += s_ethStarted ? ETH.gatewayIP().toString() : String("");
  out += "\",\"speed\":";
  out += (unsigned)(s_ethStarted && s_ethLink ? ETH.linkSpeed() : 0);
  out += ",\"gw_seen_s\":";
  out += s_gwSeen ? (long)((now - s_gwSeen) / 1000) : -1L;
  out += ",\"unhealthy_s\":";
  out += (unsigned long)(s_unhealthySince ? (now - s_unhealthySince) / 1000 : 0);
  out += "},\"ap\":{\"on\":";
  out += b2s(s_apStarted);
  out += ",\"reason\":\"";
  out += s_apReason;
  out += "\",\"ssid\":\"";
  out += s_apSsid;
  out += "\",\"ip\":\"";
  out += AP_IP.toString();
  out += "\",\"clients\":";
  out += (unsigned)(s_apStarted ? WiFi.softAPgetStationNum() : 0);
  out += "},\"heal\":{\"jumper\":";
  out += b2s(s_jumper);
  out += ",\"enabled\":";
  out += b2s(g_cfg.heal == HEAL_ALWAYS || (g_cfg.heal == HEAL_JUMPER && s_jumper));
  out += ",\"after_min\":";
  out += (unsigned long)HEAL_AFTER_MINUTES;
  out += "}}";
}

bool netTimeValid() { return time(nullptr) > 1700000000; }

String netTimeIso() {
  time_t now = time(nullptr);
  char buf[32];
  if (now < 1700000000) {
    snprintf(buf, sizeof(buf), "uptime_%lu", (unsigned long)(millis() / 1000));
    return String(buf);
  }
  struct tm t;
  localtime_r(&now, &t);
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &t);
  return String(buf);
}

void netSetTime(uint32_t epoch) {
  struct timeval tv = {(time_t)epoch, 0};
  settimeofday(&tv, nullptr);
}
