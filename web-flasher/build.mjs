import { build } from "esbuild";
import { readFile, writeFile, mkdir } from "node:fs/promises";
import { boards, prepare } from "./firmware.js";

const text = path => readFile(path, "utf8");
const source = "../pc-flasher/firmware-bundles/";
const manifest = JSON.parse(await text(source + "manifest.json"));
const profiles = {};
let version;
if (!manifest.profiles?.length) throw Error("清单中没有固件方案");
for (const profile of manifest.profiles) {
  const id = profile.id;
  if (!Object.hasOwn(boards, id) || profiles[id]) throw Error("未知或重复的方案 " + id);
  for (const file of profile.files) {
    if (!file.path.startsWith(id + "/") || !/^[a-z_0-9.-]+\.bin$/.test(file.path.slice(id.length + 1))) {
      throw Error("无效的固件路径");
    }
    file.base64 = await readFile(source + file.path, "base64");
  }
  const files = await prepare(profile);
  const app = Buffer.from(files[3].data);
  const appVersion = app.toString("ascii", 48, 80).split("\0")[0];
  if (!/^v[\w.-]+$/.test(appVersion) || (version && version !== appVersion)) {
    throw Error("应用镜像版本不一致");
  }
  version = appVersion;
  profiles[id] = profile;
}

const licenses = ["../LICENSE", "node_modules/@espressif/esptool-js/LICENSE",
  "node_modules/esp-flasher-stub/LICENSE-MIT", "node_modules/atob-lite/LICENSE.md",
  "node_modules/pako/LICENSE"];
const notices = await Promise.all(licenses.map(async path => path + "\n" + await text(path)));
const js = await build({
  entryPoints: ["app.js"], bundle: true, minify: true, write: false, format: "iife",
  target: "es2022", legalComments: "inline",
});
const styles = await text("style.css");
const html = (await text("index.html"))
  .replace("/* STYLES */", () => styles)
  .replace("VERSION", version)
  .replace("LICENSES", () => notices.join("\n\n").replaceAll("&", "&amp;").replaceAll("<", "&lt;"))
  .replace("PROFILES", () => JSON.stringify(profiles).replaceAll("<", "\\u003c"))
  .replace("/* SCRIPT */", () => js.outputFiles[0].text);
await mkdir("dist", {recursive: true});
await writeFile("dist/byd-vehicle-control-web-flasher.html", html);
console.log("byd-vehicle-control-web-flasher.html", version, Object.keys(profiles));
