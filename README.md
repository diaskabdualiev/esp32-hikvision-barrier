# ESP32 ↔ Hikvision DS-TMG320 barrier: BLE bridge with a web UI

[Русская версия](README.ru.md)

ESP32 firmware that talks to a **Hikvision DS-TMG320** barrier gate over the same Bluetooth LE
protocol the official *Barrier* phone app uses, and exposes it over **Ethernet**: a web page with
status and controls, a JSON API, open/close events with a webhook, a debug log with raw BLE frames,
and over-the-air updates. It is built for unattended remote installations: settings live in NVS,
network changes roll back automatically if the gateway stops answering, and a service Wi‑Fi access
point comes up when the network is lost.

The BLE protocol was reverse-engineered from the Barrier app (v1.0.2) and verified on a real
barrier. See [`esp32-barrier-ble/PROTOCOL.md`](esp32-barrier-ble/PROTOCOL.md) (in Russian, mostly
hex tables).

> Unofficial project, not affiliated with or endorsed by Hikvision. Use at your own risk; a barrier
> arm can hurt people and vehicles. Every command from the web UI requires an explicit confirmation.

## Features

- Auto-discovery of the barrier by BLE service `0x5443`, login with the app password
  (SHA-256 challenge, old 6-digit and new up-to-16-char password types).
- Lockout protection: checks remaining login attempts before sending a password, and pauses for
  15 minutes after a wrong one instead of burning attempts.
- Status polling (position, error, inputs, remote count, car and lift counters) and events on change.
- Commands: open / close / stop / lock / unlock, controller log readout, RTC sync, raw opcode access.
- Web UI with session login, settings, live debug log; JSON API and Basic Auth for scripts.
- Ethernet (LAN8720) with static IP or DHCP; ARP gateway health check; network change confirmation
  with automatic rollback; self-heal to DHCP after 24 h of a dead link (jumper-enabled).
- OTA with two slots, boot confirmation and automatic rollback after crashes.

## Hardware

- ESP32-WROOM-32 + LAN8720A board (5 V). Wi‑Fi is used only as a service access point.
- PHY pinout for the tested board is in `config.h`. For another board run the built-in probe:
  `pio run -e eth-probe -t upload && pio device monitor`.
- Optional fallback without BLE: read the barrier's dry-contact limit switches on GPIO 16/32
  (`USE_LIMIT_GPIO 1`). Never connect GPIO to 12/24 V terminals.

## Build and flash

```bash
cd esp32-barrier-ble
# 1. edit config.h: BARRIER_PASSWORD, AP_PASSWORD, network defaults
pio run -t upload        # serial port is set in platformio.ini
pio device monitor
```

Later updates go over the network:

```bash
pio run && curl -F "firmware=@.pio/build/esp32dev/firmware.bin" http://<ip>/update
```

`config.h` holds only defaults. Working settings are stored in NVS and changed from the web page
or over serial (`set <key> <value>`, `help` lists keys).

## API (short)

| method | path | purpose |
|---|---|---|
| GET | `/api/status` | full state: BLE, barrier status, network, config, events |
| POST | `/api/cmd?c=open\|close\|stop\|lock\|unlock` | command (409 if BLE is not ready) |
| GET | `/api/logs?n=20` | barrier controller log |
| GET/POST | `/api/settings` | read / change settings |
| POST | `/api/raw` `op=11&data=00` | send any opcode, get hex reply |
| POST | `/update` | firmware upload |

Full API, serial commands and limitations are in [README.ru.md](README.ru.md).

## License

MIT, see [LICENSE](LICENSE). The Hikvision app and manuals are not included.
