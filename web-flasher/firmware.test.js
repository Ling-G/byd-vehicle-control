import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import { test } from "node:test";
import { inflateSync } from "node:zlib";
import { ESPLoader, getStubJsonByChipName } from "@espressif/esptool-js";
import { boards, flash, inspect, prepare } from "./firmware.js";

const source = "../pc-flasher/firmware-bundles/";
const { profiles } = JSON.parse(await readFile(source + "manifest.json"));
for (const profile of profiles) {
  for (const image of profile.files) image.base64 = await readFile(source + image.path, "base64");
}
const c3 = profiles.find(profile => profile.id === "c3-bleonly");
const files = await prepare(c3);

// Keep esptool's compression, progress reporting, and MD5 comparison. Simulate the device.
function device(name = "ESP32-C3") {
  const loader = new ESPLoader({
    baudrate: 115200, transport: { trace() {}, getInfo() { return ""; } },
    terminal: { clean() {}, write() {}, writeLine() {} },
  });
  loader.chip = {
    CHIP_NAME: name, BOOTLOADER_FLASH_OFFSET: 0,
    getMajorChipVersion: () => 0, getMinorChipVersion: () => 3,
  };
  loader.main = async () => {};
  loader.detectFlashSize = async () => "4MB";
  loader.getSecurityInfo = async () => ({ parsedFlags: { SECURE_BOOT_EN: false }, flashCryptCnt: 0 });
  loader.IS_STUB = true;
  loader.FLASH_WRITE_SIZE = 16384;
  const memory = new Map();
  let chunks;
  loader.flashDeflBegin = async (_, length, address) => {
    chunks = [];
    memory.set(address, chunks);
    return Math.ceil(length / loader.FLASH_WRITE_SIZE);
  };
  loader.flashDeflBlock = async block => chunks.push(block);
  loader.flashDeflFinish = async () => {};
  loader.flashMd5sum = async address =>
    createHash("md5").update(inflateSync(Buffer.concat(memory.get(address)))).digest("hex");
  loader.eraseFlash = () => assert.fail("unexpected full erase");
  return { loader, memory };
}

for (const id of Object.keys(boards)) {
  test(id + " verifies and writes exactly four release images", async () => {
    const profile = profiles.find(profile => profile.id === id);
    const { loader, memory } = device(boards[id].chip);
    assert.ok(await getStubJsonByChipName(boards[id].chip, 3));
    const images = await prepare(profile);
    await inspect(loader, profile, images);
    assert.equal(memory.size, 0);
    let last;
    await flash(loader, images, (index, written, total) => { last = [index, written, total]; });
    assert.deepEqual(last, [3, images[3].data.length, images[3].data.length]);
    assert.deepEqual([...memory.keys()], [0, 0x8000, 0xe000, 0x10000]);
    for (const { address, data } of images) {
      assert.deepEqual(inflateSync(Buffer.concat(memory.get(address))), Buffer.from(data));
    }
  });
}

test("rejects a damaged image, NVS overlap, wrong profile or missing file", async () => {
  for (const change of [
    p => p.files[0].sha256 = "0".repeat(64),
    p => p.files[2].offset = "0x9000",
    p => p.has4g = true,
    p => p.files.pop(),
  ]) {
    const copy = structuredClone(c3);
    change(copy);
    await assert.rejects(prepare(copy));
  }
});

test("rejects mismatched, protected and undersized boards before writing", async () => {
  for (const change of [
    l => l.chip.CHIP_NAME = "ESP32-S3",
    l => l.chip.getMinorChipVersion = () => 2,
    l => l.chip.getMajorChipVersion = () => 2,
    l => l.secureDownloadMode = true,
    l => l.getSecurityInfo = () => ({ parsedFlags: { SECURE_BOOT_EN: true }, flashCryptCnt: 0 }),
    l => l.getSecurityInfo = () => ({ parsedFlags: {}, flashCryptCnt: 1 }),
    l => l.detectFlashSize = () => "2MB",
    l => l.detectFlashSize = () => undefined,
  ]) {
    const { loader, memory } = device();
    change(loader);
    await assert.rejects(inspect(loader, c3, files));
    assert.equal(memory.size, 0);
  }
});

test("MD5 mismatch stops before the next partition", async () => {
  const { loader, memory } = device();
  loader.flashMd5sum = async () => "0".repeat(32);
  await assert.rejects(flash(loader, files), /MD5/);
  assert.deepEqual([...memory.keys()], [0]);
});
