"""BLE scan + GATT admit for Breathing House pairing.

Firmware in pairing mode must advertise SERVICE_UUID. Service data is UTF-8
`TYPE:sensorId` (TYPE is AIR, ROOM, OPENING, or PRESENCE). When the Pi runs a
private sensor AP (`SENSOR_WIFI_SSID` / `SENSOR_WIFI_PASS` / `SENSOR_MQTT_BROKER`),
admit provisions those settings over GATT before writing admit.

GATT (all under SERVICE_UUID):

    f0b10001  read   JSON {"sensorId","type","wifiMac"}
    f0b10002  write  (optional) sensor AP Wi-Fi SSID (UTF-8)
    f0b10003  write  (optional) sensor AP Wi-Fi password (UTF-8)
    f0b10004  write  (optional) MQTT broker host:port (UTF-8, e.g. 10.42.0.1:1883)
    f0b10005  write  "1" when the user admits the board
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import re
import subprocess
import threading
import time
from typing import Any, Callable

SERVICE_UUID = "f0b10000-4e00-40b1-8000-00805f9b34fb"
CHAR_INFO = "f0b10001-4e00-40b1-8000-00805f9b34fb"
CHAR_WIFI_SSID = "f0b10002-4e00-40b1-8000-00805f9b34fb"
CHAR_WIFI_PASS = "f0b10003-4e00-40b1-8000-00805f9b34fb"
CHAR_BROKER = "f0b10004-4e00-40b1-8000-00805f9b34fb"
CHAR_ADMIT = "f0b10005-4e00-40b1-8000-00805f9b34fb"
# Windows laptop radios often cannot advertise a connectable GATT server.
# The desktop simulator falls back to this manufacturer section.
SIM_COMPANY_ID = 0xFFFF

SENSOR_TYPES = ("AIR", "ROOM", "OPENING", "PRESENCE")
_MAC_RE = re.compile(r"^([0-9A-F]{2}:){5}[0-9A-F]{2}$")

ALLOW_MQTT_MAC = os.environ.get("ALLOW_MQTT_MAC", "/usr/local/sbin/bh-allow-mqtt-mac")
SENSOR_AP_CONTROL = os.environ.get("SENSOR_AP_CONTROL", "/usr/local/sbin/bh-sensor-ap")
ADMIT_TIMEOUT = float(os.environ.get("ADMIT_TIMEOUT", "30"))

log = logging.getLogger("gateway.pairing")

OnCandidate = Callable[[dict[str, Any]], None]
OnError = Callable[[str], None]


class PairingError(Exception):
    def __init__(self, status: int, error: str, message: str):
        super().__init__(message)
        self.status = status
        self.error = error
        self.message = message


def normalize_mac(mac: str) -> str:
    mac = mac.strip().upper().replace("-", ":")
    if len(mac) == 12 and ":" not in mac:
        mac = ":".join(mac[i : i + 2] for i in range(0, 12, 2))
    if not _MAC_RE.fullmatch(mac):
        raise ValueError(f"invalid MAC address: {mac}")
    return mac


def infer_type(sensor_id: str) -> str | None:
    lower = sensor_id.lower()
    for kind in SENSOR_TYPES:
        prefix = kind.lower()
        if lower.startswith(prefix + "-") or lower.startswith(prefix + "_"):
            return kind
    return None


def parse_sim_manufacturer(raw: bytes) -> dict[str, str] | None:
    """`TYPE:sensorId` or `TYPE:sensorId:WIFI_MAC` (MAC with or without colons)."""
    text = raw.decode("utf-8", errors="replace").strip("\x00 ").strip()
    parts = text.split(":")
    if len(parts) < 2:
        return None
    kind = parts[0].strip().upper()
    ident = parts[1].strip()
    if kind not in SENSOR_TYPES or not ident:
        return None
    found = {"sensorId": ident, "type": kind}
    if len(parts) >= 3 and parts[2].strip():
        try:
            found["wifiMac"] = normalize_mac(parts[2])
        except ValueError:
            return None
    return found


def parse_advertisement(
    address: str,
    name: str | None,
    service_uuids: list[str],
    service_data: dict[str, bytes],
    rssi: int | None = None,
) -> dict[str, Any] | None:
    uuids = {str(u).lower() for u in service_uuids}
    data_by_uuid = {str(key).lower(): value for key, value in service_data.items()}
    has_service = SERVICE_UUID in uuids or SERVICE_UUID in data_by_uuid

    sensor_id = None
    sensor_type = None
    raw = data_by_uuid.get(SERVICE_UUID)
    if raw:
        text = raw.decode("utf-8", errors="replace").strip()
        if ":" in text:
            kind, _, ident = text.partition(":")
            kind = kind.strip().upper()
            ident = ident.strip()
            if kind in SENSOR_TYPES and ident:
                sensor_type = kind
                sensor_id = ident

    if not sensor_id:
        sensor_id = (name or "").strip() or None
    if sensor_id and not sensor_type:
        sensor_type = infer_type(sensor_id)
    if not sensor_id:
        return None
    # Windows often advertises our UUID with the PC name, or the name only.
    if not has_service and sensor_type is None:
        return None

    return {
        "sensorId": sensor_id,
        "type": sensor_type,
        "bleAddress": address.upper(),
        "rssi": rssi,
    }


async def _fill_from_gatt(address: str, parsed: dict[str, Any]) -> dict[str, Any]:
    """Prefer CHAR_INFO when the advert has no TYPE:id service data (Windows)."""
    try:
        from bleak import BleakClient
    except ImportError:
        return parsed
    try:
        async with BleakClient(address, timeout=8.0) as client:
            raw = await client.read_gatt_char(CHAR_INFO)
            info = json.loads(raw.decode("utf-8"))
        if not isinstance(info, dict) or not info.get("sensorId"):
            return parsed
        filled = dict(parsed)
        filled["sensorId"] = str(info["sensorId"])
        if info.get("type"):
            filled["type"] = str(info["type"]).upper()
        return filled
    except Exception as exc:
        log.info("GATT info during scan failed (%s); using advert", exc)
        return parsed


def candidate_from_bleak(device: Any, adv: Any) -> dict[str, Any] | None:
    rssi = getattr(adv, "rssi", None)
    for company_id, raw in (getattr(adv, "manufacturer_data", None) or {}).items():
        if int(company_id) != SIM_COMPANY_ID:
            continue
        sim = parse_sim_manufacturer(bytes(raw))
        if sim is None:
            continue
        found = {
            "sensorId": sim["sensorId"],
            "type": sim["type"],
            "bleAddress": device.address.upper(),
            "rssi": rssi,
            "beacon": True,
        }
        if sim.get("wifiMac"):
            found["wifiMac"] = sim["wifiMac"]
        return found

    name = getattr(adv, "local_name", None) or getattr(device, "name", None)
    uuids = [str(u) for u in (getattr(adv, "service_uuids", None) or [])]
    data = {str(k): v for k, v in (getattr(adv, "service_data", None) or {}).items()}
    return parse_advertisement(device.address, name, uuids, data, rssi)


_loop: asyncio.AbstractEventLoop | None = None
_loop_thread: threading.Thread | None = None
_scan_future: Any = None
_scan_task: asyncio.Task[None] | None = None
_loop_lock = threading.Lock()
_discovered_devices: dict[str, Any] = {}


def _ensure_loop() -> asyncio.AbstractEventLoop:
    global _loop, _loop_thread
    with _loop_lock:
        if _loop is not None:
            return _loop
        loop = asyncio.new_event_loop()

        def _run() -> None:
            asyncio.set_event_loop(loop)
            loop.run_forever()

        thread = threading.Thread(target=_run, name="ble-loop", daemon=True)
        thread.start()
        _loop = loop
        _loop_thread = thread
        return loop


def _submit(coro: Any) -> Any:
    loop = _ensure_loop()
    return asyncio.run_coroutine_threadsafe(coro, loop)


async def _stop_active_scan() -> bool:
    """Cancel any running BLE scan and wait until scanner.stop() finishes."""
    global _scan_task
    task = _scan_task
    if task is None:
        return False
    _scan_task = None
    if not task.done():
        task.cancel()
        try:
            await task
        except (asyncio.CancelledError, Exception):
            pass
        return True
    return False


def cancel_scan() -> None:
    global _scan_future
    if _scan_future is None and _scan_task is None:
        return
    if _scan_future is not None:
        _scan_future.cancel()
        _scan_future = None
    if _loop is not None:
        try:
            _submit(_stop_active_scan()).result(timeout=5)
        except Exception:
            pass


def start_scan(deadline: float, on_candidate: OnCandidate, on_error: OnError) -> None:
    try:
        import bleak  # noqa: F401
    except ImportError as exc:
        raise PairingError(503, "ble_unavailable", "bleak is not installed") from exc

    cancel_scan()
    global _scan_future
    _scan_future = _submit(_scan_until(deadline, on_candidate, on_error))


async def _scan_until(deadline: float, on_candidate: OnCandidate, on_error: OnError) -> None:
    global _scan_task
    _scan_task = asyncio.current_task()
    try:
        from bleak import BleakScanner
    except ImportError as exc:
        on_error("bleak is not installed")
        raise PairingError(503, "ble_unavailable", "bleak is not installed") from exc

    probed: set[str] = set()
    probe_tasks: set[asyncio.Task[None]] = set()
    _discovered_devices.clear()

    async def _publish(address: str, parsed: dict[str, Any]) -> None:
        if address not in probed:
            probed.add(address)
            # Only open a GATT connection during scan when the advert lacked type/id (Windows).
            if not parsed.get("beacon") and not (parsed.get("sensorId") and parsed.get("type")):
                parsed = await _fill_from_gatt(address, parsed)
        on_candidate(parsed)

    def _cb(device: Any, adv: Any) -> None:
        parsed = candidate_from_bleak(device, adv)
        if parsed is None:
            return
        addr = device.address.upper()
        _discovered_devices[addr] = device
        task = asyncio.get_running_loop().create_task(_publish(addr, parsed))
        probe_tasks.add(task)
        task.add_done_callback(probe_tasks.discard)

    # Do not pass service_uuids to BlueZ: Windows often omits the 128-bit UUID
    # from the 31-byte packet, and the OS filter would hide the device.
    scanner = BleakScanner(detection_callback=_cb)
    try:
        await scanner.start()
        while time.monotonic() < deadline:
            await asyncio.sleep(0.25)
    except asyncio.CancelledError:
        raise
    except Exception as exc:
        log.warning("BLE scan failed: %s", exc)
        on_error(str(exc))
    finally:
        for task in list(probe_tasks):
            task.cancel()
        if probe_tasks:
            await asyncio.gather(*probe_tasks, return_exceptions=True)
        try:
            await scanner.stop()
        except Exception:
            pass
        if _scan_task is asyncio.current_task():
            _scan_task = None


def _ap_config() -> dict[str, str]:
    ssid = os.environ.get("SENSOR_WIFI_SSID", "").strip()
    if not ssid:
        return {}
    return {
        "ssid": ssid,
        "pass": os.environ.get("SENSOR_WIFI_PASS", "").strip(),
        "broker": os.environ.get("SENSOR_MQTT_BROKER", "").strip(),
    }


async def _write_ap_config(client: Any, ble_address: str) -> None:
    cfg = _ap_config()
    if not cfg:
        return
    services = getattr(client, "services", None)
    if services is not None and services.get_characteristic(CHAR_WIFI_SSID) is None:
        log.info("device %s has no Wi-Fi provisioning chars; skipping AP config", ble_address)
        return
    await client.write_gatt_char(CHAR_WIFI_SSID, cfg["ssid"].encode("utf-8"), response=True)
    if cfg["pass"]:
        await client.write_gatt_char(CHAR_WIFI_PASS, cfg["pass"].encode("utf-8"), response=True)
    if cfg["broker"]:
        await client.write_gatt_char(CHAR_BROKER, cfg["broker"].encode("utf-8"), response=True)
    log.info("GATT provisioned %s (ssid=%s broker=%s)", ble_address, cfg["ssid"], cfg["broker"])


def _pause_sensor_ap() -> bool:
    if not _ap_config() or not os.path.exists(SENSOR_AP_CONTROL):
        return False
    try:
        completed = subprocess.run(
            ["sudo", "-n", SENSOR_AP_CONTROL, "pause"],
            check=False,
            capture_output=True,
            text=True,
            timeout=10,
        )
    except Exception as exc:
        log.warning("could not pause sensor AP before BLE admit: %s", exc)
        return False
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout or "pause failed").strip()
        log.warning("sensor AP pause failed (%s); continuing BLE admit", detail)
        return False
    paused = completed.stdout.strip() == "paused"
    if paused:
        log.info("paused sensor AP during BLE admit")
    return paused


def _resume_sensor_ap() -> None:
    try:
        completed = subprocess.run(
            ["sudo", "-n", SENSOR_AP_CONTROL, "resume"],
            check=False,
            capture_output=True,
            text=True,
            timeout=15,
        )
    except Exception as exc:
        log.warning("could not resume sensor AP after BLE admit: %s", exc)
        return
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout or "resume failed").strip()
        log.warning("sensor AP resume failed: %s", detail)
    else:
        log.info("resumed sensor AP after BLE admit")


def _cancel_bluez_connect(ble_address: str) -> None:
    try:
        subprocess.run(
            ["bluetoothctl", "disconnect", ble_address],
            check=False,
            capture_output=True,
            text=True,
            timeout=5,
        )
    except Exception:
        pass


async def signal_admit(ble_address: str) -> dict[str, str]:
    try:
        from bleak import BleakClient
    except ImportError as exc:
        raise PairingError(503, "ble_unavailable", "bleak is not installed") from exc

    # BlueZ rejects GATT connects with InProgress while discovery is active, and
    # combo Wi-Fi/BLE radios (Pi 5) benefit from a brief settle after StopDiscovery.
    if await _stop_active_scan():
        await asyncio.sleep(0.5)

    # On Pi combo radios (CYW43455), an active 2.4 GHz SoftAP starves BLE
    # LE Create Connection. Pause hostapd for the ~2 s GATT admit exchange.
    ap_paused = await asyncio.to_thread(_pause_sensor_ap)
    if ap_paused:
        await asyncio.sleep(0.3)

    addr_key = ble_address.upper()
    last_exc: Exception | None = None
    try:
        for attempt in range(2):
            # Reuse the BLEDevice captured during scan so Bleak skips a redundant
            # find_device_by_address scan immediately before Device1.Connect().
            target = _discovered_devices.get(addr_key) or ble_address
            client = BleakClient(target, timeout=10.0)
            try:
                await client.connect()
                raw = await client.read_gatt_char(CHAR_INFO)
                info = json.loads(raw.decode("utf-8"))
                if not isinstance(info, dict) or not info.get("wifiMac"):
                    raise PairingError(502, "admit_failed", "GATT info missing wifiMac")
                wifi_mac = normalize_mac(str(info["wifiMac"]))
                await _write_ap_config(client, ble_address)
                await client.write_gatt_char(CHAR_ADMIT, b"1", response=True)
                log.info("GATT admit written to %s (wifiMac=%s)", ble_address, wifi_mac)
                return {"wifiMac": wifi_mac}
            except PairingError:
                raise
            except Exception as exc:
                last_exc = exc
                err_text = str(exc)
                if isinstance(exc, TimeoutError):
                    await asyncio.to_thread(_cancel_bluez_connect, ble_address)
                stale_object = any(
                    token in err_text for token in ("not found", "UnknownObject", "DoesNotExist")
                )
                retryable = isinstance(exc, TimeoutError) or "InProgress" in err_text or stale_object
                if attempt == 0 and retryable:
                    if stale_object:
                        _discovered_devices.pop(addr_key, None)
                    log.info(
                        "GATT admit to %s hit %s; retrying after 0.5s",
                        ble_address,
                        f"{type(exc).__name__}: {err_text}" if err_text else type(exc).__name__,
                    )
                    await asyncio.sleep(0.5)
                    continue
                detail = f"{type(exc).__name__}: {err_text}" if err_text else type(exc).__name__
                log.exception("GATT admit to %s failed: %s", ble_address, detail)
                raise PairingError(502, "admit_failed", f"GATT admit failed: {detail}") from exc
            finally:
                try:
                    if client.is_connected:
                        await client.disconnect()
                except Exception as exc:
                    log.info("GATT disconnect cleanup (%s: %s)", type(exc).__name__, exc)
        detail = f"{type(last_exc).__name__}: {last_exc}" if last_exc and str(last_exc) else type(last_exc).__name__
        raise PairingError(502, "admit_failed", f"GATT admit failed: {detail}")
    finally:
        if ap_paused:
            _resume_sensor_ap()


def admit_device(ble_address: str, wifi_mac: str | None = None) -> dict[str, str]:
    if wifi_mac:
        mac = normalize_mac(wifi_mac)
        allow_wifi_mac(mac)
        log.info("admitted beacon %s without GATT; wifiMac=%s", ble_address, mac)
        return {"wifiMac": mac}
    try:
        result = _submit(signal_admit(ble_address)).result(timeout=ADMIT_TIMEOUT)
    except PairingError:
        raise
    except Exception as exc:
        detail = f"{type(exc).__name__}: {exc}" if str(exc) else type(exc).__name__
        log.exception("admit_device(%s) failed: %s", ble_address, detail)
        raise PairingError(502, "admit_failed", f"GATT admit failed: {detail}") from exc
    allow_wifi_mac(result["wifiMac"])
    return result


def allow_wifi_mac(mac: str) -> None:
    mac = normalize_mac(mac)
    try:
        completed = subprocess.run(
            ["sudo", "-n", ALLOW_MQTT_MAC, mac],
            check=False,
            capture_output=True,
            text=True,
            timeout=60,
        )
    except FileNotFoundError as exc:
        raise PairingError(503, "firewall_unavailable", "sudo or MAC helper is missing") from exc
    except subprocess.TimeoutExpired as exc:
        raise PairingError(502, "firewall_failed", "MAC allow helper timed out") from exc
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout or "allow-mac failed").strip()
        raise PairingError(502, "firewall_failed", detail)
    log.info("allowed MQTT MAC %s", mac)
