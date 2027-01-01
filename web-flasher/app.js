import { ESPLoader, Transport } from "@espressif/esptool-js";
import { boards, prepare, inspect, flash } from "./firmware.js";

const profiles = JSON.parse(document.querySelector("#profiles").textContent);
const choices = document.querySelector("#boards");
const action = document.querySelector("#action");
const cancel = document.querySelector("#cancel");
const status = document.querySelector("#status");
const progress = document.querySelector("progress");
const version = document.querySelector(".version").textContent;
let selected = Object.keys(boards).find(id => profiles[id]);
let session;
let writing = false;

function show(message, tone = "") {
  status.textContent = message;
  status.dataset.tone = tone;
}

document.querySelector("#chip").textContent = boards[selected].chip.slice(-2);
for (const [id, board] of Object.entries(boards)) {
  if (!profiles[id]) continue;
  const label = document.createElement("label");
  label.innerHTML = '<input type="radio" name="board"><b></b><span></span>';
  label.querySelector("b").textContent = board.label;
  label.querySelector("span").textContent = board.detail;
  const input = label.querySelector("input");
  input.checked = selected === id;
  input.onchange = () => {
    selected = id;
    document.querySelector("#chip").textContent = board.chip.slice(-2);
  };
  choices.append(label);
}

if (window.isSecureContext && navigator.serial?.requestPort && window.crypto?.subtle) {
  show("连接会重置开发板并识别芯片。确认后才会写入。");
  action.disabled = false;
} else {
  show("当前环境不支持串口。请用桌面版 Chrome 或 Edge 直接打开下载的 HTML，或使用 HTTPS / localhost。", "error");
}

async function closePort() {
  cancel.hidden = true;
  action.disabled = true;
  progress.hidden = true;
  const { loader, transport } = session;
  session = undefined;
  try {
    if (loader.chip) await loader.after("hard_reset");
  } catch {
    show(status.textContent + " 如未启动，请按 RESET。", status.dataset.tone);
  }
  try {
    await transport.disconnect();
  } catch {
    show(status.textContent + " 请重新插拔 USB。", status.dataset.tone);
  }
  choices.disabled = action.disabled = false;
  action.textContent = "连接开发板";
}

async function connect() {
  choices.disabled = action.disabled = true;
  show("请在浏览器弹窗中选择开发板的 USB 串口。");
  try {
    const port = await navigator.serial.requestPort();
    const transport = new Transport(port);
    const loader = new ESPLoader({
      transport, baudrate: 115200, romBaudrate: 115200,
      terminal: { clean() {}, write() {}, writeLine() {} },
    });
    session = { loader, transport };
    show("正在校验固件并识别芯片，请保持连接…");
    const profile = profiles[selected];
    session.files = await prepare(profile);
    const device = await inspect(loader, profile, session.files);
    show("已识别 " + device + "。将写入 " + version + " " + boards[selected].detail +
         "，覆盖原程序和分区表。请确认已备份。");
    cancel.hidden = false;
    action.disabled = false;
    action.textContent = "确认写入";
  } catch (error) {
    if (session) {
      show("未写入。" + error.message + " 请检查串口与板型。", "error");
      await closePort();
    } else {
      show(error.name === "NotFoundError" ? "已取消选择，未写入。" : "无法打开串口。 " + error.message);
      action.disabled = choices.disabled = false;
    }
  }
}

async function write() {
  writing = true;
  action.disabled = true;
  cancel.hidden = true;
  progress.hidden = false;
  progress.value = 0;
  action.textContent = "正在写入…";
  show("请勿断电、拔线或关闭网页。");
  const { loader, files } = session;
  const bytes = files.reduce((sum, file) => sum + file.data.length, 0);
  try {
    await flash(loader, files, (index, written, total) => {
      const done = files.slice(0, index).reduce((sum, file) => sum + file.data.length, 0);
      progress.value = Math.floor(100 * (done + files[index].data.length * written / total) / bytes);
      show("写入与校验 " + progress.value + "% · 第 " + (index + 1) + " / 4 个镜像，请勿断电。");
    });
    show(version + " 写入和校验完成。请等待重启，再用电脑助手或安卓 OTG 配网。", "ok");
  } catch (error) {
    show("刷写未完成，开发板可能无法启动。请进入下载模式后重新刷写。 " + error.message, "error");
  } finally {
    await closePort();
    writing = false;
  }
}

action.onclick = () => session ? write() : connect();
cancel.onclick = () => {
  show("已取消，未写入。");
  return closePort();
};
window.addEventListener("beforeunload", event => {
  if (writing) {
    event.preventDefault();
    event.returnValue = true;
  }
});
