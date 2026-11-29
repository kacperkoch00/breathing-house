#!/usr/bin/env python3
from __future__ import annotations

import json
import unittest
import urllib.error
import urllib.request
from pairing_ble import (
    SERVICE_UUID,
    infer_type,
    normalize_mac,
    parse_advertisement,
    parse_sim_manufacturer,
)


class ParseAdvertisementTest(unittest.TestCase):
    def test_ignores_other_devices(self):
        self.assertIsNone(
            parse_advertisement("AA:BB:CC:DD:EE:FF", "DESKTOP-PC", [], {}, -40)
        )

    def test_accepts_inferable_name_without_uuid(self):
        found = parse_advertisement("AA:BB:CC:DD:EE:FF", "air-11", [], {}, -40)
        self.assertEqual(found["sensorId"], "air-11")
        self.assertEqual(found["type"], "AIR")

    def test_parses_service_data(self):
        found = parse_advertisement(
            "aa:bb:cc:dd:ee:ff",
            "ignored",
            [SERVICE_UUID],
            {SERVICE_UUID: b"AIR:air-11"},
            -55,
        )
        self.assertEqual(
            found,
            {
                "sensorId": "air-11",
                "type": "AIR",
                "bleAddress": "AA:BB:CC:DD:EE:FF",
                "rssi": -55,
            },
        )

    def test_infers_type_from_name(self):
        found = parse_advertisement(
            "AA:BB:CC:DD:EE:00",
            "opening-1",
            [SERVICE_UUID.upper()],
            {},
            None,
        )
        self.assertEqual(found["sensorId"], "opening-1")
        self.assertEqual(found["type"], "OPENING")

    def test_infer_type(self):
        self.assertEqual(infer_type("room_2"), "ROOM")
        self.assertIsNone(infer_type("kitchen"))

    def test_parses_windows_beacon(self):
        found = parse_sim_manufacturer(b"AIR:air-sim-1:9CC7D3E38ECC")
        self.assertEqual(found["sensorId"], "air-sim-1")
        self.assertEqual(found["type"], "AIR")
        self.assertEqual(found["wifiMac"], "9C:C7:D3:E3:8E:CC")

    def test_normalize_mac(self):
        self.assertEqual(normalize_mac("aa-bb-cc-dd-ee-ff"), "AA:BB:CC:DD:EE:FF")
        with self.assertRaises(ValueError):
            normalize_mac("not-a-mac")


class AdmitGuardTest(unittest.TestCase):
    def test_unknown_candidate_is_not_found(self):
        import pairing

        pairing.reset_state()
        from pairing_ble import PairingError

        with self.assertRaises(PairingError) as raised:
            pairing.admit("air-11")
        self.assertEqual(raised.exception.status, 404)

    def test_admitted_device_is_not_relisted(self):
        from unittest.mock import patch

        import pairing

        pairing.reset_state()
        candidate = {
            "sensorId": "air-sim-1",
            "type": "AIR",
            "bleAddress": "AA:BB:CC:DD:EE:FF",
            "rssi": -50,
            "wifiMac": "9C:C7:D3:E3:8E:CC",
        }
        with patch("pairing.start_ble_scan"), patch(
            "pairing.admit_device", return_value={"wifiMac": "9C:C7:D3:E3:8E:CC"}
        ):
            pairing.start_scan()
            pairing._remember(candidate)
            pairing.admit("air-sim-1")
            pairing._remember(candidate)
            body = pairing.list_candidates()
        self.assertEqual(body["candidates"], [])
        self.assertEqual(body["admitted"], ["air-sim-1"])


class PairingHttpTest(unittest.TestCase):
    def setUp(self):
        import pairing

        pairing.reset_state()
        self.pairing = pairing
        self.server = pairing.start_in_thread("127.0.0.1", 0)
        self.base = f"http://127.0.0.1:{self.server.server_address[1]}"

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.pairing.reset_state()

    def _json(self, path: str, method: str = "GET", body: dict | None = None) -> tuple[int, dict]:
        data = None if body is None else json.dumps(body).encode("utf-8")
        request = urllib.request.Request(
            f"{self.base}{path}",
            data=data,
            method=method,
            headers={"Content-Type": "application/json"} if data is not None else {},
        )
        try:
            with urllib.request.urlopen(request, timeout=2) as response:
                return response.status, json.loads(response.read().decode("utf-8"))
        except urllib.error.HTTPError as exc:
            payload = json.loads(exc.read().decode("utf-8"))
            exc.close()
            return exc.code, payload

    def test_candidates_idle(self):
        status, body = self._json("/candidates")
        self.assertEqual(status, 200)
        self.assertEqual(body["state"], "idle")
        self.assertEqual(body["candidates"], [])
        self.assertEqual(body["admitted"], [])

    def test_admit_without_scan_is_not_found(self):
        status, body = self._json("/admit", method="POST", body={"sensorId": "air-sim-1"})
        self.assertEqual(status, 404)
        self.assertEqual(body["error"], "not_found")


class SignalAdmitBluezTest(unittest.TestCase):
    def test_stops_scan_and_retries_in_progress(self):
        import asyncio
        import sys
        import types
        from unittest.mock import AsyncMock, patch

        import pairing_ble

        events: list[str] = []
        attempts = 0

        class FakeClient:
            def __init__(self, address: str, timeout: float = 15.0):
                self.address = address
                self.is_connected = False

            async def connect(self):
                nonlocal attempts
                attempts += 1
                events.append(f"connect-{attempts}")
                if attempts == 1:
                    raise Exception("[org.bluez.Error.InProgress] Operation already in progress")
                self.is_connected = True

            async def disconnect(self):
                self.is_connected = False
                events.append("disconnect")
                raise EOFError()

            async def read_gatt_char(self, uuid: str) -> bytes:
                events.append("read")
                return b'{"sensorId":"air-0f2c","type":"AIR","wifiMac":"9C:CC:01:A8:0F:2C"}'

            async def write_gatt_char(self, uuid: str, data: bytes, response: bool = True) -> None:
                events.append(f"write-{data.decode()}")

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakClient = FakeClient

        async def fake_stop() -> bool:
            events.append("stop-scan")
            return True

        with patch.dict(sys.modules, {"bleak": fake_bleak}), patch.dict(
            pairing_ble.os.environ, {}, clear=False
        ), patch.object(
            pairing_ble, "_stop_active_scan", side_effect=fake_stop
        ), patch.object(pairing_ble.asyncio, "sleep", new=AsyncMock()):
            pairing_ble.os.environ.pop("SENSOR_WIFI_SSID", None)
            result = asyncio.run(pairing_ble.signal_admit("9C:CC:01:A8:0F:2E"))

        self.assertEqual(result, {"wifiMac": "9C:CC:01:A8:0F:2C"})
        self.assertEqual(
            events, ["stop-scan", "connect-1", "connect-2", "read", "write-1", "disconnect"]
        )

    def test_provisions_ap_credentials_before_admit(self):
        import asyncio
        import sys
        import types
        from unittest.mock import patch

        import pairing_ble

        writes: list[tuple[str, bytes]] = []

        class FakeClient:
            def __init__(self, address: str, timeout: float = 15.0):
                self.is_connected = False

            async def connect(self):
                self.is_connected = True

            async def disconnect(self):
                self.is_connected = False

            async def read_gatt_char(self, uuid: str) -> bytes:
                return b'{"sensorId":"air-0f2c","type":"AIR","wifiMac":"9C:CC:01:A8:0F:2C"}'

            async def write_gatt_char(self, uuid: str, data: bytes, response: bool = True) -> None:
                writes.append((uuid, data))

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakClient = FakeClient

        env = {
            "SENSOR_WIFI_SSID": "BreathingHouse-Sensors",
            "SENSOR_WIFI_PASS": "secret1234",
            "SENSOR_MQTT_BROKER": "10.42.0.1:1883",
        }
        with patch.dict(sys.modules, {"bleak": fake_bleak}), patch.dict(
            pairing_ble.os.environ, env, clear=False
        ), patch.object(pairing_ble, "_stop_active_scan", return_value=False):
            result = asyncio.run(pairing_ble.signal_admit("9C:CC:01:A8:0F:2E"))

        self.assertEqual(result, {"wifiMac": "9C:CC:01:A8:0F:2C"})
        self.assertEqual(
            writes,
            [
                (pairing_ble.CHAR_WIFI_SSID, b"BreathingHouse-Sensors"),
                (pairing_ble.CHAR_WIFI_PASS, b"secret1234"),
                (pairing_ble.CHAR_BROKER, b"10.42.0.1:1883"),
                (pairing_ble.CHAR_ADMIT, b"1"),
            ],
        )

    def test_fails_admit_when_info_missing_wifi_mac(self):
        import asyncio
        import sys
        import types
        from unittest.mock import patch

        import pairing_ble

        writes: list[tuple[str, bytes]] = []

        class FakeClient:
            def __init__(self, address: str, timeout: float = 15.0):
                self.is_connected = False

            async def connect(self):
                self.is_connected = True

            async def disconnect(self):
                self.is_connected = False

            async def read_gatt_char(self, uuid: str) -> bytes:
                return b'{"sensorId":"air-0f2c","type":"AIR"}'

            async def write_gatt_char(self, uuid: str, data: bytes, response: bool = True) -> None:
                writes.append((uuid, data))

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakClient = FakeClient

        with patch.dict(sys.modules, {"bleak": fake_bleak}), patch.object(
            pairing_ble, "_stop_active_scan", return_value=False
        ):
            with self.assertRaises(pairing_ble.PairingError) as raised:
                asyncio.run(pairing_ble.signal_admit("9C:CC:01:A8:0F:2E"))

        self.assertEqual(raised.exception.status, 502)
        self.assertEqual(writes, [])

    def test_fails_admit_when_info_read_fails(self):
        import asyncio
        import sys
        import types
        from unittest.mock import patch

        import pairing_ble

        writes: list[tuple[str, bytes]] = []

        class FakeClient:
            def __init__(self, address: str, timeout: float = 15.0):
                self.is_connected = False

            async def connect(self):
                self.is_connected = True

            async def disconnect(self):
                self.is_connected = False

            async def read_gatt_char(self, uuid: str) -> bytes:
                raise RuntimeError("gatt read failed")

            async def write_gatt_char(self, uuid: str, data: bytes, response: bool = True) -> None:
                writes.append((uuid, data))

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakClient = FakeClient

        with patch.dict(sys.modules, {"bleak": fake_bleak}), patch.object(
            pairing_ble, "_stop_active_scan", return_value=False
        ):
            with self.assertRaises(pairing_ble.PairingError) as raised:
                asyncio.run(pairing_ble.signal_admit("9C:CC:01:A8:0F:2E"))

        self.assertEqual(raised.exception.status, 502)
        self.assertEqual(writes, [])

    def test_reuses_discovered_device_and_retries_timeout(self):
        import asyncio
        import sys
        import types
        from unittest.mock import AsyncMock, patch

        import pairing_ble

        fake_device = object()
        seen_targets: list[object] = []
        attempts = 0

        class FakeClient:
            def __init__(self, target: object, timeout: float = 10.0):
                seen_targets.append(target)
                self.is_connected = False

            async def connect(self):
                nonlocal attempts
                attempts += 1
                if attempts == 1:
                    raise TimeoutError()
                self.is_connected = True

            async def disconnect(self):
                self.is_connected = False

            async def read_gatt_char(self, uuid: str) -> bytes:
                return b'{"sensorId":"air-0f2c","type":"AIR","wifiMac":"9C:CC:01:A8:0F:2C"}'

            async def write_gatt_char(self, uuid: str, data: bytes, response: bool = True) -> None:
                pass

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakClient = FakeClient

        with patch.dict(sys.modules, {"bleak": fake_bleak}), patch.dict(
            pairing_ble._discovered_devices,
            {"9C:CC:01:A8:0F:2E": fake_device},
            clear=True,
        ), patch.object(pairing_ble, "_stop_active_scan", return_value=False), patch.object(
            pairing_ble.asyncio, "sleep", new=AsyncMock()
        ):
            result = asyncio.run(pairing_ble.signal_admit("9C:CC:01:A8:0F:2E"))

        self.assertEqual(result, {"wifiMac": "9C:CC:01:A8:0F:2C"})
        self.assertEqual(seen_targets, [fake_device, fake_device])

    def test_pauses_and_resumes_sensor_ap_even_on_failure(self):
        import asyncio
        import sys
        import types
        from unittest.mock import AsyncMock, patch

        import pairing_ble

        events: list[str] = []

        class FakeClient:
            def __init__(self, target: object, timeout: float = 10.0):
                self.is_connected = False

            async def connect(self):
                events.append("connect")
                raise TimeoutError()

            async def disconnect(self):
                self.is_connected = False

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakClient = FakeClient

        def fake_pause() -> bool:
            events.append("pause-ap")
            return True

        def fake_resume() -> None:
            events.append("resume-ap")

        def fake_cancel(addr: str) -> None:
            events.append(f"cancel-{addr}")

        with patch.dict(sys.modules, {"bleak": fake_bleak}), patch.object(
            pairing_ble, "_stop_active_scan", return_value=False
        ), patch.object(
            pairing_ble, "_pause_sensor_ap", side_effect=fake_pause
        ), patch.object(
            pairing_ble, "_resume_sensor_ap", side_effect=fake_resume
        ), patch.object(
            pairing_ble, "_cancel_bluez_connect", side_effect=fake_cancel
        ), patch.object(pairing_ble.asyncio, "sleep", new=AsyncMock()):
            with self.assertRaises(pairing_ble.PairingError):
                asyncio.run(pairing_ble.signal_admit("9C:CC:01:A8:0F:2E"))

        self.assertEqual(
            events,
            [
                "pause-ap",
                "connect",
                "cancel-9C:CC:01:A8:0F:2E",
                "connect",
                "cancel-9C:CC:01:A8:0F:2E",
                "resume-ap",
            ],
        )


if __name__ == "__main__":
    unittest.main()
