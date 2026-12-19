#pragma once

// ================= Шлагбаум =================
// Пароль из приложения Barrier (тот же, что вводите в телефоне).
// Старый тип: 6 цифр. Новый тип: до 16 символов.
#define BARRIER_PASSWORD "000000"   // ЗАМЕНИТЬ на пароль вашего шлагбаума

// Пусто = подключиться к первому шлагбауму с BLE-сервисом 0x5443.
// Можно указать имя Bluetooth или серийник с наклейки.
#define BARRIER_NAME ""

// Как часто спрашивать положение стрелы (мс).
// 400 мс шлагбаум не выдерживает: ответы пропадают и соединение рвётся. Проверено 1000 мс.
#define STATUS_POLL_MS 1000

// ================= Сеть =================
// Всё ниже — значения ПО УМОЛЧАНИЮ. Рабочие настройки лежат в NVS и меняются через веб-страницу
// или Serial (команда set). Разводка PHY и номера GPIO — только здесь.
// Связь только по Ethernet. Wi‑Fi используется исключительно как сервисная точка доступа.

// Разводка PHY LAN8720 (найдена пробником tools/eth_probe для китайской платы с Type-C).
// WT32-ETH01: addr 1, power 16, clk ETH_CLOCK_GPIO0_IN. Olimex ESP32-POE: addr 0, power 12, GPIO17_OUT.
#define NET_ETH_PHY_ADDR  0
#define NET_ETH_PHY_POWER -1
#define NET_ETH_MDC       23
#define NET_ETH_MDIO      18
#define NET_ETH_CLK_MODE  ETH_CLOCK_GPIO17_OUT

// Статический адрес. Пусто в NET_STATIC_IP = DHCP.
// Сейчас: прямой линк с ноутбуком (адаптер 192.168.55.110/24), DHCP там нет.
#define NET_STATIC_IP "192.168.55.200"
#define NET_GATEWAY   "192.168.55.110"
#define NET_NETMASK   "255.255.255.0"
#define NET_DNS       "192.168.55.110"

#define NET_HOSTNAME "esp32-barrier"
#define NTP_SERVER "pool.ntp.org"   // пусто = не синхронизировать
#define TZ_POSIX "UTC-5"            // POSIX-запись: UTC-5 означает UTC+5 (Казахстан)

// Самовосстановление сети: если Ethernet неисправен (нет линка/адреса, шлюз не отвечает по ARP,
// никто не заходит) дольше HEAL_AFTER_HOURS, переключить Ethernet на DHCP и перезагрузиться.
// Разрешение — перемычка HEAL_JUMPER_PIN на GND (настройка heal=jumper) или heal=always.
#define HEAL_JUMPER_PIN 32
#define HEAL_AFTER_HOURS 24

// ================= Веб-интерфейс =================
#define WEB_PORT 80
#define WEB_USER ""   // пусто = без пароля. Иначе HTTP Basic Auth (и на /update).
#define WEB_PASS ""

// Сервисная точка доступа (поднимается, если сеть пропала; см. настройку apmode). Минимум 8 символов.
#define AP_PASSWORD "change-me-please"   // ЗАМЕНИТЬ

// Сброс настроек к config.h: замкнуть этот GPIO на GND и подать питание, держать 3 с. -1 = выключено.
#define FACTORY_RESET_PIN 4

// ================= События =================
// HTTP POST JSON на каждое open/close. Пусто = только Serial и веб.
#define WEBHOOK_URL ""
// Сколько последних событий держать в памяти для веб-страницы.
#define EVENT_LOG_SIZE 40

// ================= Опционально: концевики на GPIO =================
// Только если Rising/Falling Limit — СУХИЕ контакты на GND. Если там 12/24 В — НЕ подключать.
// На Ethernet-плате свободны GPIO 4, 13, 14, 16, 32, 33 (17 занят тактированием PHY).
#define USE_LIMIT_GPIO 0
#define PIN_RISING_LIMIT  16   // открыт: контакт на GND
#define PIN_FALLING_LIMIT 32   // закрыт: контакт на GND
#define PIN_CAMERA_OPEN   -1   // Rising Control камеры, -1 = не использовать
