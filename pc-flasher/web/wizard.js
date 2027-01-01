"use strict";

const $ = id => document.getElementById(id);
const delay = ms => new Promise(resolve => setTimeout(resolve, ms));
const state = {step: 1, busy: false, refreshing: false, closed: false, bundles: [],
  port: "", board: null, chip: "", bundle: "", autoTried: new Set(), ssid: "", result: null,
  lanUser: "admin", qrPoll: null, qrApplied: false, fromStep4: false, dkMaterial: null,
  dkBoard: null, keyMac: {legacy: "", dk: ""}, keyTab: "legacy"};

async function api(path, body) {
  const options = {cache: "no-store", mode: "same-origin"};
  if (body !== undefined) {
    options.method = "POST";
    options.headers = {"Content-Type": "application/json", "X-CSRF-Token": state.token};
    options.body = JSON.stringify(body);
  }
  let response;
  try {
    response = await fetch(`/api/${path}`, options);
  } catch {
    throw new Error("无法连接本地刷机助手。请确认助手仍在运行。");
  }
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || "操作未完成，请重试。");
  return result;
}

function message(text = "", error = false) {
  $("notice").textContent = text;
  $("notice").hidden = !text;
  $("notice").classList.toggle("error", error);
}

function updateControls() {
  const locked = state.busy || state.closed || !state.token;
  const selected = !!$("ports").value;
  for (const id of ["ports", "refresh", "shutdown", "seed", "erase", "skip-flash", "back-flash",
    "back-wifi", "retry-usb", "wifi-port", "refresh-usb", "open-online", "online-to-qr", "copy-online-code", "scan", "write-wifi",
    "open-admin", "back-done", "goto-qr", "goto-qr-direct", "qr-start", "qr-cancel", "push-key",
    "back-qr", "copy-user", "key-family", "back-to-key"]) {
    if ($(id)) $(id).disabled = locked;
  }
  for (const id of ["detect", "skip-connect"]) $(id).disabled = locked || !selected;
  $("flash").disabled = locked || !state.bundle;
  $("copy-code").disabled = locked || !state.result?.lanCode;
  $("firmware").disabled = locked;
  for (const field of $("key-form").querySelectorAll("input,select")) field.disabled = locked;
  if ($("key-lan-group")) $("key-lan-group").hidden = $("key-hotspot").checked;
}

async function run(action) {
  if (state.busy || state.closed || !state.token) return;
  message();
  state.busy = true;
  updateControls();
  try {
    await action();
  } catch (error) {
    message(error.message, true);
  } finally {
    state.busy = false;
    updateControls();
  }
}

function step(number) {
  if (state.step === 6 && number !== 6) showDevice();
  state.step = number;
  document.body.classList.toggle("finished", number === 6);
  for (const item of document.querySelectorAll("[data-index]")) {
    const index = Number(item.dataset.index);
    const skippedSetup = number >= 5 && !state.fromStep4 && index < 5;
    const done = !skippedSetup && index < number && (index !== 2 || state.flashed);
    item.classList.toggle("done", done);
    item.querySelector(".step-index").textContent = done ? "✓" : index;
    if (index === number) item.setAttribute("aria-current", "step");
    else item.removeAttribute("aria-current");
    $(`step-${index}`).hidden = index !== number;
  }
  $(`title-${number}`).focus({preventScroll: true});
}

function chipName(chip) {
  return ({esp32c3: "ESP32-C3", esp32s3: "ESP32-S3"})[chip] || chip.toUpperCase();
}

function showDevice() {
  $("device-summary").textContent = [state.port, state.chip && chipName(state.chip)].filter(Boolean).join(" · ")
    || "等待开发板连接";
}

function button(id, action) {
  $(id).addEventListener("click", () => run(action));
}

async function refreshPorts(tryDetection) {
  if (state.step !== 1 || state.closed || state.refreshing) return;
  state.refreshing = true;
  let autoPort;
  try {
    const {ports} = await api("ports");
    if (state.step !== 1 || state.closed) return;
    const ordered = [...ports].sort((a, b) => portPriority(b) - portPriority(a));
    const native = ordered.filter(port => port.nativeUsb);
    const likely = ordered.filter(port => port.likelyEsp);
    autoPort = native.length === 1 ? native[0].device : likely.length === 1 ? likely[0].device : "";
    const preferred = $("ports").value || state.port;
    const current = ordered.some(port => port.device === preferred) ? preferred : autoPort;
    const signature = JSON.stringify(ordered);
    if (state.portSignature !== signature) {
      state.portSignature = signature;
      $("ports").replaceChildren(new Option(ordered.length ? "请选择串口" : "未找到串口", ""));
      for (const port of ordered) $("ports").add(portOption(port));
      $("ports").value = current;
      for (const attempted of state.autoTried) {
        if (!ordered.some(port => port.device === attempted)) state.autoTried.delete(attempted);
      }
    }
    $("port-status").textContent = ordered.length ? `找到 ${ordered.length} 个串口` : "等待 USB";
    updateControls();
  } finally {
    state.refreshing = false;
  }
  // A probe can reset a board. On macOS wait for an explicit click.
  if (tryDetection && autoPort && !autoPort.startsWith("/dev/") &&
      autoPort === $("ports").value && !state.autoTried.has(autoPort)) {
    await run(detect);
  }
}

function portPriority(port) {
  return port.nativeUsb ? 3 : port.vid === 0x303a ? 2 : Number(port.likelyEsp);
}

function portOption(port) {
  const hint = port.nativeUsb ? " · 原生 USB" : port.usbBridge ? " · USB 转串口（UART）" : "";
  return new Option(`${port.device}${hint} — ${port.description || "串口"}`, port.device);
}

async function refreshWifiPorts(showResult = false) {
  const field = $("wifi-port");
  field.replaceChildren(new Option(`重试原开发板（${state.port}）`, ""));
  const {ports} = await api("ports");
  for (const port of ports.sort((a, b) => portPriority(b) - portPriority(a))) {
    // Never silently redirect setup to another board, even if it is the only one.
    field.add(portOption(port));
  }
  if (showResult) {
    const count = ports.filter(port => port.nativeUsb || port.usbBridge).length;
    message(count ? `检测到 ${count} 个原生 USB 或 UART 转串口，请选择目标开发板对应的端口。`
                  : "未识别到原生 USB 或 UART 转串口。请检查数据线和驱动，等开发板启动后再刷新。", !count);
  }
}

async function detect() {
  state.port = $("ports").value;
  state.autoTried.add(state.port);
  message(`正在检测 ${state.port} 的芯片型号…`);
  const result = await api("detect", {port: state.port});
  state.port = result.port || state.port;
  state.chip = result.chip;
  state.bundle = result.recommendedBundle || "";
  showDevice();
  $("chip-status").textContent = chipName(result.chip);
  $("chip-status").classList.toggle("verified", !!state.bundle);
  $("flash-state").hidden = true;
  renderBundles();
  step(2);
  message(state.bundle ? "" : "当前芯片没有匹配的内置固件方案。", !state.bundle);
}

function renderBundles() {
  const field = $("firmware");
  for (const label of field.querySelectorAll("label")) label.remove();
  for (const bundle of state.bundles) {
    const label = document.createElement("label");
    const radio = document.createElement("input");
    radio.type = "radio";
    radio.className = "sr-only";
    radio.name = "bundle";
    radio.value = bundle.id;
    radio.checked = bundle.id === state.bundle;
    radio.disabled = bundle.chip !== state.chip;
    radio.addEventListener("change", () => { state.bundle = bundle.id; updateControls(); });
    const card = document.createElement("span");
    card.className = "bundle";
    for (const [tag, value] of [["strong", bundle.name], ["span", bundle.description],
      ["em", radio.disabled ? "芯片不匹配" : "芯片匹配"]]) {
      const text = document.createElement(tag);
      text.textContent = value;
      card.append(text);
    }
    label.append(radio, card);
    field.append(label);
  }
}

function renderFlash(job) {
  $("flash-progress").value = job.percent;
  $("flash-percent").textContent = `${job.percent}%`;
  if ($("flash-message").textContent !== job.message) $("flash-message").textContent = job.message;
  $("flash-logs").textContent = job.logs.join("\n");
}

async function flash() {
  await api("flash", {port: state.port, bundleId: state.bundle, includeSeed: $("seed").checked, eraseNvs: $("erase").checked});
  $("flash-state").hidden = false;
  let failures = 0;
  while (true) {
    let job;
    try {
      job = await api("job");
      failures = 0;
    } catch (error) {
      if (++failures >= 4) throw error;
      await delay(500);
      continue;
    }
    renderFlash(job);
    if (job.done) {
      if (job.error) throw new Error(job.error);
      state.port = job.result.port;
      state.flashed = true;
      await startWifi();
      return;
    }
    await delay(350);
  }
}

async function startWifi(selectedPort = "") {
  if (selectedPort) {
    state.port = selectedPort;
    state.chip = "";
    showDevice();
  }
  step(3);
  state.board = null;
  showHotspot("wifi", null);
  $("already-online").hidden = true;
  $("wifi-fields").hidden = true;
  $("usb-recovery").hidden = true;
  $("usb-message").textContent = (state.flashed ? "固件写入和校验已完成。" : "") + "正在等待开发板的 USB 配网服务…";
  $("usb-status").textContent = "等待 USB";
  $("usb-status").classList.remove("verified");
  try {
    state.board = await api("usb/hello", {port: state.port, waitSeconds: 15, reselect: !!selectedPort});
  } catch (error) {
    $("usb-status").textContent = "握手未完成";
    $("usb-message").textContent = (state.flashed ? "固件已写入并校验，无需重刷。" : "") +
      "尚未写入 Wi-Fi 设置。换口后请刷新并选择新串口，再点「重新连接 USB」。";
    $("usb-recovery").hidden = false;
    try { await refreshWifiPorts(); } catch { /* Keep the original handshake diagnosis. */ }
    throw error;
  }
  state.port = state.board.port;
  state.chip = state.board.chip;
  state.ssid = state.board.staSsid || "";
  showDevice();
  const via = state.board.transport === "uart0" ? " · UART0" :
    state.board.transport === "usb_serial_jtag" ? " · 原生 USB" : "";
  $("usb-status").textContent = `${state.port}${via} 已连接`;
  $("usb-status").classList.add("verified");
  showHotspot("wifi", state.board);
  $("usb-message").textContent = (state.board.uart0Ready === false ? "UART0 初始化失败，当前可用原生 USB 配网。" : "") +
    "请选择或输入开发板要连接的网络。";
  const online = state.board.staConnected && state.board.url;
  $("already-online").hidden = !online;
  $("online-url").textContent = online ? `${state.board.url}${state.board.staSsid ? `（Wi-Fi：${state.board.staSsid}）` : ""}` : "";
  const onlineUser = state.board.lanUser || state.lanUser || "admin";
  $("online-cred").textContent = online
    ? `管理后台用户名：${onlineUser} · 局域网访问口令：${state.board.lanCode || "未返回"}`
    : "";
  $("copy-online-code").hidden = !(online && state.board.lanCode);
  $("ssid").value = state.ssid;
  $("password").placeholder = online ? "开发板已保存当前 Wi-Fi 密码（仅更换网络时需填写）" : "";
  clearPassword();
  $("wifi-fields").hidden = false;
  await scan();
}

async function scan() {
  $("scan-status").textContent = "正在扫描附近的 2.4 GHz 网络…";
  $("networks").replaceChildren();
  $("networks").hidden = true;
  try {
    const {aps} = await api("usb/wifi-scan", {port: state.port});
    for (const ap of aps) {
      const network = document.createElement("button");
      network.className = "network";
      network.type = "button";
      network.dataset.ssid = ap.ssid;
      const name = document.createElement("span");
      name.textContent = ap.ssid;
      const info = document.createElement("span");
      info.textContent = `${ap.auth ? "加密" : "开放"} · ${ap.rssi} dBm`;
      network.append(name, info);
      network.addEventListener("click", () => {
        $("ssid").value = ap.ssid;
        if (state.ssid !== ap.ssid) clearPassword();
        syncSsid();
        $("password").focus();
      });
      $("networks").append(network);
    }
    syncSsid();
    $("networks").hidden = !aps.length;
    $("scan-status").textContent = aps.length ? "" : "未找到可见网络，可以手动输入网络名称。";
  } catch (error) {
    $("scan-status").textContent = error.message;
  }
}

function syncSsid() {
  state.ssid = $("ssid").value;
  for (const entry of $("networks").children) entry.setAttribute("aria-pressed", entry.dataset.ssid === state.ssid);
}

function passwordVisibility(show) {
  $("password").type = show ? "text" : "password";
  $("show-password").textContent = show ? "隐藏密码" : "显示密码";
  $("show-password").setAttribute("aria-pressed", show);
}

function clearPassword() {
  $("password").value = "";
  passwordVisibility(false);
}

function showHotspot(section, board) {
  $(`${section}-hotspot`).hidden = !board;
  $(`${section}-ap-ssid`).textContent = board ? board.apSsid || "开发板未提供名称" : "";
  $(`${section}-ap-password`).textContent = board ? board.apPassword || "开发板未提供密码" : "";
  $(`${section}-copy-ap-password`).disabled = !board?.apPassword;
}

async function writeWifi() {
  const progress = $("wifi-progress");
  progress.textContent = "正在通过 USB 发送 Wi-Fi 设置…";
  progress.hidden = false;
  const poll = setInterval(async () => {
    try {
      const job = await api("job");
      if (job.phase === "wifi_connecting" && !progress.hidden) progress.textContent = job.message;
    } catch { /* The Wi-Fi request displays any connection failure. */ }
  }, 600);
  try {
    const result = await api("usb/wifi-set", {port: state.port, ssid: $("ssid").value,
      password: $("password").value, autoOpen: true});
    clearPassword();
    complete(result, result.autoOpened ? "已在默认浏览器中打开管理后台。" : "开发板已联网，可点击下方按钮打开管理后台。");
  } finally {
    clearInterval(poll);
    progress.hidden = true;
  }
}

function complete(result, status) {
  state.result = {...result, apSsid: result.apSsid || state.board?.apSsid || "",
    apPassword: result.apPassword || state.board?.apPassword || ""};
  showHotspot("done", state.result);
  const user = result.lanUser || state.lanUser || "admin";
  state.lanUser = user;
  $("admin-url").textContent = result.url;
  $("lan-user").textContent = user;
  $("lan-code").textContent = result.lanCode || "开发板未提供口令";
  $("complete-status").textContent = status;
  step(4);
}

function stopQrPoll() {
  if (state.qrPoll) {
    clearInterval(state.qrPoll);
    state.qrPoll = null;
  }
}

function openQrStep(fromStep4) {
  state.fromStep4 = fromStep4;
  clearPushResult();
  if (fromStep4 && state.result) {
    $("key-hotspot").checked = false;
    $("key-board-ip").value = state.result.ip || "";
    $("key-board-code").value = state.result.lanCode || "";
    const no4g = (state.board && state.board.has4g === false) || (state.bundle && state.bundle.includes("bleonly"));
    $("key-ble-only").checked = !!no4g;
  }
  updateControls();
  step(5);
}

function clearPushResult() {
  $("write-error").hidden = true;
  $("push-result").textContent = "";
  $("open-key-admin").removeAttribute("href");
  $("admin-hint").textContent = "";
}

function showKeyCompletion(res, board, dk) {
  // Only the server's verified read-back can complete the wizard.
  if (res?.ok !== true || res.active !== true || res.ready !== true ||
      (dk ? res.keyFamily !== "dk" || res.configured !== true : res.keyFamily && res.keyFamily !== "legacy")) {
    throw new Error("尚未确认钥匙已启用，请到开发板管理页核对当前配置。");
  }
  const address = res.carAddrType === 1 ? "Random" : "Public";
  const detail = dk ? `新钥匙（DK） · 槽位 ${res.keySlot}` :
    `老钥匙（Legacy） · ${res.mode === "ble_only" ? "仅蓝牙" : "蓝牙优先"}`;
  $("push-result").textContent = `已写入并核对 · ${detail} · ${address}`;
  $("open-key-admin").href = `http://${board.ip}/`;
  $("admin-hint").textContent = board.ip === "192.168.4.1" ?
    "请保持连接开发板热点。管理页地址为 192.168.4.1。" :
    `当前管理地址为 ${board.ip}，需与开发板在同一局域网。到车旁前请记好热点密码。`;
  $("device-summary").textContent = `已核对开发板 · ${board.ip}`;
  step(6);
  window.scrollTo(0, 0);
}

function showKeyFamily(family) {
  const isDk = family === "dk";
  state.keyTab = family;
  $("key-family").value = family;
  $("key-family-tag").textContent = isDk ? "新钥匙 (DK)" : "老钥匙 (Legacy)";
  $("key-heading").textContent = isDk ? "核对新钥匙与目标开发板" : "核对老钥匙三要素与目标开发板";
  $("legacy-key-fields").hidden = $("legacy-key-fields").disabled = isDk;
  $("dk-key-fields").hidden = $("dk-key-fields").disabled = !isDk;
  $("legacy-ble-option").hidden = isDk;
  $("push-key").textContent = isDk ? "写入并核对 DK 新钥匙" : "写入并核对老钥匙";
  clearPushResult();
}

function renderDkKeyStatus() {
  const material = state.dkMaterial;
  const manualKey = $("dk-key").value.trim();
  $("dk-key-status").textContent = manualKey ? "将写入手动填写的 DK 密钥"
    : material ? `DK 密钥已获取（${material.dkHexLen / 2} 字节 / ${material.dkHexLen} hex）` : "DK 密钥待填写";
  $("dk-key").required = !material;
  $("dk-slot-warning").hidden = !(material && material.keySlot == null && !$("dk-key-slot").value.trim());
  const expiry = material?.expireTime ? new Date(material.expireTime) : null;
  const expiryText = expiry && Number.isFinite(expiry.getTime()) ? expiry.toLocaleString() : material?.expireTimeText;
  $("dk-expiry").hidden = !expiryText || !!manualKey;
  $("dk-expiry").textContent = expiryText ? `有效期至 ${expiryText}` : "";
}

function applyDkMaterial(material) {
  state.dkMaterial = material.dk ? material : null;
  $("key-mac").value = material.carMac || "";
  $("dk-key-slot").value = material.keySlot ?? "";
  // Address type is a local choice and is never reset by a scan.
  $("dk-key").value = "";
  $("dk-manual").open = !state.dkMaterial;
  showKeyFamily("dk");
  renderDkKeyStatus();
}

function renderPhoneCands(cands) {
  const box = $("phone-cands");
  box.replaceChildren();
  if (!Array.isArray(cands) || !cands.length) {
    box.hidden = true;
    return;
  }
  box.hidden = false;
  for (const num of cands.slice(0, 3)) {
    const chip = document.createElement("button");
    chip.type = "button";
    chip.className = "cand-chip";
    chip.textContent = num.length === 11 ? `${num.slice(0, 3)}****${num.slice(-4)}` : num;
    chip.addEventListener("click", () => { $("key-phone").value = num; });
    box.append(chip);
  }
}

function renderQrState(snap) {
  $("qr-status").textContent = snap.message || "";
  $("qr-status").classList.toggle("error", !!snap.error);
  const active = snap.state === "running" || snap.state === "qr_ready" || snap.state === "confirmed";
  $("qr-cancel").hidden = !active;
  $("qr-start").textContent = active ? "刷新二维码" : "生成授权二维码";
  if (snap.qrSvg) {
    $("qr-img").src = snap.qrSvg;
    $("qr-frame").hidden = false;
  } else {
    $("qr-frame").hidden = true;
    $("qr-img").removeAttribute("src");
  }
  const tag = $("qr-tag");
  tag.classList.toggle("verified", snap.state === "success");
  tag.textContent = ({
    idle: "等待扫码", running: "请求中", qr_ready: "等待确认", confirmed: "拉取资料",
    success: "已获取钥匙", error: "扫码异常"
  })[snap.state] || "等待扫码";

  const m = snap.material;
  const family = m?.keyFamily || m?.family;
  if (family === "dk_unissued") tag.textContent = "新钥匙未下发";
  $("qr-diagnostics").hidden = !m?.diagnostics;
  $("qr-diagnostics-json").textContent = m?.diagnostics ? JSON.stringify(m.diagnostics, null, 2) : "";
  if (m && !state.qrApplied) {
    state.qrApplied = true;
    stopQrPoll();
    if (family === "dk" || family === "dk_unissued") {
      applyDkMaterial(m);
    } else if (family === "legacy") {
      showKeyFamily("legacy");
      $("key-mac").value = m.carMac || "";
      $("key-phone").value = m.ownerPhone || "";
      $("key-pwd").value = m.password28Hex || "";
      renderPhoneCands(m.phoneCandidates || []);
      message(m.ownerPhone && m.carMac
        ? "已回填老钥匙资料，请核对后写入开发板。"
        : "扫码资料不完整，请补齐车机 MAC 和车主手机号再写入。");
    } else {
      clearScannedKeys();
      message(snap.message || "未获取可直接写入的钥匙资料。", true);
    }
  } else if (snap.state === "error" || snap.state === "idle") {
    stopQrPoll();
  }
}

function clearScannedKeys() {
  state.dkMaterial = null;
  state.keyMac = {legacy: "", dk: ""};
  for (const id of ["key-mac", "key-phone", "key-pwd", "dk-key", "dk-key-slot"]) $(id).value = "";
  renderPhoneCands([]);
  $("dk-manual").open = true;
  renderDkKeyStatus();
  clearPushResult();
}

async function startQr() {
  stopQrPoll();
  state.qrApplied = false;
  clearPushResult();
  $("qr-diagnostics").open = false;
  clearScannedKeys();
  const snap = await api("qr/start", {});
  renderQrState(snap);
  if (snap.material || snap.state === "error" || snap.state === "idle") return;
  let pending = false;
  const poll = setInterval(async () => {
    if (pending) return;
    pending = true;
    try {
      const cur = await api("qr/status");
      if (state.qrPoll === poll) renderQrState(cur);
    } catch {
      if (state.qrPoll === poll) stopQrPoll();
    } finally {
      pending = false;
    }
  }, 1200);
  state.qrPoll = poll;
}

async function cancelQr() {
  stopQrPoll();
  const snap = await api("qr/cancel", {});
  renderQrState(snap);
}

async function pushKey() {
  if (state.qrPoll) throw new Error("请等待本次扫码完成，或先取消扫码。");
  clearPushResult();
  const ip = $("key-hotspot").checked ? "192.168.4.1" : $("key-board-ip").value.trim();
  const lanCode = $("key-hotspot").checked ? "" : $("key-board-code").value.trim();
  const carMac = $("key-mac").value.trim();
  if ($("key-family").value === "dk") {
    const manualKey = $("dk-key").value.trim();
    const material = manualKey ? null : state.dkMaterial;
    const res = await api("board/push-key", {
      ip, lanCode, carMac, keyFamily: "dk",
      carAddrType: Number($("dk-address-type").value),
      keySlot: $("dk-key-slot").value.trim(),
      dk: manualKey || material?.dk || "",
      protocol: material?.protocol ?? 1,
      expireTime: material?.expireTime ?? null,
    });
    showKeyCompletion(res, {ip, lanCode}, true);
    return;
  }
  const res = await api("board/push-key", {
    ip,
    lanCode,
    carMac,
    carAddrType: Number($("legacy-address-type").value),
    ownerPhone: $("key-phone").value.trim(),
    password28Hex: $("key-pwd").value.trim(),
    bleOnly: $("key-ble-only").checked,
  });
  showKeyCompletion(res, {ip, lanCode}, false);
}

async function copyText(text, fallbackEl, label) {
  try {
    await navigator.clipboard.writeText(text);
    message(`已复制${label}。`);
  } catch {
    const range = document.createRange();
    range.selectNodeContents(fallbackEl);
    const selection = window.getSelection();
    selection.removeAllRanges();
    selection.addRange(range);
    message(`${label}已选中，请按 Ctrl+C 复制。`);
  }
}

async function back() {
  stopQrPoll();
  clearPassword();
  showHotspot("wifi", null);
  showHotspot("done", null);
  state.board = null;
  state.chip = "";
  state.result = null;
  state.flashed = false;
  $("lan-code").textContent = "";
  $("admin-url").textContent = "";
  showDevice();
  step(1);
  await refreshPorts(false);
}

button("refresh", () => refreshPorts(false));
button("detect", detect);
button("skip-connect", () => {
  state.autoTried.add($("ports").value);
  return startWifi($("ports").value);
});
button("skip-flash", startWifi);
button("refresh-usb", () => refreshWifiPorts(true));
button("retry-usb", () => startWifi($("wifi-port").value));
button("flash", flash);
button("scan", scan);
for (const id of ["back-flash", "back-wifi", "back-done"]) button(id, back);
button("open-online", async () => {
  await api("open-url", {url: state.board.url});
  complete(state.board, "已在默认浏览器中打开管理后台。");
});
button("online-to-qr", () => {
  state.result = state.board;
  showHotspot("done", state.result);
  state.lanUser = state.board.lanUser || state.lanUser || "admin";
  $("admin-url").textContent = state.board.url || "";
  $("lan-user").textContent = state.lanUser;
  $("lan-code").textContent = state.board.lanCode || "开发板未提供口令";
  openQrStep(true);
});
button("open-admin", async () => {
  await api("open-url", {url: state.result.url});
  $("complete-status").textContent = "已在默认浏览器中打开管理后台。";
});
button("copy-online-code", () => copyText(state.board?.lanCode || "", $("online-cred"), "局域网访问口令"));
button("copy-user", () => copyText(state.lanUser || "admin", $("lan-user"), "局域网访问用户名"));
button("copy-code", () => copyText(state.result.lanCode, $("lan-code"), "局域网访问口令"));
for (const [section, key] of [["wifi", "board"], ["done", "result"]]) {
  $(`${section}-copy-ap-password`).addEventListener("click", () => {
    const password = state[key]?.apPassword;
    if (password) copyText(password, $(`${section}-ap-password`), "热点密码");
  });
}
button("goto-qr", () => openQrStep(true));
button("goto-qr-direct", () => openQrStep(false));
button("qr-start", startQr);
button("qr-cancel", cancelQr);
button("back-to-key", () => {
  clearPushResult();
  step(5);
  $("key-heading").scrollIntoView({block: "start"});
});
button("copy-qr-diagnostics", () => copyText($("qr-diagnostics-json").textContent, $("qr-diagnostics-json"), "脱敏诊断信息"));
button("back-qr", async () => {
  await cancelQr();
  if (state.fromStep4 && state.result) step(4);
  else await back();
});
$("key-hotspot").addEventListener("change", updateControls);
$("key-family").addEventListener("change", () => {
  state.keyMac[state.keyTab] = $("key-mac").value;
  showKeyFamily($("key-family").value);
  $("key-mac").value = state.keyMac[state.keyTab];
});
$("dk-key").addEventListener("input", renderDkKeyStatus);
$("dk-key-slot").addEventListener("input", renderDkKeyStatus);
$("key-form").addEventListener("input", () => {
  clearPushResult();
});
$("show-key-pwd").addEventListener("click", () => {
  const show = $("key-pwd").type === "password";
  $("key-pwd").type = show ? "text" : "password";
  $("show-key-pwd").textContent = show ? "隐藏密码" : "显示密码";
  $("show-key-pwd").setAttribute("aria-pressed", show);
});
$("show-board-code").addEventListener("click", () => {
  const show = $("key-board-code").type === "password";
  $("key-board-code").type = show ? "text" : "password";
  $("show-board-code").textContent = show ? "隐藏口令" : "显示口令";
  $("show-board-code").setAttribute("aria-pressed", show);
});
$("key-form").addEventListener("submit", event => {
  event.preventDefault();
  run(async () => {
    try {
      await pushKey();
    } catch (error) {
      const box = $("write-error");
      box.textContent = error.message;
      box.hidden = false;
      box.scrollIntoView({block: "nearest"});
    }
  });
});
button("shutdown", async () => {
  stopQrPoll();
  await api("shutdown", {});
  state.closed = true;
  clearPassword();
  $("key-pwd").value = "";
  $("dk-key").value = "";
  state.dkMaterial = null;
  clearPushResult();
  $("key-board-code").value = "";
  state.result = null;
  state.board = null;
  showHotspot("wifi", null);
  showHotspot("done", null);
  $("lan-code").textContent = "";
  message("刷机助手已退出，可以关闭此页面。");
});
$("ports").addEventListener("change", updateControls);
$("ssid").addEventListener("input", syncSsid);
$("show-password").addEventListener("click", () => passwordVisibility($("password").type === "password"));
$("wifi-form").addEventListener("submit", event => { event.preventDefault(); run(writeWifi); });

async function init() {
  updateControls();
  try {
    const info = await api("info");
    state.token = info.csrfToken;
    state.bundles = info.bundles;
    state.hasSeedBundle = info.hasSeedBundle !== false;
    if ($("seed-option")) $("seed-option").hidden = !state.hasSeedBundle;
    if (!state.hasSeedBundle && $("seed")) $("seed").checked = false;
    state.lanUser = info.lanUser || "admin";
    $("lan-user").textContent = state.lanUser;
    $("version").textContent = `v${info.version}`;
    await refreshPorts(true);
    setInterval(() => {
      if (!state.busy) refreshPorts(true).catch(error => message(error.message, true));
    }, 1800);
  } catch (error) {
    message(error.message, true);
  }
}

init();
