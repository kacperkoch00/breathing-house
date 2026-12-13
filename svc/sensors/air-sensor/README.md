# Air Sensor

ESP-IDF C firmware for the Waveshare ESP32-C3-Zero. Reads temperature and
humidity from a DHT11 plus air quality / eCO2 from an ENS160, pairs with the
Raspberry Pi gateway over BLE, joins the gateway's isolated 2.4 GHz sensor AP,
and publishes readings to `home/sensors/air` over MQTT.

```text
svc/sensors/air-sensor/
  platformio.ini             PlatformIO env (ESP-IDF, 1500K app partition)
  CMakeLists.txt             ESP-IDF project
  sdkconfig.defaults         USB-Serial-JTAG console, tickless light sleep, NimBLE
  boards/                    Waveshare ESP32-C3-Zero board definition
  src/
    main.c                   app_main: LED, button, DHT11, ENS160, USB/battery loops
    pairing.h / pairing.c    NimBLE GATT server + NVS credential storage (`bh_cfg`)
    mqtt_pub.h / mqtt_pub.c  Wi-Fi STA + QoS 1 MQTT publisher (`home/sensors/air`)
    CMakeLists.txt
    idf_component.yml        espressif/led_strip, espressif/mqtt
```

## Wiring

| Peripheral | GPIO | Notes |
| :--------- | :--- | :---- |
| Onboard WS2812 RGB LED | `GPIO10` | Off normally; blinks blue at 1 Hz during BLE pairing |
| DHT11 data | `GPIO4` | 4.7 kΩ–10 kΩ pull-up to `3V3` |
| Pair button | `GPIO5` | Active-low to `GND` (internal pull-up enabled, wakes from light sleep) |
| ENS160 `SDA` | `GPIO6` | I2C (`100 kHz`, address `0x53`, 3.3 V) |
| ENS160 `SCL` | `GPIO7` | I2C (`100 kHz`, address `0x53`, 3.3 V) |

ENS160 `validity=2` (initial startup) on a brand-new chip can last up to an
hour before settling to `validity=0` (normal).

## Pairing and MQTT flow

Sensors never connect to your home Wi-Fi. Instead, the Raspberry Pi gateway
hosts an isolated 2.4 GHz AP (`BreathingHouse-Sensors`, `10.42.0.1/24`, no
routing to LAN/internet) and pushes its credentials over BLE during admit:

1. Press the **GPIO5** button on the board. Wi-Fi/MQTT stops, sensor sampling
   pauses, and the board enters BLE pairing mode for **60 seconds** (blue LED
   blinks 500 ms on / 500 ms off; consecutive button presses are ignored).
2. Advertised service UUID is `f0b10000-4e00-40b1-8000-00805f9b34fb` with
   local name `air-<mac-suffix>` (derived from the factory Wi-Fi STA MAC) and
   scan-response service data `AIR:air-<mac-suffix>`.
3. Trigger **Scan** then **Add** on the dashboard (or `POST /scan` +
   `POST /admit` on the Pi's `:8090` API). The gateway:
   - reads `CHAR_INFO` (`f0b10001-...`) → `{"sensorId","type","wifiMac"}`
   - writes `CHAR_WIFI_SSID` (`f0b10002-...`), `CHAR_WIFI_PASS` (`f0b10003-...`),
     and `CHAR_BROKER` (`f0b10004-...`, e.g. `10.42.0.1:1883`)
   - writes `"1"` to `CHAR_ADMIT` (`f0b10005-...`) and allowlists the board's
     Wi-Fi MAC on Pi port `1883`.
4. The ESP32 saves `{paired, ssid, pass, broker}` to NVS (`bh_cfg`), turns off
   the blue LED, shuts down BLE, connects to the Pi's AP (`gw: 0.0.0.0`), and
   publishes QoS 1 JSON to `home/sensors/air`:

   ```json
   {"sensorId":"air-0f2c","temperature":21,"humidity":55,"co2":426}
   ```

Saved credentials survive reboots and power loss. Press GPIO5 again at any time
to re-pair with a new gateway or refreshed AP password.

## Power modes

- **USB mode** (plugged into a PC): keeps ENS160 on, stays connected to the Pi
  AP and MQTT broker, and samples/publishes every **2 s**. Tap RESET after
  plugging in USB if needed (the board holds a 5 s wake lock at boot so USB
  can enumerate).
- **Battery mode** (no USB host): every **5 minutes** reads the DHT11 and
  publishes temperature and humidity only (ENS160 stays in deep sleep, so the
  JSON has no `co2`). Once an **hour** it also wakes ENS160, feeds DHT11
  compensation, waits for warm-up (up to 5 min), samples eCO₂, puts ENS160
  back into deep sleep, and publishes temperature, humidity, and `co2`.
  Each publish briefly connects Wi-Fi + MQTT (QoS 1, waits for PUBACK), then
  powers Wi-Fi down and returns to light sleep. The first battery wake after
  boot includes air quality.

## Build and flash

Open this folder in Cursor/VS Code with PlatformIO, or run `pio` from the CLI:

```bash
pio run
pio run -t upload
pio device monitor
```

First build downloads ESP-IDF and managed components (`espressif/led_strip`,
`espressif/mqtt`); that can take a few minutes.

This board uses native USB-Serial/JTAG (no separate USB-UART chip). If Upload
cannot find `/dev/ttyACM0`, put the chip in download mode: hold **BOOT**, plug
in USB-C, release **BOOT**, then upload.

From WSL, attach the USB device from an elevated Windows PowerShell first:

```powershell
usbipd list
usbipd bind --busid <BUSID>
usbipd attach --wsl --busid <BUSID>
```
