import hashlib
import json
import re
import sys
from pathlib import Path


RESOURCE_ROOT = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent))
PROFILE_CHIPS = {
    "c3-4g-ble": "esp32c3",
    "c3-bleonly": "esp32c3",
    "s3-bleonly": "esp32s3",
}
IMAGE_NAMES = ("bootloader.bin", "partition-table.bin", "ota_data_initial.bin", "app.bin")


class ManifestError(ValueError):
    pass


class FirmwareBundles:
    def __init__(self, directory):
        self.directory = Path(directory).resolve()
        try:
            manifest = json.loads((self.directory / "manifest.json").read_text(encoding="utf-8"))
            profiles = manifest["profiles"]
            self.profiles = {profile["id"]: profile for profile in profiles}
            if len(profiles) != len(PROFILE_CHIPS) or self.profiles.keys() != PROFILE_CHIPS.keys():
                raise ManifestError("固件清单必须包含三个指定方案。")
            self.seed = manifest.get("seed")
            if self.seed is not None:
                self._check_entry(self.seed, "bydseed.bin")
                if int(self.seed["offset"], 16) != 0x350000:
                    raise ManifestError("bydseed.bin 的地址必须为 0x350000。")
            for profile_id, profile in self.profiles.items():
                self._check_profile(profile_id, profile)
        except (OSError, KeyError, TypeError, AttributeError, ValueError) as error:
            if isinstance(error, ManifestError):
                raise
            raise ManifestError("无法读取固件清单或清单格式无效。") from error

    def _check_profile(self, profile_id, profile):
        if (profile["chip"] != PROFILE_CHIPS[profile_id]
                or profile["has4g"] is not (profile_id == "c3-4g-ble")
                or not isinstance(profile["name"], str) or not isinstance(profile["description"], str)
                or profile["flashMode"] not in ("dio", "qio", "dout", "qout")
                or profile["flashFreq"] not in ("20m", "26m", "40m", "80m")
                or profile["flashSize"] != "4MB"):
            raise ManifestError(f"固件方案配置无效（{profile_id}）。")
        images = {entry["path"]: entry for entry in profile["files"]}
        if len(profile["files"]) != len(IMAGE_NAMES) or len(images) != len(IMAGE_NAMES):
            raise ManifestError(f"固件文件数量不正确（{profile_id}）。")
        for name in IMAGE_NAMES:
            path = f"{profile_id}/{name}"
            self._check_entry(images[path], path)
        end = 0
        ordered = (*images.values(), self.seed) if self.seed is not None else tuple(images.values())
        for entry in sorted(ordered, key=lambda item: int(item["offset"], 16)):
            offset = int(entry["offset"], 16)
            if offset < end or offset % 4096 or offset + entry["size"] > 4 * 1024 * 1024:
                raise ManifestError(f"固件分区重叠或超出范围（{profile_id}）。")
            end = offset + entry["size"]

    @staticmethod
    def _check_entry(entry, expected_path):
        if (entry["path"] != expected_path or type(entry["size"]) is not int or entry["size"] <= 0
                or not re.fullmatch(r"0x[0-9a-fA-F]+", entry["offset"])
                or not re.fullmatch(r"[0-9a-fA-F]{64}", entry["sha256"])):
            raise ManifestError(f"固件文件清单无效（{expected_path}）。")

    def verify(self, entry):
        name = entry["path"]
        path = (self.directory / name).resolve()
        try:
            if not path.is_relative_to(self.directory):
                raise ManifestError(f"固件文件路径无效（{name}）。")
            payload = path.read_bytes()
        except OSError as error:
            raise ManifestError(f"无法读取固件文件（{name}）。") from error
        if len(payload) != entry["size"]:
            raise ManifestError(f"固件文件大小不符（{name}）。")
        if hashlib.sha256(payload).hexdigest() != entry["sha256"].lower():
            raise ManifestError(f"固件文件 SHA-256 不符（{name}）。")
        if name == "bydseed.bin" and not payload.startswith(b"BYDSEED1"):
            raise ManifestError("bydseed.bin 缺少 BYDSEED1 标头。")
        return payload

    def entries(self):
        entries = [entry for profile in self.profiles.values() for entry in profile["files"]]
        if self.seed is not None:
            entries.append(self.seed)
        return entries

    def verify_all(self):
        entries = self.entries()
        for entry in entries:
            self.verify(entry)
        return len(entries)
