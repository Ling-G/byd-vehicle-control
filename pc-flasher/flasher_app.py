import argparse
import hmac
import json
import re
import secrets
import sys
import threading
import webbrowser
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from bundles import FirmwareBundles, ManifestError, RESOURCE_ROOT

try:
    from hardware import (EspTool, OperationError, PortAnchor, UsbSetup, available_ports,
                          describe_port, encode_wifi, open_admin)
    from watch_qr import (WatchQrSessionManager, _board_request, normalize_dk, normalize_dk_mac,
                          parse_expire_ms, parse_uint, push_dk_to_board, push_legacy_key_to_board)
except ImportError as error:
    DEPENDENCY_ERROR = error
else:
    DEPENDENCY_ERROR = None


VERSION = "2.4.4"
LAN_USER = "admin"
STATIC = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/wizard.css": ("wizard.css", "text/css; charset=utf-8"),
    "/wizard.js": ("wizard.js", "text/javascript; charset=utf-8"),
}


class Job:
    def __init__(self):
        self.lock = threading.Lock()
        self.state = {"phase": "idle", "percent": 0, "message": "", "logs": [],
                      "done": True, "error": None, "result": None}

    def snapshot(self):
        with self.lock:
            return {**self.state, "logs": list(self.state["logs"])}

    def start(self, phase, message):
        with self.lock:
            self.state.update(phase=phase, percent=0, message=message, logs=[message],
                              done=False, error=None, result=None)

    def update(self, phase, percent, message, record=True):
        with self.lock:
            self.state.update(phase=phase, message=message, percent=max(percent, self.state["percent"]))
            if record:
                self.state["logs"].append(message)

    def finish(self, message, result=None, error=None, release=None):
        with self.lock:
            self.state.update(phase="failed" if error else "complete", message=message,
                              done=True, error=error, result=result)
            if not error:
                self.state["percent"] = 100
            self.state["logs"].append(message)
            if release:
                release()


class Wizard:
    def __init__(self, bundles, ports=None, esptool_backend=None, usb=None, opener=None, qr=None):
        self.bundles = bundles
        self.ports = ports or available_ports
        self.esptool = esptool_backend or EspTool()
        self.usb = usb or UsbSetup(ports=self.ports)
        self.opener = opener or webbrowser.open
        self.qr = qr or WatchQrSessionManager(RESOURCE_ROOT / "watch-assets")
        self.token = secrets.token_urlsafe(32)
        self.job = Job()
        self.serial_lock = threading.Lock()
        self.closing = False
        self.anchors = {}

    def info(self):
        return {
            "version": VERSION,
            "csrfToken": self.token,
            "lanUser": LAN_USER,
            "hasSeedBundle": self.bundles.seed is not None,
            "bundles": list(self.bundles.profiles.values()),
        }

    def reserve(self):
        if not self.serial_lock.acquire(blocking=False):
            raise OperationError("开发板正在处理另一项操作，请稍后再试。", 409)
        if self.closing:
            self.serial_lock.release()
            raise OperationError("刷机助手正在退出。", 409)

    @contextmanager
    def serial_operation(self):
        self.reserve()
        try:
            yield
        finally:
            self.serial_lock.release()

    @staticmethod
    def port_name(body):
        name = body.get("port")
        if isinstance(name, str):
            if re.fullmatch(r"COM[1-9][0-9]{0,4}", name, re.IGNORECASE | re.ASCII):
                return name.upper()
            if re.fullmatch(r"/dev/cu[.][a-zA-Z0-9_.+-]+", name):
                return name
        raise OperationError("请选择有效的 USB 串口。")

    @staticmethod
    def flag(body, key, default):
        value = body.get(key, default)
        if type(value) is not bool:
            raise OperationError("请求选项必须为布尔值。")
        return value

    def remember_port(self, name, follow_restart=False):
        ports = self.ports()
        previous = self.anchors.get(name) if follow_restart else None
        if previous:
            resolved = previous.resolve(ports)
            if not resolved:
                raise OperationError("原开发板的串口尚未重新连接，请刷新列表并重新检测芯片。", 404)
            name = resolved
        anchor = PortAnchor(name, ports)
        if not anchor.device:
            raise OperationError("找不到所选串口，请刷新串口列表。", 404)
        if len(self.anchors) >= 16:
            self.anchors.clear()
        self.anchors[name] = anchor
        return anchor

    def detect(self, body):
        with self.serial_operation():
            anchor = self.remember_port(self.port_name(body))
            result = self.esptool.detect(anchor.name)
            return {"ok": True, **result, "port": anchor.name, "recommendedBundle": {
                "esp32c3": "c3-bleonly", "esp32s3": "s3-bleonly",
            }.get(result["chip"])}

    def flash(self, body):
        name = self.port_name(body)
        profile_id = body.get("bundleId")
        if not isinstance(profile_id, str) or profile_id not in self.bundles.profiles:
            raise OperationError("请选择有效的固件方案。")
        profile = self.bundles.profiles[profile_id]
        include_seed = self.flag(body, "includeSeed", self.bundles.seed is not None)
        erase_nvs = self.flag(body, "eraseNvs", False)
        self.reserve()
        try:
            anchor = self.remember_port(name, follow_restart=True)
            self.job.start("verifying", "正在校验固件文件。")
            thread = threading.Thread(target=self._flash_worker, args=(anchor, profile, include_seed, erase_nvs))
            thread.start()
        except Exception:
            self.serial_lock.release()
            raise
        return {"ok": True, "port": anchor.name}

    def _flash_worker(self, anchor, profile, include_seed, erase_nvs):
        result, error = None, None
        try:
            entries = list(profile["files"])
            if include_seed and self.bundles.seed is not None:
                entries.append(self.bundles.seed)
            images = sorted((int(entry["offset"], 16), entry["path"].split("/")[-1], self.bundles.verify(entry))
                            for entry in entries)
            self.esptool.flash(anchor.name, profile, images, erase_nvs, self.job.update)
            result = {"port": anchor.name, "bundleId": profile["id"]}
        except (OperationError, ManifestError) as failure:
            error = str(failure)
        except Exception:
            error = "刷写未完成。请检查 USB 连接并重试，重试前请等待串口重新出现。"
        finally:
            self.job.finish(error or "刷机完成，正在等待 USB 串口重新连接。", result, error, self.serial_lock.release)

    def hello(self, body):
        port = self.port_name(body)
        reselect = self.flag(body, "reselect", False)
        wait = body.get("waitSeconds", 15)
        if type(wait) not in (int, float) or not 1 <= wait <= 30:
            raise OperationError("串口等待时间须为 1 至 30 秒。")
        with self.serial_operation():
            # An explicit port choice after moving the cable replaces the flash
            # anchor. Ordinary retries must still track the original USB device.
            anchor = self.remember_port(port) if reselect else self.anchors.get(port)
            if anchor is None:
                anchor = PortAnchor(port, self.ports())
            result = self.usb.hello(anchor, wait)
            self.anchors.pop(port, None)
            result["lanUser"] = LAN_USER
            return result

    def scan(self, body):
        port = self.port_name(body)
        with self.serial_operation():
            return self.usb.scan(self.remember_port(port).name)

    def wifi_set(self, body):
        port = self.port_name(body)
        ssid = body.get("ssid")
        command = encode_wifi(ssid, body.get("password", ""))
        auto_open = self.flag(body, "autoOpen", True)
        with self.serial_operation():
            port = self.remember_port(port).name
            self.job.start("wifi_sending", "正在通过 USB 发送 Wi-Fi 设置。")
            try:
                result = self.usb.set_wifi(port, ssid, command, lambda: self.job.update(
                    "wifi_connecting", 35, "开发板已接受设置，正在连接 Wi-Fi。"))
                result["autoOpened"] = auto_open and open_admin(self.opener, result["url"])
                result["lanUser"] = LAN_USER
            except Exception as failure:
                error = str(failure) if isinstance(failure, OperationError) else "USB 配网中断，请检查开发板连接后重试。"
                self.job.finish(error, error=error)
                if isinstance(failure, OperationError):
                    raise
                raise OperationError(error, 502) from failure
            self.job.finish("开发板已连接局域网。", {key: result[key] for key in ("ok", "ip", "url", "autoOpened")})
            return result

    def open_url(self, body):
        if not open_admin(self.opener, body.get("url")):
            raise OperationError("无法启动默认浏览器，请复制地址后手动打开。", 502)
        return {"ok": True}

    def qr_status(self):
        return self.qr.snapshot()

    def qr_start(self, _body):
        return self.qr.start()

    def qr_cancel(self, _body):
        return self.qr.cancel()

    @staticmethod
    def dk_board_request(body, path, payload, timeout):
        ip, lan_code = body.get("ip", ""), body.get("lanCode", "")
        if not isinstance(ip, str) or not isinstance(lan_code, str):
            raise OperationError("请检查开发板地址和局域网访问口令。")
        try:
            return _board_request(ip, path, lan_code, method="POST", body=payload,
                                  content_type="application/json", timeout=timeout)
        except ValueError as error:
            raise OperationError(str(error), 400) from error
        except RuntimeError as error:
            raise OperationError("开发板 DK 请求失败。请检查连接、访问口令和固件是否支持新钥匙。", 502) from error

    def push_dk(self, body):
        mac = normalize_dk_mac(body.get("carMac"))
        if not mac:
            raise OperationError("车机 MAC 格式无效，请输入 12 位十六进制字符。")
        dk = normalize_dk(body.get("dk"))
        if not dk:
            raise OperationError("请输入 2 至 64 位十六进制 DK 密钥，字符数须为偶数。")
        slot = parse_uint(body.get("keySlot"), 255)
        if slot is None:
            raise OperationError("请输入 0 至 255 的密钥槽位。")
        addr_type = self.address_choice(body)
        if addr_type is None:
            raise OperationError("车机地址类型须为公开（0）或随机（1）。")
        protocol = parse_uint(body.get("protocol", 1), 255)
        if protocol is None:
            raise OperationError("新钥匙协议编号须为 0 至 255 的整数。")
        ip, lan_code = body.get("ip", ""), body.get("lanCode", "")
        if not isinstance(ip, str) or not isinstance(lan_code, str):
            raise OperationError("请检查开发板地址和局域网访问口令。")
        try:
            return push_dk_to_board(ip, lan_code, {
                "carMac": mac, "carAddrType": addr_type, "keySlot": slot, "dk": dk,
                "protocol": protocol, "expireTime": parse_expire_ms(body.get("expireTime")) or None, "activate": True,
            })
        except ValueError as error:
            raise OperationError(str(error), 400) from error
        except RuntimeError as error:
            raise OperationError(str(error), 502) from error

    @staticmethod
    def address_choice(body):
        value = body.get("carAddrType", -1)
        if value == -1 and type(value) is int:
            return -1
        return parse_uint(value, 1)

    def test_dk_auth(self, body):
        result = self.dk_board_request(body, "/api/dk/test-auth", b"", 35.0)
        if type(result.get("ok")) is not bool or not isinstance(result.get("stage"), str):
            raise OperationError("开发板未返回有效的新钥匙鉴权结果。", 502)
        return {key: result[key] for key in ("ok", "stage", "message", "status", "elapsedMs") if key in result}

    def push_key(self, body):
        family = body.get("keyFamily", "legacy")
        if family == "dk":
            return self.push_dk(body)
        if family != "legacy":
            raise OperationError("请选择老钥匙或新钥匙（DK）。")
        ip = body.get("ip", "")
        lan_code = body.get("lanCode", "")
        car_mac = body.get("carMac", "")
        owner_phone = body.get("ownerPhone", "")
        password_28 = body.get("password28Hex", "")
        ble_only = self.flag(body, "bleOnly", False)
        seed_path = (self.bundles.directory / self.bundles.seed["path"]) if self.bundles.seed is not None else None
        try:
            return push_legacy_key_to_board(
                ip=ip,
                lan_code=lan_code,
                car_mac=car_mac,
                owner_phone=owner_phone,
                password_28=password_28,
                ble_only=ble_only,
                seed_path=seed_path,
                car_addr_type=self.address_choice(body),
            )
        except ValueError as error:
            raise OperationError(str(error), 400) from error
        except RuntimeError as error:
            raise OperationError(str(error), 502) from error

    def shutdown(self):
        with self.serial_operation():
            self.closing = True
            self.qr.cancel()


class LocalServer(ThreadingHTTPServer):
    def __init__(self, wizard, resources):
        super().__init__(("127.0.0.1", 0), WizardHandler)
        self.wizard = wizard
        self.resources = resources
        self.host = f"127.0.0.1:{self.server_port}"
        self.origin = f"http://{self.host}"

    def handle_error(self, request, client_address):
        # Request details can contain credentials or codes.
        pass


class WizardHandler(BaseHTTPRequestHandler):
    timeout = 5

    def log_message(self, *args):
        pass

    def _same_origin(self):
        return (self.headers.get_all("Host") == [self.server.host]
                and self.headers.get_all("Origin") in (None, [self.server.origin])
                and self.headers.get("Sec-Fetch-Site") in (None, "none", "same-origin"))

    def _send(self, status, body, mime):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy", "default-src 'none'; script-src 'self'; style-src 'self'; "
                         "img-src 'self' data:; connect-src 'self'; base-uri 'none'; form-action 'none'; "
                         "frame-ancestors 'none'")
        self.end_headers()
        self.wfile.write(body)

    def _json(self, status, data):
        self._send(status, json.dumps(data, ensure_ascii=True).encode("ascii"), "application/json; charset=utf-8")

    def _error(self, status, message):
        self._json(status, {"ok": False, "error": message})

    def do_GET(self):
        if not self._same_origin():
            self._error(403, "仅允许从本地刷机助手访问。")
            return
        wizard = self.server.wizard
        try:
            if self.path in STATIC:
                name, mime = STATIC[self.path]
                self._send(200, (self.server.resources / "web" / name).read_bytes(), mime)
            elif self.path == "/api/info":
                self._json(200, wizard.info())
            elif self.path == "/api/ports":
                self._json(200, {"ports": [describe_port(port) for port in wizard.ports()]})
            elif self.path == "/api/job":
                self._json(200, wizard.job.snapshot())
            elif self.path == "/api/qr/status":
                self._json(200, wizard.qr_status())
            else:
                self._error(404, "找不到此页面。")
        except OSError:
            self._error(502, "无法读取本地资源或枚举串口。")

    def _body(self):
        if self.headers.get_content_type() != "application/json":
            raise OperationError("请求必须使用 application/json。", 415)
        lengths = self.headers.get_all("Content-Length", [])
        if self.headers.get("Transfer-Encoding") or len(lengths) != 1 or not re.fullmatch(r"[0-9]{1,5}", lengths[0]):
            raise OperationError("请求长度无效。")
        length = int(lengths[0])
        if not 1 <= length <= 8192:
            raise OperationError("请求长度无效。", 413)
        try:
            body = json.loads(self.rfile.read(length).decode("utf-8"))
        except (UnicodeError, ValueError, RecursionError) as error:
            raise OperationError("请求中的 JSON 无效。") from error
        if not isinstance(body, dict):
            raise OperationError("请求必须为 JSON 对象。")
        return body

    def do_POST(self):
        wizard = self.server.wizard
        tokens = self.headers.get_all("X-CSRF-Token", [])
        if (not self._same_origin() or len(tokens) != 1
                or not hmac.compare_digest(tokens[0].encode("latin-1"), wizard.token.encode("ascii"))):
            self.close_connection = True
            self._error(403, "本地会话校验失败，请刷新页面。")
            # Windows may reset a socket with unread POST bytes before the
            # browser sees the 403. Discard only a small, well-framed body.
            lengths = self.headers.get_all("Content-Length", [])
            if (not self.headers.get("Transfer-Encoding") and len(lengths) == 1
                    and re.fullmatch(r"[0-9]{1,5}", lengths[0]) and int(lengths[0]) <= 8192):
                try:
                    self.connection.settimeout(0.25)
                    self.rfile.read(int(lengths[0]))
                except OSError:
                    pass
            return
        actions = {"/api/detect": wizard.detect, "/api/flash": wizard.flash, "/api/usb/hello": wizard.hello,
                   "/api/usb/wifi-scan": wizard.scan, "/api/usb/wifi-set": wizard.wifi_set,
                   "/api/open-url": wizard.open_url, "/api/qr/start": wizard.qr_start,
                   "/api/qr/cancel": wizard.qr_cancel, "/api/board/push-key": wizard.push_key,
                   "/api/board/test-dk-auth": wizard.test_dk_auth}
        try:
            body = self._body()
            if self.path == "/api/shutdown":
                wizard.shutdown()
                try:
                    self._json(200, {"ok": True})
                finally:
                    self.server.shutdown()
            elif self.path in actions:
                result = actions[self.path](body)
                self._json(202 if self.path == "/api/flash" else 200, result)
            else:
                self._error(404, "找不到此功能。")
        except OperationError as error:
            self._error(error.status, str(error))
        except (OSError, TimeoutError):
            self._error(502, "本地设备连接中断，请检查 USB 连接后重试。")
        except Exception:
            self._error(500, "操作未完成，请重试。")


def self_check():
    summary = {"ok": False}
    try:
        import esptool
        import serial
        from esptool.loader import StubFlasher
        from esptool.targets import ESP32C3ROM, ESP32S3ROM

        import hardware

        summary.update(esptool=esptool.__version__, pyserial=serial.VERSION)
        for chip in (ESP32C3ROM, ESP32S3ROM):
            stub = StubFlasher(chip.__new__(chip))
            if not stub.text:
                raise ValueError("Missing esptool stub data")
        summary["esptoolStubs"] = 2
        for name, _ in STATIC.values():
            if not (RESOURCE_ROOT / "web" / name).read_bytes():
                raise ValueError(f"Empty web/{name}")
        summary["web"] = [f"web/{name}" for name, _ in STATIC.values()]
        bundles = FirmwareBundles(RESOURCE_ROOT / "firmware-bundles")
        qr_check = WatchQrSessionManager(RESOURCE_ROOT / "watch-assets").selftest()
        seed_meta = (
            {"seedHeader": "BYDSEED1"}
            if bundles.seed is not None
            else {"seedMode": "builtin", "seedRequired": False}
        )
        summary.update(profiles=list(bundles.profiles), firmwareBinaries=bundles.verify_all(),
                       **seed_meta, verification=["size", "sha256"],
                       watchQr=qr_check["cipherAndChannel"], ok=True)
    except Exception as error:
        summary["error"] = str(error)
    print(json.dumps(summary, ensure_ascii=True), flush=True)
    return 0 if summary["ok"] else 1


def main():
    parser = argparse.ArgumentParser(description="QCBY ESP32 刷机与 USB 配网助手")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--no-browser", action="store_true", help="只启动本地服务并输出地址")
    mode.add_argument("--self-check", action="store_true", help="校验依赖、网页与固件文件")
    options = parser.parse_args()
    if options.self_check:
        return self_check()
    if DEPENDENCY_ERROR:
        print(f"Install requirements.txt before running the wizard: {DEPENDENCY_ERROR}", file=sys.stderr, flush=True)
        return 1

    try:
        bundles = FirmwareBundles(RESOURCE_ROOT / "firmware-bundles")
        with LocalServer(Wizard(bundles), RESOURCE_ROOT) as server:
            url = server.origin + "/"
            print(url, flush=True)
            if not options.no_browser:
                try:
                    webbrowser.open(url)
                except Exception:
                    pass
            try:
                server.serve_forever(poll_interval=0.2)
            except KeyboardInterrupt:
                pass
    except (ManifestError, OSError) as error:
        print(str(error), file=sys.stderr, flush=True)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
