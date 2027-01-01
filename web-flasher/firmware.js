// Only write the four release images. The NVS region (0x9000–0xdfff) is excluded.
const layout = [
  ["bootloader.bin", 0x0000, 0x8000],
  ["partition-table.bin", 0x8000, 0x9000],
  ["ota_data_initial.bin", 0xe000, 0x10000],
  ["app.bin", 0x10000, 0x1b0000],
];

export const boards = {
  "c3-bleonly": { chip: "ESP32-C3", id: 5, label: "ESP32-C3", detail: "纯蓝牙 · 裸板" },
  "c3-4g-ble": { chip: "ESP32-C3", id: 5, label: "ESP32-C3 + ML307A", detail: "蓝牙 + 4G 模组" },
  "s3-bleonly": { chip: "ESP32-S3", id: 9, label: "ESP32-S3", detail: "纯蓝牙 · 裸板" },
};

export async function prepare(profile) {
  const board = boards[profile.id];
  if (!board || profile.files.length !== layout.length ||
      profile.chip !== board.chip.toLowerCase().replace("-", "") ||
      profile.has4g !== (profile.id === "c3-4g-ble") || profile.flashSize !== "4MB") {
    throw Error("固件方案与板型不匹配。");
  }

  const files = [];
  for (const [name, address, end] of layout) {
    const image = profile.files.find(item => item.path === profile.id + "/" + name);
    if (!image || Number(image.offset) !== address || !image.size || address + image.size > end) {
      throw Error(name + " 分区布局不匹配。");
    }
    const data = Uint8Array.from(atob(image.base64), c => c.charCodeAt(0));
    const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", data));
    const sha = Array.from(digest, byte => byte.toString(16).padStart(2, "0")).join("");
    if (data.length !== image.size || sha !== image.sha256.toLowerCase()) {
      throw Error(name + " 校验失败，请重新获取网页。");
    }
    if (name === "bootloader.bin" || name === "app.bin") {
      if (data.length < 24 || data[0] !== 0xe9 || new DataView(data.buffer).getUint16(12, true) !== board.id) {
        throw Error(name + " 与目标芯片不匹配。");
      }
    }
    files.push({ address, data });
  }
  return files;
}

export async function inspect(loader, profile, files) {
  await loader.main();
  const chip = loader.chip;
  if (chip.CHIP_NAME !== boards[profile.id].chip) {
    throw Error("检测到 " + chip.CHIP_NAME + "，请核对所选板型。");
  }
  const info = await loader.getSecurityInfo();
  if (loader.secureDownloadMode || info.parsedFlags.SECURE_BOOT_EN || info.flashCryptCnt !== 0) {
    throw Error("此开发板启用了安全保护，网页助手只支持普通开发板。");
  }
  const size = await loader.detectFlashSize();
  if (!size || !(loader.flashSizeBytes(size) >= 4 * 1024 * 1024)) {
    throw Error("无法确认 Flash 容量达到 4 MB。");
  }
  const major = await chip.getMajorChipVersion(loader);
  const minor = await chip.getMinorChipVersion(loader);
  const revision = major * 100 + minor;
  for (const { data } of [files[0], files[3]]) {
    const header = new DataView(data.buffer);
    const min = header.getUint16(15, true);
    const max = header.getUint16(17, true);
    if (!Number.isInteger(revision) || revision < min || (max && revision > max)) {
      throw Error("芯片修订版本不在固件支持范围内。");
    }
  }
  return chip.CHIP_NAME + " v" + major + "." + minor + " · " + size;
}

export async function flash(loader, files, reportProgress) {
  await loader.writeFlash({
    fileArray: files, flashMode: "keep", flashFreq: "keep", flashSize: "keep",
    compress: true, eraseAll: false, reportProgress,
  });
}
