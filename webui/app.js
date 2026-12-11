const $ = (id) => document.getElementById(id);
const STRIPS = ["back", "top"];
const PAGES = ["light", "ambilight", "setup", "metrics", "network", "board"];

/* ---------------------------------------------------------------- URL и связь */

function loadUrl() {
  try {
    const saved = localStorage.getItem("inakenti.url");
    // Старый прямой ws:// на HTTPS-странице браузер заблокирует.
    if (saved && location.protocol === "https:" && /^ws:\/\//i.test(saved)) {
      localStorage.removeItem("inakenti.url");
      return null;
    }
    return saved;
  } catch { return null; }
}

function storeUrl(url) {
  try { localStorage.setItem("inakenti.url", url); } catch { /* file:// или приватный режим */ }
}

function defaultUrl() {
  // На homelab страница и WebSocket живут на одном хосте:
  // nginx проксирует /ws на плату. Локально — прямой адрес платы.
  if (location.protocol === "https:" && location.host) {
    return `wss://${location.host}/ws`;
  }
  if (location.protocol === "http:" && location.host &&
      !/^(localhost|127\.0\.0\.1|\[::1\])(?::|$)/.test(location.host)) {
    return `ws://${location.host}/ws`;
  }
  return "ws://inakenti.local/ws";
}

function normalizeUrl(raw) {
  let s = (raw || "").trim();
  if (!s) s = defaultUrl();
  if (/^https?:\/\//i.test(s)) s = s.replace(/^http/i, "ws");
  else if (!/^wss?:\/\//i.test(s)) s = "ws://" + s;
  const u = new URL(s);
  if (!u.pathname || u.pathname === "/") u.pathname = "/ws";
  return u.toString();
}

let ws = null;
let connected = false;
let state = null;
let currentSource = "";
let everConnected = false;
const pending = new Map();       // strip -> { patch, timer }
const configTimers = new Map();  // key -> timer
let toastTimer = 0;

const AMBI_DEFAULTS = {
  enabled: false,
  auto: true,
  output: "auto",
  sample: "bottom",
  bottom_pct: 35,
  zones: 50,
  reverse: true,
  fps: 30,
  smoothing_ms: 120,
  gamma: 2.2,
  brightness: 80,
  black_off: true,
  max_width: 480,
  color_invert: false,
  preview: false,
};
let ambiCfg = { ...AMBI_DEFAULTS };
let ambiZones = [];

const ENC_ACTIONS = [
  ["none", "Ничего"],
  ["volume", "Громкость"],
  ["next_prev", "След/пред"],
  ["play_pause", "Play/pause"],
  ["like", "Лайк"],
  ["menu", "Меню"],
  ["desk_toggle", "Desk"],
  ["ambient_toggle", "Ambient"],
  ["all_lights_toggle", "Весь свет"],
  ["top_white_toggle", "Верхняя белым"],
];
const ENC_DEFAULTS = {
  rotate: "volume",
  hold_rotate: "next_prev",
  click: "play_pause",
  double_click: "menu",
  triple_click: "like",
  long_press: "desk_toggle",
  click_hold: "ambient_toggle",
  double_ms: 320,
  triple_ms: 600,
  long_ms: 700,
  click_hold_ms: 700,
  click_hold_window_ms: 400,
  volume_step: 2,
  volume_accel: true,
  invert_rotation: false,
};
let encCfg = { ...ENC_DEFAULTS };

function setStatus(kind, text) {
  $("dot").className = "dot " + kind;
  $("status").textContent = text;
}

function setFw(fw) {
  if (fw) $("fw-badge").textContent = `fw ${fw}`;
}

function showToast(text, kind = "") {
  const el = $("toast");
  el.textContent = text;
  el.className = ("toast " + kind).trim();
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.add("hidden"), 4500);
}

function showError(text) {
  showToast(text, "error");
}

function openConnPanel(show) {
  $("conn-panel").classList.toggle("hidden", !show);
  $("conn-toggle").setAttribute("aria-expanded", show ? "true" : "false");
}

/* ---------------------------------------------------------------- свет */

function flushLights(strip, patch) {
  if (!ws || ws.readyState !== WebSocket.OPEN) return;
  ws.send(JSON.stringify({ t: "lights.set", strip, ...patch }));
}

function sendLights(strip, patch, immediate = false) {
  if (!connected) {
    showError("Нет связи с платой. Открой «Подключение».");
    return;
  }
  const cur = pending.get(strip) || { patch: {}, timer: 0 };
  Object.assign(cur.patch, patch);
  if (cur.timer) clearTimeout(cur.timer);
  if (immediate) {
    flushLights(strip, cur.patch);
    pending.delete(strip);
  } else {
    cur.timer = setTimeout(() => {
      flushLights(strip, cur.patch);
      pending.delete(strip);
    }, 45);
    pending.set(strip, cur);
  }
}

function clearPending(strip) {
  const cur = pending.get(strip);
  if (cur && cur.timer) clearTimeout(cur.timer);
  pending.delete(strip);
}

function sendScene(name, on) {
  if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
    showError("Нет связи с платой. Открой «Подключение».");
    return;
  }
  ws.send(JSON.stringify({ t: "scene.set", name, on: !!on }));
}

function sceneIs(name) {
  return !!state && state.scene === name;
}

function setModeUI(strip, mode) {
  const modes = $(`${strip}-modes`);
  if (!modes) return;
  modes.querySelectorAll("button").forEach((b) => {
    b.classList.toggle("active", b.dataset.mode === mode);
  });
  const badge = $(`${strip}-badge`);
  if (badge) badge.textContent = mode || "off";
}

function setRangeValue(strip, field, value) {
  const input = $(`${strip}-${field}`);
  if (!input) return;
  if (document.activeElement !== input) input.value = value;
  const out = $(`${strip}-${field}-v`);
  if (out) out.textContent = field === "brightness" ? `${value}%` : value;
}

function sendConfig(key, value, delay = 180) {
  if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
    showError("Нет связи с платой. Открой «Подключение».");
    return;
  }
  clearTimeout(configTimers.get(key));
  const fire = () => {
    configTimers.delete(key);
    if (ws && ws.readyState === WebSocket.OPEN) {
      ws.send(JSON.stringify({ t: "config.set", key, value }));
    }
  };
  if (delay > 0) configTimers.set(key, setTimeout(fire, delay));
  else fire();
}

/* ---------------------------------------------------------------- ambilight */

function setIfIdle(id, value) {
  const el = $(id);
  if (el && document.activeElement !== el) el.value = value;
}

function setOut(id, text) {
  const el = $(id);
  if (el) el.textContent = text;
}

function applyAmbiConfig(cfg) {
  if (!cfg || typeof cfg !== "object") return;
  ambiCfg = { ...ambiCfg, ...cfg };

  setIfIdle("ambi-sample", ambiCfg.sample);
  setIfIdle("ambi-bottom-pct", ambiCfg.bottom_pct);
  setIfIdle("ambi-zones", ambiCfg.zones);
  setIfIdle("ambi-fps", ambiCfg.fps);
  setIfIdle("ambi-smoothing", ambiCfg.smoothing_ms);
  setIfIdle("ambi-gamma", Math.round(Number(ambiCfg.gamma) * 10));
  setIfIdle("ambi-brightness", ambiCfg.brightness);
  setIfIdle("ambi-max-width", ambiCfg.max_width);

  const rev = $("ambi-reverse");
  if (rev) rev.checked = !!ambiCfg.reverse;
  const black = $("ambi-black-off");
  if (black) black.checked = !!ambiCfg.black_off;
  const prev = $("ambi-preview");
  if (prev) prev.checked = !!ambiCfg.preview;
  const inv = $("ambi-invert");
  if (inv) inv.checked = !!ambiCfg.color_invert;

  setOut("ambi-bottom-pct-v", `${ambiCfg.bottom_pct}%`);
  setOut("ambi-zones-v", String(ambiCfg.zones));
  setOut("ambi-fps-v", String(ambiCfg.fps));
  setOut("ambi-smoothing-v", `${ambiCfg.smoothing_ms} мс`);
  setOut("ambi-gamma-v", Number(ambiCfg.gamma).toFixed(1));
  setOut("ambi-brightness-v", `${ambiCfg.brightness}%`);
}

function applyAmbiStatus(a) {
  if (!a || typeof a !== "object") return;
  const enabled = !!a.enabled;
  ambiCfg.enabled = enabled;

  const badge = $("ambi-state");
  if (badge) {
    badge.textContent = a.active ? "ambient" : enabled ? "ожидает" : "выкл";
    badge.classList.toggle("sleep", enabled && !a.active);
  }

  const btn = $("ambi-toggle");
  if (btn) {
    btn.textContent = enabled ? "Выключить ambient" : "Включить ambient";
    btn.classList.toggle("primary", !enabled);
  }

  const be = $("ambi-backend-pill");
  if (be) {
    be.textContent = a.backend ? `захват: ${a.backend}` : "захват: —";
    be.classList.toggle("offline", !!a.error);
  }

  const er = $("ambi-error-pill");
  if (er) {
    const text = a.error ? String(a.error) : "";
    er.textContent = text;
    er.classList.toggle("hidden", !text);
    er.classList.toggle("offline", !!text);
  }
}

function isBackAmbi() {
  return !!state && state.lights && state.lights.back && state.lights.back.mode === "ambilight";
}

function readAmbiControls() {
  return {
    auto: !!ambiCfg.auto,
    output: ambiCfg.output || "auto",
    sample: $("ambi-sample").value,
    bottom_pct: Number($("ambi-bottom-pct").value),
    zones: Number($("ambi-zones").value),
    reverse: $("ambi-reverse").checked,
    fps: Number($("ambi-fps").value),
    smoothing_ms: Number($("ambi-smoothing").value),
    gamma: Number($("ambi-gamma").value) / 10,
    brightness: Number($("ambi-brightness").value),
    black_off: $("ambi-black-off").checked,
    max_width: Number($("ambi-max-width").value),
    color_invert: $("ambi-invert").checked,
    preview: $("ambi-preview").checked,
  };
}

function sendAmbiConfig(delay = 220) {
  if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
    showError("Нет связи с платой. Открой «Подключение».");
    return;
  }
  const cfg = readAmbiControls();
  ambiCfg = { ...ambiCfg, ...cfg };
  sendConfig("ambi.config", cfg, delay);
}

function renderAmbiPreview(zones) {
  if (!Array.isArray(zones) || !zones.length) return;
  ambiZones = zones;
  const el = $("ambi-preview-strip");
  if (!el) return;
  if (el.children.length !== zones.length) {
    el.innerHTML = "";
    for (let i = 0; i < zones.length; i++) {
      const d = document.createElement("i");
      d.className = "swatch";
      el.appendChild(d);
    }
  }
  zones.forEach((z, i) => {
    const cell = el.children[i];
    if (!cell || !Array.isArray(z)) return;
    cell.style.background = `rgb(${z[0] | 0}, ${z[1] | 0}, ${z[2] | 0})`;
  });
}

function bindAmbilight() {
  $("ambi-toggle").addEventListener("click", () => {
    const on = isBackAmbi();
    const mode = on ? "off" : "ambilight";
    setModeUI("back", mode);
    sendLights("back", { mode }, true);
  });

  $("ambi-test").addEventListener("click", () => {
    if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
      showError("Нет связи с платой. Открой «Подключение».");
      return;
    }
    ws.send(JSON.stringify({ t: "ambi.test" }));
    showToast("Проверяю захват…");
  });

  $("ambi-sample").addEventListener("change", () => sendAmbiConfig(0));

  const live = [
    ["ambi-bottom-pct", (v) => setOut("ambi-bottom-pct-v", `${v}%`)],
    ["ambi-zones", (v) => setOut("ambi-zones-v", String(v))],
    ["ambi-fps", (v) => setOut("ambi-fps-v", String(v))],
    ["ambi-smoothing", (v) => setOut("ambi-smoothing-v", `${v} мс`)],
    ["ambi-gamma", (v) => setOut("ambi-gamma-v", (v / 10).toFixed(1))],
    ["ambi-brightness", (v) => setOut("ambi-brightness-v", `${v}%`)],
  ];
  for (const [id, out] of live) {
    $(id).addEventListener("input", (e) => {
      const v = Number(e.target.value);
      out(v);
      sendAmbiConfig();
    });
  }

  for (const id of ["ambi-reverse", "ambi-black-off", "ambi-invert", "ambi-preview"]) {
    $(id).addEventListener("change", () => sendAmbiConfig(0));
  }

  $("ambi-max-width").addEventListener("change", () => sendAmbiConfig(0));
}

/* ---------------------------------------------------------------- энкодер */

function fillEncSelect(id, allow) {
  const sel = $(id);
  if (!sel) return;
  sel.innerHTML = "";
  for (const [value, label] of ENC_ACTIONS) {
    if (allow && !allow.includes(value)) continue;
    sel.add(new Option(label, value));
  }
}

function setEncSelect(id, value) {
  const sel = $(id);
  if (sel && document.activeElement !== sel) sel.value = value;
}

function applyEncConfig(cfg) {
  if (!cfg || typeof cfg !== "object") return;
  encCfg = { ...encCfg, ...cfg };

  const setVal = (id, v) => {
    const el = $(id);
    if (el && document.activeElement !== el) el.value = v;
  };
  const setChk = (id, v) => {
    const el = $(id);
    if (el) el.checked = !!v;
  };

  setEncSelect("enc-rotate", encCfg.rotate);
  setEncSelect("enc-hold-rotate", encCfg.hold_rotate);
  setEncSelect("enc-click", encCfg.click);
  setEncSelect("enc-double", encCfg.double_click);
  setEncSelect("enc-triple", encCfg.triple_click);
  setEncSelect("enc-long", encCfg.long_press);
  setEncSelect("enc-click-hold", encCfg.click_hold);

  setVal("enc-volume-step", encCfg.volume_step);
  setVal("enc-double-ms", encCfg.double_ms);
  setVal("enc-triple-ms", encCfg.triple_ms);
  setVal("enc-long-ms", encCfg.long_ms);
  setVal("enc-click-hold-ms", encCfg.click_hold_ms);
  setVal("enc-click-hold-window", encCfg.click_hold_window_ms);

  setChk("enc-volume-accel", encCfg.volume_accel);
  setChk("enc-invert", encCfg.invert_rotation);
}

function sendEncConfig(patch, delay = 0) {
  if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
    showError("Нет связи с платой. Открой «Подключение».");
    return;
  }
  encCfg = { ...encCfg, ...patch };
  sendConfig("enc.config", patch, delay);
}

function bindEncoder() {
  // Вращение и удержание с вращением поддерживают только эти действия.
  fillEncSelect("enc-rotate", ["none", "volume", "next_prev"]);
  fillEncSelect("enc-hold-rotate", ["none", "next_prev"]);
  for (const id of ["enc-click", "enc-double", "enc-triple", "enc-long", "enc-click-hold"]) {
    fillEncSelect(id, null);
  }

  const selects = [
    ["enc-rotate", "rotate"],
    ["enc-hold-rotate", "hold_rotate"],
    ["enc-click", "click"],
    ["enc-double", "double_click"],
    ["enc-triple", "triple_click"],
    ["enc-long", "long_press"],
    ["enc-click-hold", "click_hold"],
  ];
  for (const [id, key] of selects) {
    $(id).addEventListener("change", (e) => sendEncConfig({ [key]: e.target.value }));
  }

  const numbers = [
    ["enc-volume-step", "volume_step", 1, 10],
    ["enc-double-ms", "double_ms", 150, 600],
    ["enc-triple-ms", "triple_ms", 300, 1000],
    ["enc-long-ms", "long_ms", 300, 1500],
    ["enc-click-hold-ms", "click_hold_ms", 300, 1500],
    ["enc-click-hold-window", "click_hold_window_ms", 150, 800],
  ];
  for (const [id, key, lo, hi] of numbers) {
    $(id).addEventListener("change", (e) => {
      const v = Math.round(Number(e.target.value));
      if (!Number.isFinite(v) || v < lo || v > hi) {
        showError(`Значение от ${lo} до ${hi}`);
        e.target.value = encCfg[key];
        return;
      }
      e.target.value = v;
      sendEncConfig({ [key]: v });
    });
  }

  $("enc-volume-accel").addEventListener("change", (e) => {
    sendEncConfig({ volume_accel: e.target.checked });
  });
  $("enc-invert").addEventListener("change", (e) => {
    sendEncConfig({ invert_rotation: e.target.checked });
  });

  $("enc-reset").addEventListener("click", () => {
    applyEncConfig(ENC_DEFAULTS);
    sendEncConfig({ ...ENC_DEFAULTS });
    showToast("Энкодер сброшен к значениям по умолчанию");
  });
}

/* ---------------------------------------------------------------- состояние */

function setSleep(sleeping) {
  for (const id of ["sleep-badge", "sleep-badge-setup"]) {
    const el = $(id);
    if (!el) continue;
    el.textContent = sleeping ? "сон" : "бодрствует";
    el.classList.toggle("sleep", sleeping);
  }
}

function setScene(scene) {
  const el = $("scene-badge");
  if (!el) return;
  const name = scene === "desk" ? "desk" : scene === "all_off" ? "всё выкл" : "обычно";
  el.textContent = name;
  el.classList.toggle("idle", scene === "desk");
  el.classList.toggle("offline", scene === "all_off");
}

function applyPrompt(prompt) {
  const el = $("prompt-toast");
  if (!el) return;
  const on = !!prompt && prompt.id === "restore_top";
  el.classList.toggle("hidden", !on);
  if (on) $("prompt-text").textContent = prompt.text || "Вернуть верхнюю ленту?";
}

function applySettings(cfg) {
  if (!cfg) return;
  const lcd = $("lcd-brightness");
  if (cfg.lcd_brightness != null && document.activeElement !== lcd) {
    lcd.value = cfg.lcd_brightness;
    $("lcd-brightness-v").textContent = `${cfg.lcd_brightness}%`;
  }
  const sleep = $("sleep-after");
  if (cfg.sleep_after_s != null && document.activeElement !== sleep) {
    sleep.value = cfg.sleep_after_s;
  }
  const tr = $("transition-ms");
  if (cfg.transition_ms != null && document.activeElement !== tr) {
    tr.value = cfg.transition_ms;
    $("transition-ms-v").textContent = `${cfg.transition_ms} мс`;
  }
  applyEncConfig(cfg.enc);
}

function applySources(m) {
  const sel = $("source");
  const list = Array.isArray(m.list) ? m.list : [];
  if (m.active) currentSource = m.active;
  const want = currentSource || sel.value;

  sel.innerHTML = "";
  sel.add(new Option("—", ""));
  for (const s of list) {
    if (!s || !s.id) continue;
    sel.add(new Option(s.label || s.id, s.id));
  }
  for (const opt of sel.options) {
    if (opt.value === want) { sel.value = want; break; }
  }
  if (!list.length) sel.value = "";
}

function applyLeds(l) {
  if (!l) return;
  const badge = $("leds-badge");
  const online = !!l.online;
  badge.textContent = online ? "ленты: ок" : "ленты: нет связи";
  badge.className = "pill" + (online ? "" : " offline");

  $("led-online").textContent = online ? "онлайн" : "нет связи";
  $("led-online").className = "badge" + (online ? "" : " soon-badge");
  $("led-ip").textContent = l.ip || "—";
  $("led-modes").textContent = online ? `${l.back_mode || "—"} / ${l.top_mode || "—"}` : "—";
  const total = (l.back_ma || 0) + (l.top_ma || 0);
  $("led-power").textContent = online ? `${l.back_ma || 0} + ${l.top_ma || 0} = ${total} мА` : "—";
  $("led-seq").textContent = online && l.last_seq != null ? String(l.last_seq) : "—";
}

function applyState(m) {
  state = m;
  if (m.fw) setFw(m.fw);
  applyLeds(m.leds);
  if (m.config && m.config.ambi) applyAmbiConfig(m.config.ambi);
  if (m.ambi) applyAmbiStatus(m.ambi);

  const pc = m.pc;
  const pcEl = $("pc");
  if (pc && typeof pc === "object") {
    if (!pc.online) {
      pcEl.textContent = "ПК: нет связи";
      pcEl.className = "pill offline";
    } else if (pc.idle) {
      pcEl.textContent = "ПК: простой";
      pcEl.className = "pill idle";
    } else {
      pcEl.textContent = "ПК: онлайн";
      pcEl.className = "pill";
    }
  }

  setSleep(!!m.sleeping);
  setScene(m.scene);
  applyPrompt(m.prompt);

  if (m.source != null) {
    currentSource = m.source;
    const sel = $("source");
    if (document.activeElement !== sel) {
      for (const opt of sel.options) {
        if (opt.value === m.source) { sel.value = m.source; break; }
      }
    }
  }

  for (const strip of STRIPS) {
    const l = m.lights && m.lights[strip];
    if (!l) continue;
    setModeUI(strip, l.mode);
    if (pending.has(strip)) continue;   // не дёргаем контролы, пока пользователь двигает
    if (l.color && document.activeElement !== $(`${strip}-color`)) {
      $(`${strip}-color`).value = l.color;
    }
    if (l.brightness != null) setRangeValue(strip, "brightness", l.brightness);
    if (l.speed != null) setRangeValue(strip, "speed", l.speed);
  }
  // В режиме ambilight яркость задней ленты задаётся отдельной настройкой.
  if (m.lights && m.lights.back && m.lights.back.mode === "ambilight" &&
      m.config && m.config.ambi && document.activeElement !== $("back-brightness")) {
    setRangeValue("back", "brightness", m.config.ambi.brightness);
  }

  const p = m.power || {};
  const budget = p.budget_ma || 4000;
  const back = p.back_ma || 0;
  const top = p.top_ma || 0;
  const total = p.total_ma != null ? p.total_ma : back + top;

  $("back-ma").textContent = `${back} мА`;
  $("top-ma").textContent = `${top} мА`;
  $("total-ma").textContent = total;
  $("budget-ma").textContent = budget;
  $("power-badge").textContent = `${total} мА`;

  $("back-bar").style.width = Math.min(100, back / budget * 100) + "%";
  $("top-bar").style.width = Math.min(100, top / budget * 100) + "%";
  $("total-bar").style.width = Math.min(100, total / budget * 100) + "%";
  $("limited").classList.toggle("hidden", !p.limited);

  applySettings(m.config);
}

/* ---------------------------------------------------------------- подключение */

function connect() {
  let url;
  try {
    url = normalizeUrl($("url").value);
  } catch {
    showError("Некорректный адрес платы");
    return;
  }
  $("url").value = url;
  storeUrl(url);

  if (ws) {
    ws.onclose = null;
    ws.close();
  }
  setStatus("connecting", "подключаюсь…");
  ws = new WebSocket(url);

  ws.onopen = () => {
    connected = true;
    everConnected = true;
    $("connect").textContent = "Отключиться";
    setStatus("online", "подключено");
    ws.send(JSON.stringify({ t: "hello", role: "web", proto: 1, name: "webui" }));
    openConnPanel(false);
  };

  ws.onmessage = (ev) => {
    let m;
    try { m = JSON.parse(ev.data); } catch { return; }
    if (m.t === "state") applyState(m);
    else if (m.t === "sources") applySources(m);
    else if (m.t === "ambi.preview") renderAmbiPreview(m.zones);
    else if (m.t === "hello") {
      setFw(m.fw);
      setStatus("online", `плата ${m.fw || ""}`.trim());
    } else if (m.t === "error") {
      showError(m.msg || "ошибка платы");
    }
  };

  ws.onclose = () => {
    connected = false;
    clearPending("back");
    clearPending("top");
    $("connect").textContent = "Подключиться";
    setStatus("offline", "нет связи");
    if (everConnected) showError("Связь с платой потеряна. Открой «Подключение».");
  };

  ws.onerror = () => setStatus("offline", "ошибка связи");
}

function disconnect() {
  if (ws) ws.close();
}

/* ---------------------------------------------------------------- привязки */

function bindStrip(strip) {
  document.querySelectorAll(`#${strip}-modes button`).forEach((b) => {
    b.addEventListener("click", () => {
      setModeUI(strip, b.dataset.mode);
      sendLights(strip, { mode: b.dataset.mode }, true);
    });
  });

  $(`${strip}-color`).addEventListener("input", (e) => {
    sendLights(strip, { color: e.target.value });
  });

  $(`${strip}-brightness`).addEventListener("input", (e) => {
    const v = Number(e.target.value);
    $(`${strip}-brightness-v`).textContent = `${v}%`;
    if (strip === "back" && isBackAmbi()) {
      const slider = $("ambi-brightness");
      if (slider) slider.value = v;
      setOut("ambi-brightness-v", `${v}%`);
      sendAmbiConfig();
      return;
    }
    sendLights(strip, { brightness: v });
  });

  $(`${strip}-speed`).addEventListener("input", (e) => {
    const v = Number(e.target.value);
    $(`${strip}-speed-v`).textContent = String(v);
    sendLights(strip, { speed: v });
  });
}

function applyPreset(name) {
  if (name === "off") {
    sendScene("all", false);
  } else if (name === "desk") {
    sendScene("desk", !sceneIs("desk"));
  } else if (name === "white") {
    setModeUI("top", "color");
    setModeUI("back", "off");
    sendLights("top", { mode: "color", color: "#ffffff", brightness: 100 }, true);
    sendLights("back", { mode: "off" }, true);
  } else if (name === "rainbow") {
    STRIPS.forEach((s) => {
      setModeUI(s, "rainbow");
      sendLights(s, { mode: "rainbow", brightness: 60, speed: 50 }, true);
    });
  } else if (name === "show") {
    setModeUI("top", "color");
    setModeUI("back", "rainbow");
    sendLights("top", { mode: "color", color: "#ffffff", brightness: 100 }, true);
    sendLights("back", { mode: "rainbow", brightness: 60, speed: 50 }, true);
  }
}

/* ---------------------------------------------------------------- вкладки */

function showPage(name) {
  if (!PAGES.includes(name)) name = "light";
  for (const p of PAGES) {
    const el = $(`page-${p}`);
    const on = p === name;
    if (el) {
      el.classList.toggle("hidden", !on);
      el.hidden = !on;
      el.classList.toggle("active", on);
    }
  }
  document.querySelectorAll(".tab").forEach((t) => {
    const on = t.dataset.page === name;
    t.classList.toggle("active", on);
    if (on) t.setAttribute("aria-current", "page");
    else t.removeAttribute("aria-current");
  });
  try { history.replaceState(null, "", `#${name}`); } catch { /* file:// */ }
}

/* ---------------------------------------------------------------- старт */

function init() {
  const saved = loadUrl();
  $("url").value = saved || defaultUrl();

  STRIPS.forEach(bindStrip);
  bindAmbilight();
  bindEncoder();

  $("conn-toggle").addEventListener("click", () => {
    const isOpen = !$("conn-panel").classList.contains("hidden");
    openConnPanel(!isOpen);
  });

  $("connect").addEventListener("click", () => {
    if (connected) disconnect();
    else connect();
  });

  $("url").addEventListener("keydown", (e) => {
    if (e.key === "Enter" && !connected) connect();
  });

  document.querySelectorAll("[data-preset]").forEach((b) => {
    b.addEventListener("click", () => applyPreset(b.dataset.preset));
  });

  $("source").addEventListener("change", (e) => {
    const player = e.target.value;
    if (!player) return;
    if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
      showError("Нет связи с платой. Открой «Подключение».");
      return;
    }
    ws.send(JSON.stringify({ t: "source.set", player }));
  });

  $("lcd-brightness").addEventListener("input", (e) => {
    const v = Number(e.target.value);
    $("lcd-brightness-v").textContent = `${v}%`;
    sendConfig("lcd_brightness", v);
  });

  $("sleep-after").addEventListener("change", (e) => {
    const v = Math.round(Number(e.target.value));
    if (!Number.isFinite(v) || v < 10 || v > 86400) {
      showError("Сон задаётся в секундах, от 10 до 86400");
      if (state && state.config) e.target.value = state.config.sleep_after_s;
      return;
    }
    e.target.value = v;
    sendConfig("sleep_after_s", v, 0);
  });

  $("transition-ms").addEventListener("input", (e) => {
    const v = Number(e.target.value);
    $("transition-ms-v").textContent = `${v} мс`;
    sendConfig("transition_ms", v);
  });

  $("prompt-action").addEventListener("click", () => {
    sendScene("restore_top", true);
    applyPrompt(null);
  });

  document.querySelectorAll(".tab").forEach((t) => {
    t.addEventListener("click", () => showPage(t.dataset.page));
  });

  window.addEventListener("hashchange", () => {
    showPage(location.hash.replace(/^#/, ""));
  });

  showPage(location.hash.replace(/^#/, "") || "light");
  setStatus("offline", "не подключено");

  if (saved) connect();
  else openConnPanel(true);
}

init();
