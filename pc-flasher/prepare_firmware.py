"""Prepare the desktop wizard's firmware from the matching Android release."""
import hashlib
import io
import re
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

from bundles import FirmwareBundles, ManifestError, RESOURCE_ROOT
from flasher_app import VERSION

APK = "vehicle-control.apk"
RELEASE = f"https://github.com/Ling-G/byd-vehicle-control/releases/download/v{VERSION}"


def download(name):
    return subprocess.check_output([
        "curl", "--fail", "--silent", "--show-error", "--location", "--proto", "=https",
        "--connect-timeout", "15", "--max-time", "180", f"{RELEASE}/{name}",
    ])


def prepare(target):
    if target.exists():
        marker = target / ".release"
        if marker.exists() and marker.read_text().strip() != VERSION:
            raise ManifestError("缓存版本与助手不一致。请移走 firmware-bundles 目录后重试。")
        FirmwareBundles(target).verify_all()
        return

    print(f"正在从项目 v{VERSION} 发布包准备固件…", file=sys.stderr)
    checksums = download("SHA256SUMS.txt").decode("utf-8-sig")
    hashes = re.findall(r"^([0-9a-fA-F]{64})[ \t]+\*?vehicle-control\.apk\r?$", checksums, re.M)
    if len(hashes) != 1:
        raise ManifestError("发布清单中缺少唯一的 vehicle-control.apk 校验值。")
    apk = download(APK)
    if hashlib.sha256(apk).hexdigest() != hashes[0].lower():
        raise ManifestError("发布包 SHA-256 不符，已停止。")

    # Stage beside the destination. Only copy paths validated by FirmwareBundles.
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp, zipfile.ZipFile(io.BytesIO(apk)) as archive:
        stage = Path(tmp) / target.name
        stage.mkdir()
        prefix = "assets/firmware-bundles/"
        (stage / "manifest.json").write_bytes(archive.read(prefix + "manifest.json"))
        bundles = FirmwareBundles(stage)
        for entry in bundles.entries():
            path = stage / entry["path"]
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(archive.read(prefix + entry["path"]))
        bundles.verify_all()
        (stage / ".release").write_text(VERSION + "\n")
        stage.rename(target)


if __name__ == "__main__":
    try:
        prepare(RESOURCE_ROOT / "firmware-bundles")
    except (ValueError, OSError, KeyError, subprocess.CalledProcessError, zipfile.BadZipFile) as error:
        sys.exit(f"固件准备失败：{error} 请参阅 pc-flasher/macos.md。")
