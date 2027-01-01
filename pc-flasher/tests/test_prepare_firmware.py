import hashlib
import io
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

from bundles import FirmwareBundles, ManifestError, RESOURCE_ROOT
from prepare_firmware import VERSION, prepare


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.target = Path(tmp.name) / "firmware-bundles"

    def release(self, corrupt=None):
        source = RESOURCE_ROOT / "firmware-bundles"
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as apk:
            for name in ["manifest.json", *(entry["path"] for entry in FirmwareBundles(source).entries())]:
                data = b"invalid" if name == corrupt else (source / name).read_bytes()
                apk.writestr("assets/firmware-bundles/" + name, data)
            apk.writestr("assets/firmware-bundles/unused", b"unrelated")
        payload = stream.getvalue()
        digest = hashlib.sha256(payload).hexdigest()
        return [f"{digest}  vehicle-control.apk\r\n".encode(), payload]

    @patch("prepare_firmware.download")
    def test_staged_install_and_offline_reuse(self, download):
        download.side_effect = self.release()
        prepare(self.target)
        self.assertEqual(FirmwareBundles(self.target).verify_all(), 12)
        self.assertFalse((self.target / "unused").exists())
        self.assertEqual((self.target / ".release").read_text().strip(), VERSION)
        prepare(self.target)
        self.assertEqual(download.call_count, 2)

    @patch("prepare_firmware.download")
    def test_apk_and_partition_failures_leave_no_cache(self, download):
        for release in [[b"missing"], [b"0" * 64 + b"  vehicle-control.apk", b"bad"],
                        self.release("c3-bleonly/app.bin")]:
            download.side_effect = release
            with self.assertRaises(ManifestError):
                prepare(self.target)
            self.assertFalse(self.target.exists())

    @patch("prepare_firmware.download")
    def test_do_not_replace_local_data_or_use_stale_release(self, download):
        self.target.mkdir()
        marker = self.target / ".release"
        marker.write_text("older")
        with self.assertRaisesRegex(ManifestError, "版本"):
            prepare(self.target)
        self.assertEqual(marker.read_text(), "older")
        marker.unlink()
        with self.assertRaises(ManifestError):
            prepare(self.target)
        download.assert_not_called()
