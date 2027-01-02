import base64
import hashlib
import io
import json
import shutil
import tempfile
import threading
import time
import unittest
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from http.client import HTTPConnection
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from bundles import FirmwareBundles, ManifestError, RESOURCE_ROOT
from flasher_app import LocalServer, Wizard, self_check
from hardware import EspTool, OperationError, PortAnchor, UsbSetup, encode_wifi, log, open_serial, validate_admin_url


BUNDLE_DIR = RESOURCE_ROOT / "firmware-bundles"
SSID = '家里 Wi-Fi "客厅"'
PASSWORD = "mock-password-3921"
LAN_CODE = "mock-code-84291"
AP_SSID = "QCBY-123ABC"
AP_PASSWORD = "mock-hotspot-7432"
ADDRESS = "http://192.168.50.11/"


def device(port="COM8", vid=0x303A, pid=0x1001, serial_number="MOCK-123", location="1-3"):
    return SimpleNamespace(device=port, description="USB JTAG/serial", vid=vid, pid=pid,
                           serial_number=serial_number, location=location)


def packet(kind, **fields):
    return kind.encode() + b" " + json.dumps(fields, ensure_ascii=False).encode() + b"\r\n"


def network(**override):
    return {"ip": "192.168.50.11", "url": ADDRESS, "lanCode": LAN_CODE,
            "apSsid": AP_SSID, "apPassword": AP_PASSWORD, **override}


class FakeClock:
    def __init__(self):
        self.now = 100.0

    def __call__(self):
        return self.now

    def advance(self, amount):
        self.now += amount


class FakeSerial:
    def __init__(self, clock, script, writes=None):
        self.clock = clock
        self.script = script
        self.writes = writes if writes is not None else []
        self.input = bytearray()
        self.closed = False

    def __enter__(self):
        return self

    def __exit__(self, *unused):
        self.closed = True

    @property
    def in_waiting(self):
        return len(self.input)

    def write(self, data):
        self.writes.append(data)
        self.input.extend(self.script(data))

    def read(self, size):
        if not self.input:
            self.clock.advance(0.15)
        chunk = bytes(self.input[:min(size, 7)])
        del self.input[:len(chunk)]
        return chunk


class BundleTests(unittest.TestCase):
    def setUp(self):
        self.bundles = FirmwareBundles(BUNDLE_DIR)

    def test_all_original_firmware_verified(self):
        self.assertEqual(self.bundles.verify_all(), 12)
        self.assertEqual(len(list(BUNDLE_DIR.rglob("*.bin"))), 12)
        self.assertIsNone(self.bundles.seed)
        stdout = io.StringIO()
        with redirect_stdout(stdout):
            self.assertEqual(self_check(), 0)
        result = json.loads(stdout.getvalue())
        self.assertEqual(result["firmwareBinaries"], 12)
        self.assertEqual(result["seedMode"], "builtin")
        self.assertFalse(result["seedRequired"])

    def test_size_hash_and_seed_header_fail_independently(self):
        scratch = RESOURCE_ROOT / ".build"
        scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=scratch) as directory:
            copy = Path(directory) / "bundles"
            shutil.copytree(BUNDLE_DIR, copy)
            bundles = FirmwareBundles(copy)
            entry = bundles.profiles["c3-4g-ble"]
            image = copy / entry["files"][0]["path"]
            raw = image.read_bytes()
            image.write_bytes(raw[:-1])
            with self.assertRaisesRegex(ManifestError, "大小"):
                bundles.verify_all()
            image.write_bytes(bytes([raw[0] ^ 1]) + raw[1:])
            with self.assertRaisesRegex(ManifestError, "SHA-256"):
                bundles.verify_all()
            image.write_bytes(raw)
            seed = copy / "bydseed.bin"
            invalid_header = b"BADSEED!" + bytes(262264)
            seed.write_bytes(invalid_header)
            manifest_path = copy / "manifest.json"
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            manifest["seed"] = {
                "path": "bydseed.bin",
                "offset": "0x350000",
                "size": len(invalid_header),
                "sha256": hashlib.sha256(invalid_header).hexdigest(),
            }
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            with self.assertRaisesRegex(ManifestError, "BYDSEED1"):
                FirmwareBundles(copy).verify_all()
            manifest["seed"]["offset"] = "0x360000"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            with self.assertRaisesRegex(ManifestError, "0x350000"):
                FirmwareBundles(copy)

    def test_seedless_manifest_verifies_twelve_images_without_bydseed(self):
        scratch = RESOURCE_ROOT / ".build"
        scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=scratch) as directory:
            copy = Path(directory) / "bundles"
            shutil.copytree(BUNDLE_DIR, copy)
            (copy / "bydseed.bin").unlink(missing_ok=True)
            manifest_path = copy / "manifest.json"
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            manifest.pop("seed", None)
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            bundles = FirmwareBundles(copy)
            self.assertIsNone(bundles.seed)
            self.assertEqual(bundles.verify_all(), 12)
            wizard = Wizard(bundles)
            self.assertFalse(wizard.info()["hasSeedBundle"])


class SerialTests(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock()
        self.writes = []

    def setup_usb(self, script, ports=None):
        return UsbSetup(ports=ports or (lambda: [device()]), clock=self.clock, sleep=self.clock.advance,
                        connection_factory=lambda port: FakeSerial(self.clock, script, self.writes))

    def test_dtr_rts_deasserted_before_open(self):
        class Connection:
            def __init__(self, **kwargs):
                self.config = kwargs
                self.opened = False

            def open(self):
                if self.dtr or self.rts:
                    raise AssertionError("Reset lines were asserted")
                self.opened = True

        with patch("hardware.serial.Serial", Connection):
            connection = open_serial("COM8")
        self.assertTrue(connection.opened)
        self.assertEqual(connection.port, "COM8")
        self.assertEqual((connection.config["baudrate"], connection.config["bytesize"],
                          connection.config["parity"], connection.config["stopbits"]), (115200, 8, "N", 1))

    def test_hello_tracks_usb_reenumeration_with_background_noise(self):
        ports = iter([[], [device("COM17")]])
        board = {"chip": "esp32c3", "has4g": False, "hasSeed": True, "staConnected": True,
                 "staSsid": SSID, "apIp": "192.168.4.1", **network()}
        reply = b"boot message\r\nQCBY_RESP {bad}\n" + packet("QCBY_RESP", cmd="hello", **board)
        usb = self.setup_usb(lambda command: reply, lambda: next(ports))
        result = usb.hello(PortAnchor("COM8", [device()]), 15)
        self.assertEqual(self.writes, [b"QCBY_HELLO\n"])
        self.assertEqual(result, {"ok": True, "port": "COM17", **board})

    def test_hello_does_not_guess_between_multiple_devices(self):
        anchor = PortAnchor("COM8", [device(serial_number=None, location=None)])
        self.assertIsNone(anchor.resolve([device("COM9"), device("COM10")]))
        self.assertEqual(anchor.resolve([device("COM9")]), "COM9")
        self.assertIsNone(PortAnchor("COM8", [device()]).resolve([device(serial_number="different", location="2-4")]))
        self.assertIsNone(PortAnchor("COM8", [device()]).resolve([device(serial_number="replacement")]))

    def test_hello_keeps_handle_and_partial_response_while_board_boots(self):
        reply = packet("QCBY_RESP", cmd="hello", chip="esp32s3")
        opened = []
        clock = self.clock

        class DelayedSerial(FakeSerial):
            def __init__(self, port):
                opened.append(port)
                super().__init__(clock, lambda _: b"")
                self.started = clock()
                self.chunks = [(1.1, reply[:16]), (1.8, reply[16:])]

            def read(self, size):
                if self.chunks and self.clock() - self.started >= self.chunks[0][0]:
                    self.input.extend(self.chunks.pop(0)[1])
                return super().read(size)

        usb = UsbSetup(lambda: [device()], DelayedSerial, clock, clock.advance)
        result = usb.hello(PortAnchor("COM8", [device()]), 15)
        self.assertEqual(result["chip"], "esp32s3")
        self.assertEqual(opened, ["COM8"])
        self.assertLess(clock.now, 103)

    def test_uart_waits_for_firmware_then_scans_and_provisions_on_same_port(self):
        for vid in (0x1a86, 0x10c4, 0x0403):
            with self.subTest(vid=vid):
                dev = device(vid=vid, pid=0x7523)
                self.writes.clear()
                def reply(line):
                    if line == b"QCBY_HELLO\n":
                        if len(self.writes) < 3:
                            return b"booting\r\n"
                        return packet("QCBY_RESP", cmd="hello", chip="esp32s3", transport="uart0", uart0Ready=True)
                    if line == b"QCBY_WIFI_SCAN\n":
                        return packet("QCBY_RESP", cmd="wifi_scan", ok=True, aps=[dict(ssid=SSID, rssi=-46)])
                    self.assertEqual(line, encode_wifi(SSID, PASSWORD) + b"\n")
                    return (packet("QCBY_RESP", cmd="wifi_set", ok=True) +
                            packet("QCBY_EVENT", event="lan_ready", ssid=SSID, **network()))
                usb = self.setup_usb(reply, lambda: [dev])
                board = usb.hello(PortAnchor("COM8", [dev]), 15)
                self.assertEqual(board["transport"], "uart0")
                self.assertTrue(board["uart0Ready"])
                self.assertEqual(usb.scan("COM8")["aps"][0]["ssid"], SSID)
                result = usb.set_wifi("COM8", SSID, encode_wifi(SSID, PASSWORD), Mock())
                self.assertEqual(result["url"], ADDRESS)
                self.assertEqual(len(self.writes), 5)

    def test_busy_during_serial_provision_does_not_resend(self):
        usb = self.setup_usb(lambda _: packet("QCBY_RESP", cmd="wifi_set", ok=False, error="busy"))
        with self.assertRaisesRegex(OperationError, "未写入") as error:
            usb.set_wifi("COM8", SSID, encode_wifi(SSID, PASSWORD), Mock())
        self.assertEqual(error.exception.status, 409)
        self.assertEqual(len(self.writes), 1)

    def test_reenumeration_after_silent_open_and_stale_handle_recovery(self):
        for changed in (False, True):
            with self.subTest(changed=changed):
                ports, opened = [device()], []
                def open_port(port):
                    opened.append(port)
                    if len(opened) == 1:
                        if changed:
                            ports[:] = [device("COM17")]
                        return FakeSerial(self.clock, lambda _: b"")
                    return FakeSerial(self.clock, lambda _: packet("QCBY_RESP", cmd="hello", chip="esp32c3"))
                usb = UsbSetup(lambda: ports, open_port, self.clock, self.clock.advance)
                result = usb.hello(PortAnchor("COM8", ports), 15)
                self.assertEqual(opened, ["COM8", "COM17" if changed else "COM8"])
                self.assertEqual(result["port"], opened[-1])

    def test_hello_distinguishes_firmware_boot_and_port_errors_without_raw_logs(self):
        for data, expected in [
            (b"", "未收到数据"),
            (b"waiting for download\r\n", "下载模式"),
            (b"Brownout detector was triggered\n", "供电不足"),
            (b"Guru Meditation Error: Core 0 panic\n", "启动异常"),
            (f"boot {LAN_CODE} {PASSWORD} {AP_PASSWORD}\r\n".encode(), "已收到串口数据"),
            (packet("QCBY_RESP", cmd="hello", ok=False, error=PASSWORD), "设备信息不完整"),
        ]:
            with self.subTest(expected=expected):
                usb = self.setup_usb(lambda _: data)
                with self.assertRaisesRegex(OperationError, expected) as caught:
                    usb.hello(PortAnchor("COM8", [device()]), 2)
                self.assertIn("COM8", str(caught.exception))
                for secret in (PASSWORD, LAN_CODE, AP_PASSWORD):
                    self.assertNotIn(secret, str(caught.exception))
        for listing, message in [([], "未找到原开发板"), ([device()], "无法打开")]:
            factory = Mock(side_effect=PermissionError(PASSWORD))
            usb = UsbSetup(lambda: listing, factory, self.clock, self.clock.advance)
            with self.assertRaisesRegex(OperationError, message) as caught:
                usb.hello(PortAnchor("COM8", [device()]), 2)
            self.assertNotIn(PASSWORD, str(caught.exception))
        self.assertEqual(set(self.writes), {b"QCBY_HELLO\n"})

    def test_older_firmware_can_omit_hotspot_password(self):
        hello = packet("QCBY_RESP", cmd="hello", chip="esp32c3", apSsid=AP_SSID)
        ready = packet("QCBY_RESP", cmd="wifi_set", ok=True)
        ready += packet("QCBY_EVENT", event="lan_ready", ssid=SSID, ip="192.168.50.11", url=ADDRESS)
        usb = self.setup_usb(lambda command: hello if command == b"QCBY_HELLO\n" else ready)
        board = usb.hello(PortAnchor("COM8", [device()]), 15)
        result = usb.set_wifi("COM8", SSID, encode_wifi(SSID, PASSWORD), Mock())
        self.assertEqual((board["apSsid"], board["apPassword"]), (AP_SSID, ""))
        self.assertEqual((result["apSsid"], result["apPassword"]), ("", ""))

    def test_scan_keeps_utf8_quotes_and_strongest_duplicate(self):
        reply = packet("QCBY_RESP", cmd="wifi_scan", ok=True, aps=[
            {"ssid": SSID, "rssi": -87, "auth": True}, {"ssid": "开放网络", "rssi": -64, "auth": False},
            {"ssid": SSID, "rssi": -34, "auth": True}, {"ssid": "five", "rssi": -12, "channel": 40},
            {"ssid": "", "rssi": -15}, {"ssid": "bad", "rssi": "wrong"},
        ])
        result = self.setup_usb(lambda command: reply).scan("COM8")
        self.assertEqual(self.writes, [b"QCBY_WIFI_SCAN\n"])
        self.assertEqual(result["aps"], [{"ssid": SSID, "rssi": -34, "auth": True},
                                        {"ssid": "开放网络", "rssi": -64, "auth": False}])

    def test_wifi_encoding_and_retry_without_password(self):
        value = encode_wifi(SSID, PASSWORD).split()
        self.assertEqual(value[0], b"QCBY_WIFI_SET")
        self.assertEqual(base64.b64decode(value[1]).decode(), SSID)
        self.assertEqual(base64.b64decode(value[2]).decode(), PASSWORD)
        self.assertEqual(encode_wifi(SSID, "").split()[-1], b"-")
        for name, password in [("", ""), ("中" * 11, ""), (SSID, "short"), (SSID, "p" * 64)]:
            with self.subTest(name=name), self.assertRaises(OperationError):
                encode_wifi(name, password)

    def test_wifi_ready_can_arrive_before_ack(self):
        reply = packet("QCBY_EVENT", event="lan_ready", ssid=SSID, **network())
        reply += packet("QCBY_RESP", cmd="wifi_set", ok=True)
        confirm = Mock()
        result = self.setup_usb(lambda command: reply).set_wifi("COM8", SSID, encode_wifi(SSID, PASSWORD), confirm)
        self.assertEqual(result, {"ok": True, "ssid": SSID, **network()})
        confirm.assert_called_once()

    def test_wifi_fallback_polls_at_12_and_20_seconds(self):
        ticks = []

        def reply(command):
            if command.startswith(b"QCBY_WIFI_SET "):
                return packet("QCBY_RESP", cmd="wifi_set", ok=True)
            self.assertEqual(command, b"QCBY_NET_INFO\n")
            ticks.append(self.clock() - 100)
            return packet("QCBY_RESP", cmd="net_info", staConnected=True,
                          staSsid="stale network" if len(ticks) == 1 else SSID, **network())

        result = self.setup_usb(reply).set_wifi("COM8", SSID, encode_wifi(SSID, PASSWORD), Mock())
        self.assertEqual((result["lanCode"], result["apSsid"], result["apPassword"]),
                         (LAN_CODE, AP_SSID, AP_PASSWORD))
        self.assertEqual(len(ticks), 2)
        self.assertAlmostEqual(ticks[0], 12.0, delta=0.16)
        self.assertAlmostEqual(ticks[1], 20.0, delta=0.16)

    def test_wifi_fail_ignores_credential_content_in_board_reason(self):
        reply = packet("QCBY_RESP", cmd="wifi_set", ok=True)
        reply += packet("QCBY_EVENT", event="wifi_fail", reason=f"{PASSWORD} {LAN_CODE}")
        with self.assertRaisesRegex(OperationError, "失败") as failure:
            self.setup_usb(lambda command: reply).set_wifi("COM8", SSID, encode_wifi(SSID, PASSWORD), Mock())
        self.assertNotIn(PASSWORD, str(failure.exception))
        self.assertNotIn(LAN_CODE, str(failure.exception))

    def test_wifi_wait_caps_at_25_seconds(self):
        def reply(command):
            return packet("QCBY_RESP", cmd="wifi_set", ok=True) if command.startswith(b"QCBY_WIFI_SET ") else b""
        with self.assertRaisesRegex(OperationError, "超时"):
            self.setup_usb(reply).set_wifi("COM8", SSID, encode_wifi(SSID, ""), Mock())
        self.assertAlmostEqual(self.clock() - 100, 25.0, delta=0.16)


class HttpTests(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock()
        self.ports = [device()]
        self.serial_writes = []
        self.opens = Mock(return_value=True)
        self.ready_url = ADDRESS
        self.wifi_fail = False
        self.disconnect_at_reset = False
        self.release_flash = threading.Event()
        self.serial_factory = Mock(side_effect=lambda port: FakeSerial(self.clock, self.serial_reply, self.serial_writes))
        self.chip = SimpleNamespace(CHIP_NAME="ESP32-C3", IS_STUB=False, secure_download_mode=False,
                                    read_mac=lambda _: bytes.fromhex("001122334455"))
        usb = UsbSetup(ports=lambda: self.ports, connection_factory=self.serial_factory, clock=self.clock,
                       sleep=self.clock.advance)
        wizard = Wizard(FirmwareBundles(BUNDLE_DIR), ports=lambda: self.ports,
                        esptool_backend=EspTool(self.serial_factory), usb=usb, opener=self.opens)
        self.server = LocalServer(wizard, RESOURCE_ROOT)
        self.worker = threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": 0.01}, daemon=True)
        self.worker.start()
        self.token = self.request("/api/info")[1]["csrfToken"]
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.detect_chip = stack.enter_context(patch("hardware.cmds.detect_chip", return_value=self.chip))
        self.run_stub = stack.enter_context(patch("hardware.cmds.run_stub", return_value=self.chip))
        self.attach_flash = stack.enter_context(patch("hardware.cmds.attach_flash"))
        self.erase_region = stack.enter_context(patch("hardware.cmds.erase_region"))
        self.write_flash = stack.enter_context(patch("hardware.cmds.write_flash", side_effect=self.fake_flash))
        self.reset_chip = stack.enter_context(patch("hardware.cmds.reset_chip", side_effect=self.fake_reset))
        self.addCleanup(self.stop)

    def stop(self):
        self.release_flash.set()
        if self.worker.is_alive():
            self.server.shutdown()
        self.worker.join(2)
        self.server.server_close()

    def request(self, path, body=None, headers=None):
        if body is not None:
            request_headers = {"Content-Type": "application/json", "X-CSRF-Token": self.token}
            request_headers.update(headers or {})
        else:
            request_headers = headers or {}
        conn = HTTPConnection("127.0.0.1", self.server.server_port, timeout=4)
        try:
            conn.request("GET" if body is None else "POST", path,
                         body=None if body is None else json.dumps(body), headers=request_headers)
            response = conn.getresponse()
            raw = response.read()
            return response.status, json.loads(raw) if response.getheader("Content-Type", "").startswith("application/json") else raw
        finally:
            conn.close()

    def job(self, predicate):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            _, job = self.request("/api/job")
            if predicate(job):
                return job
            time.sleep(0.01)
        self.fail("Job did not reach expected state")

    def fake_reset(self, chip, mode):
        if self.write_flash.called:
            self.ports[:] = [device("COM17")]
            if self.disconnect_at_reset:
                raise OSError("COM8 disappeared after hard reset")

    def fake_flash(self, chip, writes, **settings):
        for address, payload in writes:
            log.progress_bar(0, 10, prefix=f"Writing at {address:#010x} ")
            log.progress_bar(5, 10, prefix=f"Writing at {address + len(payload) // 2:#010x} ")
        if not self.release_flash.wait(3):
            raise AssertionError("Test did not release flash")

    def serial_reply(self, command):
        if command == b"QCBY_HELLO\n":
            return packet("QCBY_RESP", cmd="hello", chip="esp32c3", hasSeed=True, staConnected=False,
                          apSsid=AP_SSID, apPassword=AP_PASSWORD)
        if command == b"QCBY_WIFI_SCAN\n":
            return packet("QCBY_RESP", cmd="wifi_scan", ok=True, aps=[{"ssid": SSID, "rssi": -55, "auth": True}])
        if command.startswith(b"QCBY_WIFI_SET "):
            noise = f"diagnostic {PASSWORD} {LAN_CODE} {AP_PASSWORD}\r\n".encode()
            response = packet("QCBY_RESP", cmd="wifi_set", ok=True)
            if self.wifi_fail:
                return noise + response + packet("QCBY_EVENT", event="wifi_fail",
                                                 reason=f"{PASSWORD} {LAN_CODE} {AP_PASSWORD}")
            return noise + response + packet("QCBY_EVENT", event="lan_ready", ssid=SSID, **network(url=self.ready_url))
        raise AssertionError("Unexpected USB command")

    def test_mac_port_case_flash_and_reenumeration(self):
        port, new_port = "/dev/cu.usbmodemAB01", "/dev/cu.usbmodemAB02"
        self.ports[:] = [device(port)]
        self.assertEqual(self.request("/api/detect", {"port": port})[1]["port"], port)
        self.release_flash.set()
        self.assertEqual(self.request("/api/flash", {"port": port, "bundleId": "c3-bleonly"})[0], 202)
        self.assertEqual(self.job(lambda job: job["done"])["phase"], "complete")
        self.erase_region.assert_not_called()
        self.ports[:] = [device(new_port)]
        self.assertEqual(self.request("/api/usb/hello", {"port": port})[1]["port"], new_port)
        self.serial_factory.assert_called_with(new_port)

    def test_mac_only_enumerated_callout_ports(self):
        for name in ["/dev/cu.usbmodem1/../other", "/dev/tty.usbmodem1", "/dev/cu.", "/dev/null"]:
            self.assertEqual(self.request("/api/detect", {"port": name})[0], 400)
        self.assertEqual(self.request("/api/detect", {"port": "/dev/cu.SLAB_USBtoUART"})[0], 404)
        self.serial_factory.assert_not_called()
        self.ports[:] = [device("/dev/cu.SLAB_USBtoUART")]
        self.assertEqual(self.request("/api/detect", {"port": self.ports[0].device})[0], 200)

    def test_full_mock_state_machine_with_reenumeration_and_log_redaction(self):
        stdout, stderr = io.StringIO(), io.StringIO()
        self.disconnect_at_reset = True
        with redirect_stdout(stdout), redirect_stderr(stderr):
            self.assertEqual(self.request("/")[0], 200)
            status, info = self.request("/api/info")
            self.assertEqual(status, 200)
            self.assertEqual({item["id"] for item in info["bundles"]}, {"c3-4g-ble", "c3-bleonly", "s3-bleonly"})
            status, ports = self.request("/api/ports")
            self.assertEqual((status, ports["ports"][0]["likelyEsp"]), (200, True))
            status, detected = self.request("/api/detect", {"port": "COM8"})
            self.assertEqual((status, detected["chip"], detected["mac"], detected["recommendedBundle"]),
                             (200, "esp32c3", "00:11:22:33:44:55", "c3-bleonly"))
            self.assertEqual(self.request("/api/flash", {"port": "COM8", "bundleId": "c3-bleonly",
                                                        "eraseNvs": True})[0], 202)
            progress = self.job(lambda job: job["phase"] == "writing" and job["percent"] > 15)
            self.assertLess(progress["percent"], 100)
            self.assertEqual(self.request("/api/shutdown", {})[0], 409)
            self.assertEqual(self.request("/api/usb/hello", {"port": "COM8"})[0], 409)
            self.release_flash.set()
            self.assertEqual(self.job(lambda job: job["done"])["percent"], 100)
            self.erase_region.assert_called_once_with(self.chip, 0x9000, 0x5000)
            self.reset_chip.assert_called_with(self.chip, "hard-reset")
            chip, images = self.write_flash.call_args.args
            self.assertIs(chip, self.chip)
            self.assertEqual([item[0] for item in images], [0x0, 0x8000, 0xE000, 0x10000])
            self.assertEqual(self.write_flash.call_args.kwargs, {"flash_mode": "dio", "flash_freq": "80m", "flash_size": "4MB"})
            status, hello = self.request("/api/usb/hello", {"port": "COM8", "waitSeconds": 15})
            self.assertEqual((status, hello["port"], hello["hasSeed"], hello["lanUser"]), (200, "COM17", True, "admin"))
            self.assertEqual((hello["staConnected"], hello["apSsid"], hello["apPassword"]),
                             (False, AP_SSID, AP_PASSWORD))
            status, scan = self.request("/api/usb/wifi-scan", {"port": "COM17"})
            self.assertEqual((status, scan["aps"][0]["ssid"]), (200, SSID))
            status, ready = self.request("/api/usb/wifi-set", {"port": "COM17", "ssid": SSID, "password": PASSWORD})
            self.assertEqual((status, ready), (200, {"ok": True, "ssid": SSID, **network(), "autoOpened": True, "lanUser": "admin"}))
            self.assertEqual(self.serial_writes[-1], encode_wifi(SSID, PASSWORD) + b"\n")
            self.opens.assert_called_once_with(ADDRESS)
            job = self.job(lambda job: job["done"])
            self.assertEqual((job["phase"], job["percent"]), ("complete", 100))
            self.assertEqual(self.request("/api/shutdown", {})[0], 200)
            self.worker.join(2)
            self.assertFalse(self.worker.is_alive())
        logs = stdout.getvalue() + stderr.getvalue() + json.dumps([progress, job])
        for secret in (PASSWORD, LAN_CODE, AP_PASSWORD, "apPassword", base64.b64encode(PASSWORD.encode()).decode()):
            self.assertNotIn(secret, logs)

    def test_chip_mismatch_blocks_stub_erase_and_write(self):
        self.assertEqual(self.request("/api/flash", {"port": "COM8", "bundleId": "s3-bleonly", "eraseNvs": True})[0], 202)
        job = self.job(lambda job: job["done"])
        self.assertEqual(job["phase"], "failed")
        self.assertIn("芯片不匹配", job["error"])
        self.run_stub.assert_not_called()
        self.attach_flash.assert_not_called()
        self.erase_region.assert_not_called()
        self.write_flash.assert_not_called()

    def test_wifi_reselect_after_bridge_flash_does_not_redetect_or_reflash(self):
        self.ports[:] = [device(vid=0x1a86, pid=0x7523)]
        self.serial_factory.side_effect = lambda port: FakeSerial(self.clock, lambda _: b"", self.serial_writes)
        self.assertTrue(self.request("/api/ports")[1]["ports"][0]["usbBridge"])
        status, failure = self.request("/api/usb/hello", {"port": "COM8", "reselect": True})
        self.assertEqual(status, 504)
        self.assertIn("USB 转串口", failure["error"])
        self.assertIn("双口固件", failure["error"])
        attempts = len(self.serial_writes)
        self.assertGreater(attempts, 1)
        self.ports[:] = [device("COM17"), device("COM18", serial_number="other", location="2-3")]
        self.assertTrue(self.request("/api/ports")[1]["ports"][0]["nativeUsb"])
        self.assertEqual(self.request("/api/usb/hello", {"port": "COM8", "waitSeconds": 1})[0], 504)
        self.assertEqual(self.serial_writes, [b"QCBY_HELLO\n"] * attempts)
        self.serial_factory.side_effect = lambda port: FakeSerial(self.clock, self.serial_reply, self.serial_writes)
        status, response = self.request("/api/usb/hello", {"port": "COM17", "reselect": True})
        self.assertEqual((status, response["port"]), (200, "COM17"))
        self.assertEqual(self.serial_writes, [b"QCBY_HELLO\n"] * (attempts + 1))
        self.detect_chip.assert_not_called()
        self.write_flash.assert_not_called()
        self.erase_region.assert_not_called()

    def test_skip_seed_and_preserve_nvs_on_s3(self):
        self.chip.CHIP_NAME = "ESP32-S3"
        self.release_flash.set()
        self.assertEqual(self.request("/api/flash", {"port": "COM8", "bundleId": "s3-bleonly", "includeSeed": False})[0], 202)
        self.assertIsNone(self.job(lambda job: job["done"])["error"])
        self.assertEqual([item[0] for item in self.write_flash.call_args.args[1]], [0, 0x8000, 0xE000, 0x10000])
        self.erase_region.assert_not_called()

    def test_strict_url_validation_and_auto_open(self):
        invalid = ["https://192.168.0.1/", "http://8.8.8.8/", "http://localhost/", "http://127.0.0.1/",
                   "http://169.254.0.1/", "http://100.64.1.2/", "http://0.0.0.0/", "http://[::1]/",
                   "http://192.168.1.1:80/", "http://192.168.1.1/x", "http://192.168.1.1/?x",
                   "http://192.168.1.1/#x", "http://192.168.001.1/", "http://192.168.1.1@8.8.8.8/",
                   " http://192.168.1.1/", "http://192.168.1.1/\n", "http://192.168.1.1"]
        wifi = {"port": "COM8", "ssid": SSID, "password": PASSWORD, "autoOpen": True}
        for url in invalid:
            with self.subTest(url=url):
                self.assertEqual(self.request("/api/open-url", {"url": url})[0], 400)
                self.ready_url = url
                self.assertEqual(self.request("/api/usb/wifi-set", wifi)[0], 400)
        self.opens.assert_not_called()
        for url in ["http://10.12.0.5/", "http://172.31.0.5/", ADDRESS]:
            self.assertEqual(validate_admin_url(url), url)
            self.assertEqual(self.request("/api/open-url", {"url": url})[0], 200)
        self.ready_url = ADDRESS
        self.opens.reset_mock()
        self.opens.return_value = False
        self.assertFalse(self.request("/api/usb/wifi-set", wifi)[1]["autoOpened"])
        self.opens.assert_called_once_with(ADDRESS)
        self.opens.reset_mock()
        self.assertFalse(self.request("/api/usb/wifi-set", {**wifi, "autoOpen": False})[1]["autoOpened"])
        self.opens.assert_not_called()

    def test_http_wifi_fail_logs_never_echo_secrets(self):
        self.wifi_fail = True
        stdout, stderr = io.StringIO(), io.StringIO()
        with redirect_stdout(stdout), redirect_stderr(stderr):
            status, result = self.request("/api/usb/wifi-set", {"port": "COM8", "ssid": SSID, "password": PASSWORD})
            job = self.job(lambda job: job["done"])
        self.assertEqual(status, 502)
        self.assertEqual(job["phase"], "failed")
        output = stdout.getvalue() + stderr.getvalue() + json.dumps([result, job])
        self.assertNotIn(PASSWORD, output)
        self.assertNotIn(LAN_CODE, output)
        self.assertNotIn(AP_PASSWORD, output)
        self.opens.assert_not_called()

    def test_loopback_host_origin_and_csrf_guards(self):
        self.assertEqual(self.server.server_address[0], "127.0.0.1")
        for headers in ({"Host": "test.invalid"}, {"Origin": "http://test.invalid"}, {"Sec-Fetch-Site": "cross-site"}):
            self.assertEqual(self.request("/api/info", headers=headers)[0], 403)
            self.assertEqual(self.request("/api/shutdown", {}, headers=headers)[0], 403)
        self.assertEqual(self.request("/api/shutdown", {}, headers={"X-CSRF-Token": "wrong"})[0], 403)
        self.assertEqual(self.request("/api/shutdown", {}, headers={"X-CSRF-Token": ""})[0], 403)
        self.assertEqual(self.request("/api/open-url", {"url": ADDRESS}, headers={"Origin": self.server.origin})[0], 200)


if __name__ == "__main__":
    unittest.main(verbosity=2)


class WatchQrTests(unittest.TestCase):
    def test_watch_qr_selftest_and_extractor(self):
        import watch_qr

        mgr = watch_qr.WatchQrSessionManager(RESOURCE_ROOT / "watch-assets")
        res = mgr.selftest()
        self.assertTrue(res["ok"])
        self.assertEqual(res["cipherAndChannel"], "PASS")

        mat = watch_qr.extract_watch_material(
            {"phone": "13800138000"},
            {"bluetoothMacAddress": "aa:bb:cc:dd:ee:ff", "blueToothPassword": "0123456789abcdef0123456789ab"},
        )
        self.assertEqual(mat["family"], "legacy")
        self.assertEqual(mat["carMac"], "AA:BB:CC:DD:EE:FF")
        self.assertEqual(mat["ownerPhone"], "13800138000")
        self.assertEqual(mat["password28Hex"], "0123456789ABCDEF0123456789AB")

    @staticmethod
    def verified_legacy_board(mode, calls):
        info = dict(keyStorageReady=True, keyWriteVersion=1, keyWriteId="", keyFamily="legacy")
        saved = dict(ready=True, hasSeed=True, hasUid=True, hasPwd=True, pwdLen=14,
                     mode=mode, carMac="AA:BB:CC:DD:EE:FF", active=True, carAddrType=0, preconnect=True)

        def request(ip, path, lan_code, method="GET", body=None, content_type=None, timeout=15.0, write_check=None):
            calls.append((ip, path, lan_code, method, body))
            if path == "/api/legacy/config":
                info["keyWriteId"] = write_check.split(".")[0]
                return dict(info, ok=True, **saved)
            return dict(info, activeKey="legacy", legacy=saved, firmware={"partition": "app0"})

        return request

    def test_push_key_rejects_public_ip_and_formats_wire_body(self):
        import watch_qr

        with self.assertRaises(ValueError):
            watch_qr.push_legacy_key_to_board(
                ip="8.8.8.8",
                lan_code="code",
                car_mac="AA:BB:CC:DD:EE:FF",
                owner_phone="13800138000",
                password_28="0123456789ABCDEF0123456789AB",
                ble_only=True,
            )

        calls = []

        fake_board_request = self.verified_legacy_board("ble_only", calls)

        with unittest.mock.patch.object(watch_qr, "_board_request", side_effect=fake_board_request):
            out = watch_qr.push_legacy_key_to_board(
                ip="192.168.50.11",
                lan_code="lan-secret-123",
                car_mac="aabbccddeeff",
                owner_phone="13800138000",
                password_28="0123456789abcdef0123456789ab",
                ble_only=True,
            )
        self.assertTrue(out["ok"] and out["ready"])
        self.assertFalse(out["seedUploaded"])
        post_body = calls[1][4].decode("ascii")
        self.assertIn("mode=ble_only\n", post_body)
        self.assertIn("car_mac=AA:BB:CC:DD:EE:FF\n", post_body)
        self.assertIn("uid11=13800138000\n", post_body)
        self.assertIn("pwd14=0123456789ABCDEF0123456789AB\n", post_body)
        self.assertIn("preconnect=1\n", post_body)

    def test_http_push_key_endpoint_uses_bundle_directory(self):
        import urllib.request
        import watch_qr
        bundles = FirmwareBundles(RESOURCE_ROOT / "firmware-bundles")
        wizard = Wizard(bundles)
        with LocalServer(wizard, RESOURCE_ROOT) as server:
            t = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
            t.start()
            try:
                fake_board = self.verified_legacy_board("ble_first", [])
                with unittest.mock.patch.object(watch_qr, "_board_request", side_effect=fake_board):
                    req = urllib.request.Request(
                        server.origin + "/api/board/push-key",
                        data=json.dumps({
                            "ip": "192.168.50.11",
                            "lanCode": "code-1234",
                            "carMac": "AA:BB:CC:DD:EE:FF",
                            "ownerPhone": "13800138000",
                            "password28Hex": "0123456789ABCDEF0123456789AB",
                            "bleOnly": False,
                        }).encode("utf-8"),
                        method="POST",
                        headers={"Content-Type": "application/json", "X-CSRF-Token": wizard.token},
                    )
                    with urllib.request.urlopen(req, timeout=10) as resp:
                        out = json.loads(resp.read().decode("utf-8"))
                self.assertTrue(out["ok"] and out["ready"])
            finally:
                server.shutdown()
                t.join(2)
