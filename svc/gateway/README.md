# Gateway

Raspberry Pi MQTT broker, BLE pairing API, and isolated sensor Wi-Fi AP for
Breathing House. Sensors connect **only** to the Pi's private 2.4 GHz AP
(`wlan0`) and publish to Mosquitto on `10.42.0.1:1883`. The Pi talks to the
server/cluster over Ethernet (`eth0`), where `sensors-data-collector` consumes
the MQTT topics and forwards them to Kafka.

```text
svc/gateway/
  README.md
  app/                         Python heartbeat + pairing HTTP process
    heartbeat.py
    pairing.py
    pairing_ble.py
    requirements.txt
    test_pairing.py
  setup/                       Pi + server install scripts
    configure-from-server.sh   run on the microservice host
    setup-pi-mqtt.sh           install + bind Mosquitto on 1883
    setup-pi-firewall.sh       iptables MAC allowlist on 1883
    setup-pi-ap.sh             isolated 2.4 GHz sensor AP on wlan0
    setup-pi-app.sh            install systemd unit breathing-house-gateway
    allow-mqtt-mac.sh          sudo helper called on POST /admit
```

## MQTT topics

| Topic | Publisher | MQTT payload | Kafka topic |
| :---- | :-------- | :----------- | :---------- |
| `home/sensors/room` | room sensors | `sensorId`, `temperature`, `light` | `sensor-data` (schema v2) |
| `home/sensors/air` | air sensors | `sensorId`, `temperature`, `humidity`, `co2` | `sensor-data` (schema v2) |
| `home/sensors/opening` | opening sensors | `sensorId`, `state` | `event-data` (schema v2) |
| `home/sensors/presence` | presence sensors | `sensorId`, `presence` | `event-data` (schema v2) |
| `home/gateway/status` | this gateway | `{"status":"ONLINE"}` | `status-data` (schema v1) |

Mosquitto listens on TCP **1883** on all interfaces, anonymous (same as CI).
`setup-pi-mqtt.sh` writes that to `/etc/mosquitto/conf.d/breathing-house.conf`.
`setup-pi-firewall.sh` restricts TCP **1883** via iptables chain `BH-MQTT` to
localhost plus allowlisted MAC addresses.

## Heartbeat

`app/heartbeat.py` publishes `{"status":"ONLINE"}` to `home/gateway/status`
every 10s (QoS 1). The collector wraps it as a schema-v1 STATUS envelope
(`roomId` = `gateway`) on Kafka `status-data`.

`home-api` treats the gateway as online when the newest heartbeat for
`SENSOR_GATEWAY_ID` (`gateway`) has `received_at` within
`SENSOR_GATEWAY_HEARTBEAT_TIMEOUT` (default 30s). The `status` string is
diagnostic only.

```bash
curl http://home-api.local/api/v1/sensor-gateway/status
# {"online":true}
```

On the Pi the app is installed at `/opt/breathing-house/gateway` and run by
systemd unit `breathing-house-gateway`. Logs go to the journal:

```bash
journalctl -u breathing-house-gateway -f
journalctl -u breathing-house-gateway -n 50 --no-pager
systemctl status breathing-house-gateway
```

Environment knobs (defaults): `MQTT_HOST=127.0.0.1`, `MQTT_PORT=1883`,
`HEARTBEAT_INTERVAL=10`, `MQTT_TOPIC`, `MQTT_QOS`, `GATEWAY_STATUS`,
`HTTP_HOST=0.0.0.0`, `HTTP_PORT=8090`, `SCAN_WINDOW=60`, plus optional
`/etc/breathing-house/sensor-ap.env` (`SENSOR_WIFI_SSID`, `SENSOR_WIFI_PASS`,
`SENSOR_MQTT_BROKER`).

## Pairing HTTP & BLE GATT contract

The same process listens on TCP **8090**. The browser calls the Pi on the LAN
(CORS is open). Press Pair on the sensor (blue LED blinks), then Scan.

`POST /scan` listens for BLE advertisements of service
`f0b10000-4e00-40b1-8000-00805f9b34fb`. Service data is UTF-8 `TYPE:sensorId`
(`AIR`, `ROOM`, `OPENING`, `PRESENCE`). After the window ends the last list is
kept (`state: complete`) until the next scan.

During `POST /admit`, the gateway stops any active BLE scan, connects over
GATT, reads the sensor's Wi-Fi STA MAC, optionally pushes the Pi's private AP
credentials (when `SENSOR_WIFI_SSID` is configured and the board exposes the
provisioning characteristics), writes `1` to admit, and allowlists that MAC on
port `1883`:

| Characteristic UUID | Direction | Value |
| :------------------ | :-------- | :---- |
| `f0b10001-4e00-40b1-8000-00805f9b34fb` | READ | JSON `{"sensorId","type","wifiMac"}` |
| `f0b10002-4e00-40b1-8000-00805f9b34fb` | WRITE (optional) | Pi sensor AP SSID (UTF-8) |
| `f0b10003-4e00-40b1-8000-00805f9b34fb` | WRITE (optional) | Pi sensor AP WPA2 password (UTF-8) |
| `f0b10004-4e00-40b1-8000-00805f9b34fb` | WRITE (optional) | MQTT broker `host:port` (e.g. `10.42.0.1:1883`) |
| `f0b10005-4e00-40b1-8000-00805f9b34fb` | WRITE | `"1"` when the user admits the board |

| Method | Path | Body | Result |
| :----- | :--- | :--- | :----- |
| `POST` | `/scan` | none | start a 60s BLE window |
| `GET` | `/candidates` | none | devices currently / last seen in pairing |
| `POST` | `/admit` | `{"sensorId":"air-0f2c"}` | provision + admit + allow MAC; `{sensorId, state, wifiMac}` |

```bash
curl -sS -X POST http://10.10.0.2:8090/scan
curl -sS http://10.10.0.2:8090/candidates
curl -sS -X POST http://10.10.0.2:8090/admit \
  -H 'Content-Type: application/json' \
  -d '{"sensorId":"air-0f2c"}'
```

## Isolated sensor Wi-Fi AP (`wlan0`) & Ethernet (`eth0`)

The gateway is designed to stay connected to your LAN / server via **Ethernet
(`eth0`)**, leaving **`wlan0`** dedicated to an isolated 2.4 GHz sensor network:

- `setup-pi-ap.sh` unmanages `wlan0` in NetworkManager / `dhcpcd`, assigns
  static `10.42.0.1/24` via `bh-sensor-ap-net.service`, runs `hostapd` (2.4 GHz
  channel 6, WPA2-PSK, `ap_isolate=1`, SSID `BreathingHouse-Sensors`) and
  DHCP-only `dnsmasq` (`10.42.0.10–10.42.0.200`, `port=0`, no default gateway
  or DNS pushed).
- No IP forwarding or NAT is enabled between `wlan0` and `eth0`, so sensors can
  only talk to `10.42.0.1` on the Pi and never reach your home Wi-Fi or internet.
- A random 24-character WPA2 passphrase is generated on first run and persisted
  in `/etc/breathing-house/sensor-ap.env` (reused on subsequent runs so paired
  sensors stay connected). `breathing-house-gateway.service` loads this file
  automatically via `EnvironmentFile=-/etc/breathing-house/sensor-ap.env`.
- Safety guard: `setup-pi-ap.sh` refuses to run unless another interface
  (e.g. `eth0`) already has an IPv4 address (`FORCE_AP=1` to override).

### Connecting the Pi over Ethernet

**Option A — Router LAN port (DHCP):** plug the Pi's `eth0` into a router LAN
port. It will receive a LAN IP automatically and stay reachable as
`breathinghouse.local`.

**Option B — Direct Ethernet cable to your PC (offline static link):** if the
Pi is plugged directly into a PC Ethernet port (no router/ICS):

1. On the Pi (while still on Wi-Fi so `apt-get`/`pip` have internet for initial
   install):
   ```bash
   sudo nmcli connection modify "Wired connection 1" \
     ipv4.method manual ipv4.addresses 10.10.0.2/24 connection.autoconnect yes
   sudo nmcli connection up "Wired connection 1"
   ```
2. On Windows (`Win + R` → `ncpa.cpl`), set IPv4 on the connected Ethernet
   adapter to static IP `10.10.0.1`, subnet mask `255.255.255.0` (leave gateway
   and DNS blank), and get its MAC with `getmac /v /fo list`.
3. Run `configure-from-server.sh` over `PI_HOST=10.10.0.2` (see below). It runs
   `setup-pi-app.sh` before `setup-pi-ap.sh` so packages finish installing
   before `wlan0` switches from house Wi-Fi to the isolated sensor AP.

## Setup from the server

Optional one-time hostname setup on the Pi (for router-LAN `.local` discovery):

```bash
sudo hostnamectl set-hostname breathinghouse
# /etc/hosts: 127.0.1.1	breathinghouse
sudo systemctl restart avahi-daemon
```

From the **repository root** on the machine that runs the microservices:

```bash
PI_HOST=10.10.0.2 PI_USER=kochansk SERVER_MAC=<server-eth-mac> \
  ./svc/gateway/setup/configure-from-server.sh
```

`PI_HOST` defaults to `breathinghouse.local`. Extra MAC arguments (sensors)
can also go in `setup/mqtt-firewall.allow`, one MAC per line.

The orchestrator:

1. Resolves `*.local` via Windows DNS when run from WSL
2. Unlocks `~/.ssh/id_ed25519_windows` (or `PI_SSH_IDENTITY`) with `ssh-add`
3. Copies `setup/*.sh` and `app/` to the Pi
4. Runs, in order:
   - `setup-pi-mqtt.sh` (Mosquitto LAN listener on 1883)
   - `setup-pi-firewall.sh` (localhost + listed MACs on 1883)
   - `setup-pi-app.sh` (gateway venv + `breathing-house-gateway` systemd unit)
   - `setup-pi-ap.sh` (isolated `wlan0` sensor AP + restarts gateway to load `/etc/breathing-house/sensor-ap.env`)
5. Probes `PI_HOST:1883`

SSH needs key auth. `sudo` prompts for the Pi user password once. Optional
passwordless sudo on the Pi:

```bash
echo 'kochansk ALL=(ALL) NOPASSWD:ALL' | sudo tee /etc/sudoers.d/kochansk
sudo chmod 440 /etc/sudoers.d/kochansk
```

### WSL

WSL cannot resolve `*.local` itself and its NIC MAC (`00:15:5d:…`) is not what
the Pi sees. The orchestrator looks up `.local` IPv4 with Windows
(`Resolve-DnsName`). Set `SERVER_MAC` to the Windows Ethernet (or Wi-Fi)
adapter MAC (`getmac /v /fo list`). Copy the Windows OpenSSH key to
`~/.ssh/id_ed25519_windows` if it is not already there.

### Knobs

| Variable | Default | Meaning |
| :------- | :------ | :------ |
| `PI_HOST` | `breathinghouse.local` | Pi hostname or Ethernet IPv4 (e.g. `10.10.0.2`) |
| `PI_USER` | `pi` | SSH / service user on the Pi |
| `SERVER_MAC` | auto-detect | MAC the Pi should allow on 1883 |
| `PI_SSH_IDENTITY` | `~/.ssh/id_ed25519_windows` if present | SSH private key |
| `MQTT_PORT` | `1883` | Broker port used for the probe |
| `AP_SSID` | `BreathingHouse-Sensors` | Sensor AP SSID (`setup-pi-ap.sh`) |
| `AP_PASSWORD` | auto-generated (persisted) | Sensor AP WPA2 passphrase (`setup-pi-ap.sh`) |
| `AP_COUNTRY` | `PL` | Wi-Fi regulatory country code (`setup-pi-ap.sh`) |
| `AP_CHANNEL` | `6` | 2.4 GHz channel (`setup-pi-ap.sh`) |
| `AP_IP` | `10.42.0.1` | Pi static IP on `wlan0` (`setup-pi-ap.sh`) |

### Scripts on the Pi only

```bash
sudo ./svc/gateway/setup/setup-pi-mqtt.sh
sudo ./svc/gateway/setup/setup-pi-firewall.sh aa:bb:cc:dd:ee:ff
sudo ./svc/gateway/setup/setup-pi-app.sh ./svc/gateway/app "$USER"
sudo ./svc/gateway/setup/setup-pi-ap.sh "$USER"
```

`setup-pi-app.sh` always reinstalls: stops the unit, deletes
`/opt/breathing-house/gateway`, recreates the venv, enables the service.

## Point the collector at the Pi

From WSL use the Pi's IPv4 (e.g. `10.10.0.2` over direct Ethernet, or the
router LAN IP from `ping -4 breathinghouse.local`), not `.local` (pods will not
resolve mDNS):

```bash
MQTT_MODE=external MQTT_BROKER_IP=10.10.0.2 MQTT_BROKER_PORT=1883 \
  SKIP_HOSTS=1 ./scripts/setup-desktop.sh
```

Or update only `sensors-data-collector`:

```bash
helm upgrade --install sensors-data-collector deploy/helm/sensors-data-collector \
  --set env.MQTT_BROKER_IP=10.10.0.2 \
  --set env.MQTT_BROKER_PORT_NUMBER=1883
```

Publish a test air reading from the host (not from a pod):

```bash
./scripts/publish-sensor-event.sh air --sensor-id air-1 --host 10.10.0.2 --count 1
```

### Windows air-sensor simulator

To exercise Scan → Add → live air data from a PC without hardware, run
**Windows Python** (not WSL) on a laptop next to the Pi:

```bat
py -3 -m pip install -r scripts\requirements-air-sensor-windows.txt
py -3 scripts\simulate-air-sensor-windows.py --broker <pi-ipv4> --wifi-mac 9C:C7:D3:E3:8E:CC
```

`--wifi-mac` must be the Windows NIC the Pi allows (`SERVER_MAC` / `getmac`).
If the laptop radio cannot host a connectable GATT server, the script falls
back to a BLE beacon (`AIR:<id>:<mac>`). `--alarm` publishes CO2 in 1550–1950
so the default `high-co2` rule (1500 ppm for 5 minutes) can fire. `--skip-ble`
publishes MQTT only.
