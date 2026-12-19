// Пробник Ethernet для плат ESP32 + LAN8720 с неизвестной разводкой.
// Перебирает типовые варианты ETH.begin(): на каждом ждёт PHY -> линк -> DHCP.
// Неудачный вариант -> следующий через программный перезапуск (индекс в RTC-памяти).
// Успех -> печатает вариант, MAC, IP и остаётся в нём.

#include <Arduino.h>
#include <WiFi.h>
#include <ETH.h>
#include <esp_system.h>

struct Variant {
  const char* name;
  uint8_t addr;
  int power;
  int mdc;
  int mdio;
  eth_clock_mode_t clk;
};

static const Variant VARIANTS[] = {
    {"addr=0 power=-1 clk=GPIO17_OUT", 0, -1, 23, 18, ETH_CLOCK_GPIO17_OUT},
    {"addr=1 power=-1 clk=GPIO17_OUT", 1, -1, 23, 18, ETH_CLOCK_GPIO17_OUT},
    {"addr=0 power=5  clk=GPIO17_OUT (LILYGO T-Internet-POE)", 0, 5, 23, 18, ETH_CLOCK_GPIO17_OUT},
    {"addr=1 power=5  clk=GPIO17_OUT", 1, 5, 23, 18, ETH_CLOCK_GPIO17_OUT},
    {"addr=0 power=-1 clk=GPIO0_IN", 0, -1, 23, 18, ETH_CLOCK_GPIO0_IN},
    {"addr=1 power=-1 clk=GPIO0_IN", 1, -1, 23, 18, ETH_CLOCK_GPIO0_IN},
    {"addr=1 power=16 clk=GPIO0_IN (WT32-ETH01)", 1, 16, 23, 18, ETH_CLOCK_GPIO0_IN},
    {"addr=0 power=12 clk=GPIO17_OUT (Olimex ESP32-POE)", 0, 12, 23, 18, ETH_CLOCK_GPIO17_OUT},
};
static const int N_VARIANTS = sizeof(VARIANTS) / sizeof(VARIANTS[0]);

RTC_DATA_ATTR int g_variant = 0;
RTC_DATA_ATTR int g_found = -1;

static volatile bool g_linkUp = false;
static volatile bool g_gotIp = false;

static void onEvent(arduino_event_id_t ev) {
  switch (ev) {
    case ARDUINO_EVENT_ETH_START:
      Serial.println("[eth] start");
      ETH.setHostname("esp32-barrier");
      break;
    case ARDUINO_EVENT_ETH_CONNECTED:
      Serial.println("[eth] link UP");
      g_linkUp = true;
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      Serial.printf("[eth] IP %s  mask %s  gw %s  dns %s  %uMbps %s\n", ETH.localIP().toString().c_str(),
                    ETH.subnetMask().toString().c_str(), ETH.gatewayIP().toString().c_str(),
                    ETH.dnsIP().toString().c_str(), (unsigned)ETH.linkSpeed(),
                    ETH.fullDuplex() ? "full-duplex" : "half-duplex");
      g_gotIp = true;
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
      Serial.println("[eth] link DOWN");
      g_linkUp = false;
      break;
    case ARDUINO_EVENT_ETH_STOP:
      Serial.println("[eth] stop");
      break;
    default:
      break;
  }
}

static void nextVariant(const char* why) {
  Serial.printf("[probe] variant %d failed: %s\n", g_variant, why);
  g_variant++;
  if (g_variant >= N_VARIANTS) {
    Serial.println("[probe] all variants failed. Check cable/hub link LED, then power-cycle to retry.");
    g_variant = 0;
    while (true) delay(1000);
  }
  Serial.println("[probe] restarting for next variant...");
  Serial.flush();
  delay(300);
  ESP.restart();
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("=== ESP32 LAN8720 Ethernet probe ===");

  esp_reset_reason_t rr = esp_reset_reason();
  if (rr == ESP_RST_POWERON || rr == ESP_RST_BROWNOUT) {
    g_variant = 0;
    g_found = -1;
  }
  if (g_found >= 0) g_variant = g_found;
  if (g_variant < 0 || g_variant >= N_VARIANTS) g_variant = 0;

  const Variant& v = VARIANTS[g_variant];
  Serial.printf("[probe] reset_reason=%d  trying variant %d/%d: %s\n", (int)rr, g_variant + 1, N_VARIANTS,
                v.name);

  WiFi.onEvent(onEvent);
  bool ok = ETH.begin(v.addr, v.power, v.mdc, v.mdio, ETH_PHY_LAN8720, v.clk);
  if (!ok) nextVariant("PHY not detected (ETH.begin=false)");
  Serial.printf("[probe] PHY detected, MAC %s, waiting for link...\n", ETH.macAddress().c_str());

  uint32_t t0 = millis();
  while (!g_linkUp && millis() - t0 < 8000) delay(50);
  if (!g_linkUp) nextVariant("no link within 8 s (cable plugged?)");

  // Прямой линк с ноутбуком: DHCP нет, через 3 с ставим статический адрес.
  t0 = millis();
  while (!g_gotIp && millis() - t0 < 3000) delay(50);
  if (!g_gotIp) {
    IPAddress ip(192, 168, 55, 200), gw(192, 168, 55, 110), mask(255, 255, 255, 0);
    ETH.config(ip, gw, mask, gw);
    Serial.printf("[probe] no DHCP, static IP %s set. Ping it from the laptop.\n", ETH.localIP().toString().c_str());
  }

  g_found = g_variant;
  Serial.println();
  Serial.println("================ RESULT ================");
  Serial.printf("ETH.begin(%u, %d, %d, %d, ETH_PHY_LAN8720, %s)\n", v.addr, v.power, v.mdc, v.mdio,
                v.clk == ETH_CLOCK_GPIO17_OUT ? "ETH_CLOCK_GPIO17_OUT"
                : v.clk == ETH_CLOCK_GPIO0_IN ? "ETH_CLOCK_GPIO0_IN"
                                              : "other");
  Serial.printf("MAC %s  IP %s\n", ETH.macAddress().c_str(), ETH.localIP().toString().c_str());
  Serial.println("========================================");
}

void loop() {
  static uint32_t last = 0;
  if (millis() - last > 5000) {
    last = millis();
    Serial.printf("[eth] link=%s ip=%s speed=%uMbps\n", ETH.linkUp() ? "up" : "down",
                  ETH.localIP().toString().c_str(), (unsigned)ETH.linkSpeed());
  }
}
