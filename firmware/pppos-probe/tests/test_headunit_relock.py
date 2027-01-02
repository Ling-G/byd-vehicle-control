"""Compile the actual lock monitor decision functions with synthetic inputs.

Usage (no ESP-IDF, board or vehicle needed):
    python3 firmware/pppos-probe/tests/test_headunit_relock.py
"""
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MAIN = HERE.parent / "main"


def block(source, start, end):
    """Extract hardware-independent production functions by declaration."""
    start_at = source.index(start)
    return source[start_at:source.index(end, start_at)]


def main():
    monitor = (MAIN / "ble_monitor.c").read_text()
    proximity = (MAIN / "ble_proximity.c").read_text()
    parts = [
        (HERE / "lock_host.h").read_text(),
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
        "#define HAS_MANUAL_CALLBACK" if "void ble_monitor_on_manual_control(" in monitor else "",
        (HERE / "headunit_relock.c").read_text(),
    ]
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "esp_err.h").write_text("typedef int esp_err_t;\n")
        (root / "monitor_test.c").write_text("\n".join(parts))
        subprocess.run([
            os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Werror",
            "-Wno-unused-function", "-I.", "-I", str(MAIN),
            "monitor_test.c", "-o", "monitor_test",
        ], cwd=root, check=True)
        subprocess.run(["./monitor_test"], cwd=root, check=True)


if __name__ == "__main__":
    main()
