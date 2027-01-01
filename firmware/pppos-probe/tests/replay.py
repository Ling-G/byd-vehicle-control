"""Run real monitor decisions with simulated inputs. No board or ESP-IDF required."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MAIN = HERE.parent / "main"
BASE = "f1cdbc8816faa40319617142c7636408e40cdc71"


def block(text, start, end):
    """Isolate hardware-independent code by declaration, never by line number."""
    first = text.index(start)
    return text[first:text.index(end, first)]


def replay(main, mode="scenarios"):
    monitor = (main / "ble_monitor.c").read_text()
    proximity = (main / "ble_proximity.c").read_text()
    wifi = (main / "local_wifi.c").read_text()
    parts = [
        (HERE / "host.h").read_text(),
        block(proximity, "void ble_automation_config_defaults(", "bool ble_normalize_address("),
        block(proximity, "int ble_device_find(", "int ble_device_put("),
        block(proximity, "void ble_proximity_init(", "static ble_crossing_t hold_signal("),
        block(monitor, "#define BLE_AUTO_COMMAND_US", "#define BLE_PAIRING_DURATION_MS"),
        block(monitor, "typedef enum {\n    SCAN_MODE_OFF", "static const char *const TAG"),
        block(monitor, "static struct {\n    bool synced", "static void end_pairing_locked("),
        block(monitor, "static int64_t signal_timeout_ms_locked(", "static void release_nearby_locked("),
        block(monitor, "static int mark_index(", "static ble_peer_link_t *link_by_handle_locked("),
        block(monitor, "static int link_slot_locked(", "static unsigned car_limit_locked("),
        block(monitor, "static void reset_session_locked(", "#if CONFIG_IDF_TARGET_ESP32S3"),
        block(monitor, "static ble_auto_request_t door_request_locked(", "static void attach_peer_locked("),
        block(monitor, "static void select_latest_phone_locked(", "static bool is_default_device_name("),
        block(monitor, "static bool sample_expired_locked(", "static void record_nearby_locked("),
        block(monitor, "uint32_t ble_monitor_preconnect_session(", "bool ble_monitor_pairing("),
        block(monitor, "static const char *boot_source_issue_locked(", "static void poll_peer_on_host("),
        block(monitor, "static const char *ac_signal_locked(", "#if CONFIG_IDF_TARGET_ESP32S3"),
        block(wifi, "static bool load_radio_settings(", "esp_err_t local_wifi_set_auto_on_power_up("),
        "#define main regression_main" if mode != "scenarios" else "",
        (HERE / "scenarios.c").read_text(),
    ]
    if mode != "scenarios":
        parts += ["#undef main", (HERE / f"{mode}.c").read_text()]
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "esp_err.h").write_text("typedef int esp_err_t;\n")
        (root / "replay.c").write_text("\n".join(parts))
        cmd = [os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Werror", "-I.", "-I", main]
        subprocess.run([*cmd, "replay.c", "-o", "replay"], cwd=root, check=True)
        inputs = None
        if mode == "cases":
            from search import DEV
            inputs = "".join(f"{trace} {int(expected)}\n" for trace, expected in DEV.values())
        return subprocess.run(["./replay"], cwd=root, input=inputs, text=True).returncode


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compare", action="store_true", help="also run the upstream v2.4.4 baseline")
    parser.add_argument("--mode", choices=["scenarios", "cases", "study", "proof", "passby"], default="scenarios")
    args = parser.parse_args()
    if args.mode in ("proof", "passby") and args.compare:
        parser.error(f"{args.mode} uses current policy definitions")
    if args.compare:
        print("Upstream v2.4.4 (known failures expected)", flush=True)
        with tempfile.TemporaryDirectory() as tmp:
            for name in ["ble_monitor.c", "ble_monitor.h", "ble_proximity.c", "ble_proximity.h", "local_wifi.c"]:
                (Path(tmp) / name).write_bytes(subprocess.check_output(
                    ["git", "show", f"{BASE}:./{name}"], cwd=MAIN))
            if replay(Path(tmp), args.mode) not in (0, 1):
                raise SystemExit("Baseline aborted")
    print("Working tree", flush=True)
    raise SystemExit(replay(MAIN, args.mode))
