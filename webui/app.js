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
  zones: 49,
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

/* ---------------------------------------------------------------- редактор экрана */

const SE_DEFAULT_BG = "#282828";
const SE_MAX_ELEMENTS = 20;
const SE_FONT_FAMILIES = {
  sans: { label: "Sans · пропорциональный", css: '"Trebuchet MS", "DejaVu Sans", system-ui, sans-serif' },
  mono: { label: "Mono · моноширинный", css: 'ui-monospace, "DejaVu Sans Mono", Consolas, monospace' },
  serif: { label: "Serif · с засечками", css: 'Georgia, "DejaVu Serif", "Times New Roman", serif' },
};
// Старые шаблоны и сохранённые раскладки с полем font: преобразуем в новые свойства.
const SE_LEGACY_FONTS = {
  small: { family: "mono", size: 13, weight: 400 },
  medium: { family: "mono", size: 13, weight: 400 },
  large: { family: "mono", size: 15, weight: 400 },
  xl: { family: "mono", size: 20, weight: 400 },
  title: { family: "sans", size: 30, weight: 400 },
  sub: { family: "sans", size: 24, weight: 400 },
};
const SE_DEFAULT_FONT = SE_LEGACY_FONTS.medium;

const SE_FIELD_GROUPS = [
  ["Трек", [
    ["track.title", "название трека"],
    ["track.artist", "исполнитель"],
    ["track.album", "альбом"],
    ["track.pos", "позиция"],
    ["track.len", "длительность"],
    ["track.time", "время / всего"],
    ["track.status", "статус трека"],
    ["track.liked", "лайк"],
    ["track.progress", "прогресс трека, %"],
    ["track.playing", "играет"],
  ]],
  ["Источник и устройство", [
    ["source.label", "источник музыки"],
    ["device.name", "имя платы"],
    ["device.ip", "IP-адрес платы"],
    ["pc.status", "статус ПК"],
    ["pc.online", "ПК онлайн"],
    ["scene", "сцена света"],
    ["light.back", "режим задней ленты"],
    ["light.top", "режим верхней ленты"],
  ]],
  ["Громкость", [
    ["volume.pct", "громкость, %"],
    ["volume.text", "громкость текстом"],
    ["volume.muted", "mute"],
  ]],
  ["CPU", [
    ["metrics.cpu.pct", "загрузка CPU, %"],
    ["metrics.cpu.temp", "температура CPU"],
    ["metrics.cpu.cores", "ядра CPU"],
    ["metrics.cpu.turbo", "ядра в турбо"],
    ["metrics.cpu.freq", "частота CPU"],
  ]],
  ["RAM", [
    ["metrics.ram.pct", "загрузка RAM, %"],
    ["metrics.ram.used", "занято RAM"],
    ["metrics.ram.total", "всего RAM"],
    ["metrics.ram.free", "свободно RAM"],
  ]],
  ["GPU", [
    ["metrics.gpu.pct", "загрузка GPU, %"],
    ["metrics.gpu.temp", "температура GPU"],
    ["metrics.gpu.w", "мощность GPU"],
    ["metrics.gpu.vram_pct", "VRAM, %"],
    ["metrics.gpu.vram_used", "VRAM занято"],
    ["metrics.gpu.vram_total", "VRAM всего"],
  ]],
  ["Swap, диск, ZRAM", [
    ["metrics.swap.pct", "swap, %"],
    ["metrics.swap.used", "swap занято"],
    ["metrics.swap.total", "swap всего"],
    ["metrics.disk.pct", "диск, %"],
    ["metrics.disk.used", "диск занято"],
    ["metrics.disk.total", "диск всего"],
    ["metrics.disk.read", "чтение диска"],
    ["metrics.disk.write", "запись диска"],
    ["metrics.zram.pct", "zram, %"],
    ["metrics.zram.used", "zram занято"],
    ["metrics.zram.total", "zram всего"],
  ]],
  ["Сеть", [
    ["metrics.net.rx", "приём"],
    ["metrics.net.tx", "отдача"],
    ["metrics.net.iface", "интерфейс"],
    ["metrics.net.up", "состояние линка"],
    ["metrics.net.speed", "скорость линка"],
  ]],
  ["Плата", [
    ["board.temp", "температура чипа"],
    ["board.uptime", "uptime"],
    ["board.heap", "heap свободно/мин"],
    ["board.rssi", "RSSI Wi-Fi"],
    ["board.fw", "версия прошивки"],
    ["board.ip", "IP-адрес платы"],
  ]],
];

const SE_FIELD_LABELS = {};
for (const [, items] of SE_FIELD_GROUPS) {
  for (const [key, label] of items) SE_FIELD_LABELS[key] = label;
}

const SE_BAR_FIELDS = [
  ["track.progress", "прогресс трека"],
  ["volume.pct", "громкость"],
  ["metrics.cpu.pct", "CPU"],
  ["metrics.ram.pct", "RAM"],
  ["metrics.gpu.pct", "GPU"],
  ["metrics.gpu.vram_pct", "GPU VRAM"],
  ["metrics.swap.pct", "swap"],
  ["metrics.disk.pct", "диск"],
  ["metrics.zram.pct", "zram"],
];

const SE_ICON_FIELDS = [
  ["track.status", "статус трека (play/pause/стоп)"],
  ["track.playing", "играет"],
  ["track.liked", "лайк"],
  ["volume.muted", "mute"],
  ["pc.online", "ПК онлайн"],
  ["light.back", "задняя лента"],
  ["light.top", "верхняя лента"],
];

const SE_SAMPLE = {
  "track.title": "Группа крови",
  "track.artist": "Кино",
  "track.album": "Группа крови",
  "track.pos": "1:23",
  "track.len": "3:45",
  "track.time": "1:23 / 3:45",
  "track.status": "играет",
  "track.liked": "да",
  "track.progress": "37%",
  "track.playing": "да",
  "source.label": "Spotify",
  "device.name": "inakenti",
  "device.ip": "192.168.0.168",
  "pc.status": "ПК: онлайн",
  "pc.online": "онлайн",
  "scene": "Обычно",
  "light.back": "Ambient",
  "light.top": "Цвет",
  "volume.pct": "62",
  "volume.text": "62%",
  "volume.muted": "нет",
  "metrics.cpu.pct": "28%",
  "metrics.cpu.temp": "54C",
  "metrics.cpu.cores": "16",
  "metrics.cpu.turbo": "10/16",
  "metrics.cpu.freq": "3.2 ГГц",
  "metrics.ram.pct": "63%",
  "metrics.ram.used": "9.6 ГБ",
  "metrics.ram.total": "15.2 ГБ",
  "metrics.ram.free": "5.6 ГБ",
  "metrics.gpu.pct": "14%",
  "metrics.gpu.temp": "41C",
  "metrics.gpu.w": "38W",
  "metrics.gpu.vram_pct": "15%",
  "metrics.gpu.vram_used": "1.2 ГБ",
  "metrics.gpu.vram_total": "8.0 ГБ",
  "metrics.swap.pct": "41%",
  "metrics.swap.used": "3.2 ГБ",
  "metrics.swap.total": "7.8 ГБ",
  "metrics.disk.pct": "87%",
  "metrics.disk.used": "420 ГБ",
  "metrics.disk.total": "500 ГБ",
  "metrics.disk.read": "1.2 МБ/с",
  "metrics.disk.write": "0.4 МБ/с",
  "metrics.zram.pct": "22%",
  "metrics.zram.used": "1.1 ГБ",
  "metrics.zram.total": "4.9 ГБ",
  "metrics.net.rx": "1.2 МБ/с",
  "metrics.net.tx": "412 КБ/с",
  "metrics.net.iface": "eno1",
  "metrics.net.up": "подключено",
  "metrics.net.speed": "1000 Мбит/с",
  "board.temp": "42C",
  "board.uptime": "3h 25m",
  "board.heap": "142/96K",
  "board.rssi": "-55 dBm",
  "board.fw": "0.13.0",
  "board.ip": "192.168.0.168",
};

const SE_SAMPLE_BARS = {
  "track.progress": 37, "volume.pct": 62,
  "metrics.cpu.pct": 28, "metrics.ram.pct": 63,
  "metrics.gpu.pct": 14, "metrics.gpu.vram_pct": 15,
  "metrics.swap.pct": 41, "metrics.disk.pct": 87,
  "metrics.zram.pct": 22,
};

const SE_SAMPLE_ICONS = {
  "track.status": 2, "track.playing": 1, "track.liked": 1,
  "volume.muted": 0, "pc.online": 1, "light.back": 1, "light.top": 1,
};

const seBox = (x, y, w, h, color, radius = 0) => ({ type: "box", x, y, w, h, color, radius });
const seLine = (x, y, w, h, color, color2) => ({ type: "line", x, y, w, h, color, color2 });
const seText = (x, y, w, h, text, o = {}) => {
  const legacy = SE_LEGACY_FONTS[o.font] || SE_DEFAULT_FONT;
  return {
    type: "text", x, y, w, h, text,
    color: o.color || "#d4be98", bg: o.bg || SE_DEFAULT_BG,
    font_family: o.family || legacy.family,
    font_size: o.size || legacy.size,
    font_weight: o.weight || legacy.weight,
    font_italic: !!o.italic,
    letter_spacing: o.spacing || 0,
    align: o.align || "left", marquee: !!o.marquee,
  };
};
const seBar = (x, y, w, h, field, o = {}) => ({
  type: "bar", x, y, w, h, field,
  color: o.color || "#d8a657", color2: o.color2 || o.color || "#d8a657",
  rail: o.rail || "#45403d", bg: o.bg || SE_DEFAULT_BG, knob: !!o.knob,
});
const seIcon = (x, y, w, h, field, o = {}) => ({
  type: "icon", x, y, w, h, field,
  color: o.color || "#d4be98", bg: o.bg || SE_DEFAULT_BG,
});

const SE_TEMPLATES = [
  {
    id: "default",
    name: "Встроенный",
    desc: "Текущий экран прошивки, светлая тема",
    bg: "#ebdbb2",
    elements: [
      seBox(0, 0, 320, 26, "#fbf1c7"),
      seLine(0, 26, 320, 2, "#d8a657", "#e78a4e"),
      seText(10, 1, 88, 24, "inakenti", { color: "#076678", bg: "#fbf1c7", font: "large" }),
      seText(100, 1, 102, 24, "{device.ip}", { color: "#7c6f64", bg: "#fbf1c7", font: "small", align: "center" }),
      seText(204, 1, 110, 24, "{pc.status}", { color: "#79740e", bg: "#fbf1c7", font: "small", align: "right" }),
      seBox(4, 32, 312, 204, "#fbf1c7", 10),
      seText(16, 38, 288, 40, "{track.title}", { color: "#3c3836", bg: "#fbf1c7", font: "title", marquee: true }),
      seText(16, 80, 288, 32, "{track.artist}", { color: "#8f3f71", bg: "#fbf1c7", font: "sub", marquee: true }),
      seIcon(16, 118, 24, 24, "track.status", { color: "#98971a", bg: "#fbf1c7" }),
      seBar(46, 124, 160, 12, "track.progress", { color: "#458588", color2: "#b16286", rail: "#d5c4a1", bg: "#fbf1c7", knob: true }),
      seText(212, 118, 92, 26, "{track.time}", { color: "#3c3836", bg: "#fbf1c7", align: "right" }),
      seText(16, 150, 40, 26, "VOL", { color: "#8f3f71", bg: "#fbf1c7", font: "large" }),
      seBar(60, 157, 154, 12, "volume.pct", { color: "#689d6a", color2: "#98971a", rail: "#d5c4a1", bg: "#fbf1c7", knob: true }),
      seText(222, 150, 54, 26, "{volume.text}", { color: "#427b58", bg: "#fbf1c7", font: "xl", align: "right" }),
      seIcon(282, 153, 22, 20, "track.liked", { color: "#cc241d", bg: "#fbf1c7" }),
      seText(16, 194, 288, 28, "Источник: {source.label}", { color: "#076678", bg: "#fbf1c7", font: "xl" }),
    ],
  },
  {
    id: "player",
    name: "Плеер",
    desc: "Тёмная карточка, крупные трек и исполнитель",
    bg: "#282828",
    elements: [
      seBox(0, 0, 320, 26, "#32302f"),
      seLine(0, 26, 320, 2, "#d8a657", "#e78a4e"),
      seText(10, 1, 88, 24, "inakenti", { color: "#d8a657", bg: "#32302f", font: "large" }),
      seText(100, 1, 102, 24, "{device.ip}", { color: "#928374", bg: "#32302f", font: "small", align: "center" }),
      seText(204, 1, 110, 24, "{pc.status}", { color: "#d4be98", bg: "#32302f", font: "small", align: "right" }),
      seBox(4, 32, 312, 204, "#32302f", 10),
      seText(16, 38, 288, 40, "{track.title}", { color: "#d4be98", bg: "#32302f", font: "title", marquee: true }),
      seText(16, 82, 288, 28, "{track.artist}", { color: "#d3869b", bg: "#32302f", font: "sub", marquee: true }),
      seIcon(16, 118, 24, 24, "track.status", { color: "#a9b665", bg: "#32302f" }),
      seBar(46, 124, 160, 12, "track.progress", { color: "#d8a657", color2: "#e78a4e", rail: "#45403d", bg: "#32302f", knob: true }),
      seText(212, 118, 92, 26, "{track.time}", { color: "#d4be98", bg: "#32302f", align: "right" }),
      seText(16, 150, 38, 26, "VOL", { color: "#d3869b", bg: "#32302f", font: "large" }),
      seBar(60, 157, 154, 12, "volume.pct", { color: "#89b482", color2: "#a9b665", rail: "#45403d", bg: "#32302f", knob: true }),
      seText(222, 150, 54, 26, "{volume.text}", { color: "#89b482", bg: "#32302f", font: "xl", align: "right" }),
      seIcon(282, 153, 22, 20, "track.liked", { color: "#ea6962", bg: "#32302f" }),
      seText(16, 194, 288, 28, "Источник: {source.label}", { color: "#7daea3", bg: "#32302f", font: "xl" }),
    ],
  },
  {
    id: "metrics",
    name: "Метрики",
    desc: "CPU, RAM, GPU, сеть и плата на одном экране",
    bg: "#282828",
    elements: [
      seBox(0, 0, 320, 26, "#32302f"),
      seLine(0, 26, 320, 2, "#d8a657", "#e78a4e"),
      seText(10, 1, 88, 24, "inakenti", { color: "#d8a657", bg: "#32302f", font: "large" }),
      seText(100, 1, 102, 24, "{device.ip}", { color: "#928374", bg: "#32302f", font: "small", align: "center" }),
      seText(204, 1, 110, 24, "{pc.status}", { color: "#d4be98", bg: "#32302f", font: "small", align: "right" }),
      seBox(4, 32, 312, 204, "#32302f", 10),
      seText(16, 42, 60, 24, "CPU", { color: "#a9b665", bg: "#32302f", font: "large" }),
      seText(76, 40, 228, 26, "{metrics.cpu.pct} · {metrics.cpu.temp} · {metrics.cpu.freq}", { color: "#d4be98", bg: "#32302f", align: "right" }),
      seBar(16, 68, 288, 10, "metrics.cpu.pct", { color: "#a9b665", color2: "#d8a657", rail: "#45403d", bg: "#32302f" }),
      seText(16, 90, 60, 24, "RAM", { color: "#7daea3", bg: "#32302f", font: "large" }),
      seText(76, 88, 228, 26, "{metrics.ram.pct} · {metrics.ram.free} своб.", { color: "#d4be98", bg: "#32302f", align: "right" }),
      seBar(16, 114, 288, 10, "metrics.ram.pct", { color: "#7daea3", color2: "#89b482", rail: "#45403d", bg: "#32302f" }),
      seText(16, 136, 60, 24, "GPU", { color: "#d3869b", bg: "#32302f", font: "large" }),
      seText(76, 134, 228, 26, "{metrics.gpu.pct} · {metrics.gpu.temp} · {metrics.gpu.w}", { color: "#d4be98", bg: "#32302f", align: "right" }),
      seBar(16, 160, 288, 10, "metrics.gpu.pct", { color: "#d3869b", color2: "#e78a4e", rail: "#45403d", bg: "#32302f" }),
      seText(16, 184, 288, 24, "↓ {metrics.net.rx}  ↑ {metrics.net.tx}  {metrics.net.iface}", { color: "#89b482", bg: "#32302f", align: "center" }),
      seText(16, 208, 288, 18, "Плата: {board.temp} · {board.rssi} · {board.uptime}", { color: "#928374", bg: "#32302f", font: "small", align: "center" }),
    ],
  },
  {
    id: "minimal",
    name: "Минимал",
    desc: "Только трек, время, громкость и тонкий прогресс",
    bg: "#282828",
    elements: [
      seText(16, 10, 180, 22, "inakenti · {pc.status}", { color: "#928374", bg: "#282828", font: "small" }),
      seText(204, 10, 100, 22, "{device.ip}", { color: "#928374", bg: "#282828", font: "small", align: "right" }),
      seText(16, 42, 288, 44, "{track.title}", { color: "#d4be98", bg: "#282828", font: "title", marquee: true }),
      seText(16, 92, 288, 32, "{track.artist}", { color: "#928374", bg: "#282828", font: "sub", marquee: true }),
      seText(16, 132, 140, 28, "{track.pos} / {track.len}", { color: "#d4be98", bg: "#282828", font: "large" }),
      seIcon(164, 132, 28, 28, "track.status", { color: "#d8a657", bg: "#282828" }),
      seIcon(200, 134, 24, 24, "track.liked", { color: "#ea6962", bg: "#282828" }),
      seText(224, 132, 80, 28, "{volume.text}", { color: "#89b482", bg: "#282828", font: "xl", align: "right" }),
      seText(16, 172, 288, 24, "{source.label}", { color: "#7daea3", bg: "#282828", font: "large" }),
      seBar(0, 232, 320, 4, "track.progress", { color: "#d8a657", color2: "#e78a4e", rail: "#45403d", bg: "#282828" }),
    ],
  },
  {
    id: "status",
    name: "Сеть и плата",
    desc: "Сводка сети, температуры, uptime и Wi-Fi",
    bg: "#282828",
    elements: [
      seBox(0, 0, 320, 26, "#32302f"),
      seLine(0, 26, 320, 2, "#d8a657", "#e78a4e"),
      seText(10, 1, 88, 24, "inakenti", { color: "#d8a657", bg: "#32302f", font: "large" }),
      seText(100, 1, 102, 24, "{device.ip}", { color: "#928374", bg: "#32302f", font: "small", align: "center" }),
      seText(204, 1, 110, 24, "{pc.status}", { color: "#d4be98", bg: "#32302f", font: "small", align: "right" }),
      seBox(4, 32, 312, 204, "#32302f", 10),
      seText(16, 40, 120, 24, "Сеть", { color: "#89b482", bg: "#32302f", font: "large" }),
      seText(16, 66, 142, 30, "↓ {metrics.net.rx}", { color: "#89b482", bg: "#32302f", font: "sub" }),
      seText(162, 66, 142, 30, "↑ {metrics.net.tx}", { color: "#7daea3", bg: "#32302f", font: "sub" }),
      seText(16, 100, 288, 22, "{metrics.net.iface} · {metrics.net.up} · {metrics.net.speed}", { color: "#d4be98", bg: "#32302f" }),
      seLine(16, 126, 288, 2, "#45403d", "#45403d"),
      seText(16, 134, 120, 22, "Плата", { color: "#d8a657", bg: "#32302f", font: "large" }),
      seText(16, 160, 288, 22, "Чип: {board.temp}   Uptime: {board.uptime}", { color: "#d4be98", bg: "#32302f" }),
      seText(16, 184, 288, 22, "Heap: {board.heap}   RSSI: {board.rssi}", { color: "#d4be98", bg: "#32302f" }),
      seText(16, 208, 288, 20, "fw {board.fw}   {device.ip}", { color: "#928374", bg: "#32302f", font: "small" }),
    ],
  },
];

const SE_TYPE_LABELS = { box: "Карточка", line: "Линия", text: "Текст", bar: "Полоса", icon: "Иконка" };

let screenCfg = null;
let screenSelected = 0;
let screenDirty = false;
let screenBoardSig = "";
let screenIgnoreUntil = 0;
let screenPending = false;
let screenPendingTimer = 0;

function seEsc(s) {
  return String(s == null ? "" : s).replace(/[&<>"']/g, (ch) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
  }[ch]));
}

function seNum(v, fallback) {
  const n = Number(v);
  return Number.isFinite(n) ? Math.round(n) : fallback;
}

function seColor(v, fallback) {
  return typeof v === "string" && /^#[0-9a-f]{6}$/i.test(v) ? v.toLowerCase() : fallback;
}

function seNormFont(raw) {
  const legacy = SE_LEGACY_FONTS[raw && raw.font] || SE_DEFAULT_FONT;
  const family = raw && typeof raw.font_family === "string" && raw.font_family
    ? raw.font_family : legacy.family;
  const size = raw && raw.font_size != null && raw.font_size !== ""
    ? seNum(raw.font_size, legacy.size) : legacy.size;
  const weight = raw && raw.font_weight != null && raw.font_weight !== ""
    ? seNum(raw.font_weight, legacy.weight) : legacy.weight;
  const spacing = raw && raw.letter_spacing != null && raw.letter_spacing !== ""
    ? seNum(raw.letter_spacing, 0) : 0;
  const italic = !!(raw && (raw.font_italic === true || raw.font_italic === 1 ||
    raw.font_italic === "true" || raw.italic === true));
  return {
    font_family: family,
    font_size: size,
    font_weight: weight,
    font_italic: italic,
    letter_spacing: spacing,
  };
}

function seNormEl(raw) {
  raw = raw || {};
  const type = ["box", "line", "text", "bar", "icon"].includes(raw.type) ? raw.type : "text";
  const defColor = type === "box" ? "#32302f"
    : (type === "line" || type === "bar") ? "#d8a657" : "#d4be98";
  const color = seColor(raw.color, defColor);
  return {
    type,
    x: seNum(raw.x, 0),
    y: seNum(raw.y, 0),
    w: Math.max(1, seNum(raw.w, 100)),
    h: Math.max(1, seNum(raw.h, 20)),
    color,
    color2: seColor(raw.color2, color),
    rail: seColor(raw.rail, "#45403d"),
    bg: seColor(raw.bg, SE_DEFAULT_BG),
    radius: Math.max(0, Math.min(30, seNum(raw.radius, 0))),
    ...seNormFont(raw),
    align: ["left", "center", "right"].includes(raw.align) ? raw.align : "left",
    marquee: !!raw.marquee,
    knob: !!raw.knob,
    text: typeof raw.text === "string" ? raw.text : "",
    field: typeof raw.field === "string" ? raw.field
      : (type === "icon" ? "track.status" : type === "bar" ? "track.progress" : ""),
  };
}

function seNormCfg(raw) {
  const template = raw && typeof raw.template === "string" && raw.template ? raw.template : "custom";
  const bg = seColor(raw && raw.bg, SE_DEFAULT_BG);
  const elements = raw && Array.isArray(raw.elements)
    ? raw.elements.slice(0, SE_MAX_ELEMENTS).map(seNormEl) : [];
  return { template, bg, elements };
}

function seConfigSig(raw) {
  const cfg = seNormCfg(raw);
  if (cfg.template === "default" || !cfg.elements.length) {
    return JSON.stringify({ template: "default", bg: SE_DEFAULT_BG, elements: [] });
  }
  return JSON.stringify(cfg);
}

function seCfgFromState(raw) {
  const cfg = seNormCfg(raw);
  if (!raw || cfg.template === "default" || !cfg.elements.length) {
    const tpl = SE_TEMPLATES.find((t) => t.id === "default");
    return { template: "default", bg: tpl.bg, elements: tpl.elements.map(seNormEl) };
  }
  return cfg;
}

function sePayloadFromCfg(cfg) {
  const template = cfg.template || "custom";
  if (template === "default") {
    return { template: "default", bg: SE_DEFAULT_BG, elements: [] };
  }
  return {
    template,
    bg: seColor(cfg.bg, SE_DEFAULT_BG),
    elements: cfg.elements.map((raw) => {
      const e = seNormEl(raw);
      const out = { type: e.type, x: e.x, y: e.y, w: e.w, h: e.h, color: e.color };
      if (e.type === "box") {
        out.radius = e.radius;
      } else if (e.type === "line") {
        out.color2 = e.color2;
      } else if (e.type === "text") {
        out.text = e.text;
        out.bg = e.bg;
        out.font_family = e.font_family;
        out.font_size = e.font_size;
        out.font_weight = e.font_weight;
        out.font_italic = e.font_italic;
        out.letter_spacing = e.letter_spacing;
        out.align = e.align;
        out.marquee = e.marquee;
      } else if (e.type === "bar") {
        out.field = e.field;
        out.color2 = e.color2;
        out.rail = e.rail;
        out.bg = e.bg;
        out.knob = e.knob;
      } else if (e.type === "icon") {
        out.field = e.field;
        out.bg = e.bg;
      }
      return out;
    }),
  };
}

function seFormatText(text) {
  return String(text || "").replace(/\{([^{}]+)\}/g, (_, key) => {
    const k = key.trim();
    return Object.prototype.hasOwnProperty.call(SE_SAMPLE, k) ? SE_SAMPLE[k] : "?";
  });
}

function seFontCss(e) {
  const f = SE_FONT_FAMILIES[e.font_family] || SE_FONT_FAMILIES.mono;
  const style = e.font_italic ? "italic " : "";
  const weight = Math.max(100, Math.min(900, Number(e.font_weight) || 400));
  const size = Math.max(1, Number(e.font_size) || 14);
  return `${style}${weight} ${size}px ${f.css}`;
}

function seRoundRect(ctx, x, y, w, h, r) {
  const rr = Math.max(0, Math.min(Number(r) || 0, w / 2, h / 2));
  ctx.beginPath();
  if (!rr) {
    ctx.rect(x, y, w, h);
    return;
  }
  ctx.moveTo(x + rr, y);
  ctx.lineTo(x + w - rr, y);
  ctx.quadraticCurveTo(x + w, y, x + w, y + rr);
  ctx.lineTo(x + w, y + h - rr);
  ctx.quadraticCurveTo(x + w, y + h, x + w - rr, y + h);
  ctx.lineTo(x + rr, y + h);
  ctx.quadraticCurveTo(x, y + h, x, y + h - rr);
  ctx.lineTo(x, y + rr);
  ctx.quadraticCurveTo(x, y, x + rr, y);
  ctx.closePath();
}

function seRenderPreview() {
  const canvas = $("se-preview");
  if (!canvas || !canvas.getContext) return;
  const ctx = canvas.getContext("2d");
  ctx.save();
  ctx.setTransform(2, 0, 0, 2, 0, 0);
  ctx.clearRect(0, 0, 320, 240);
  ctx.fillStyle = seColor(screenCfg.bg, SE_DEFAULT_BG);
  ctx.fillRect(0, 0, 320, 240);

  for (const e of screenCfg.elements) {
    if (e.type === "box") {
      ctx.fillStyle = e.color;
      seRoundRect(ctx, e.x, e.y, e.w, e.h, e.radius);
      ctx.fill();
    } else if (e.type === "line") {
      let g;
      if (e.w >= e.h) {
        g = ctx.createLinearGradient(e.x, e.y, e.x + e.w, e.y);
      } else {
        g = ctx.createLinearGradient(e.x, e.y, e.x, e.y + e.h);
      }
      g.addColorStop(0, e.color);
      g.addColorStop(1, e.color2);
      ctx.fillStyle = g;
      ctx.fillRect(e.x, e.y, e.w, e.h);
    } else if (e.type === "text") {
      ctx.fillStyle = e.bg;
      ctx.fillRect(e.x, e.y, e.w, e.h);
      ctx.save();
      ctx.beginPath();
      ctx.rect(e.x, e.y, e.w, e.h);
      ctx.clip();
      ctx.font = seFontCss(e);
      ctx.textBaseline = "middle";
      ctx.textAlign = "left";
      const chars = Array.from(seFormatText(e.text));
      const spacing = Number(e.letter_spacing) || 0;
      const widths = chars.map((ch) => ctx.measureText(ch).width);
      const totalW = widths.reduce((a, b) => a + b, 0) + spacing * Math.max(0, chars.length - 1);
      let penX = e.align === "right" ? e.x + e.w - totalW
        : e.align === "center" ? e.x + (e.w - totalW) / 2 : e.x;
      const baseY = e.y + e.h / 2 + 0.5;
      ctx.fillStyle = e.color;
      for (let k = 0; k < chars.length; k++) {
        ctx.fillText(chars[k], penX, baseY);
        penX += widths[k] + spacing;
      }
      ctx.restore();
    } else if (e.type === "bar") {
      const pad = e.knob ? 3 : 0;
      ctx.fillStyle = e.bg;
      ctx.fillRect(e.x, e.y - pad, e.w, e.h + pad * 2);
      ctx.fillStyle = e.rail;
      seRoundRect(ctx, e.x, e.y, e.w, e.h, e.h / 2);
      ctx.fill();
      const pct = Math.max(0, Math.min(100, Number(SE_SAMPLE_BARS[e.field]) || 0));
      const fillW = Math.round(e.w * pct / 100);
      if (fillW > 0) {
        const g = ctx.createLinearGradient(e.x, e.y, e.x + e.w, e.y);
        g.addColorStop(0, e.color);
        g.addColorStop(1, e.color2);
        ctx.save();
        seRoundRect(ctx, e.x, e.y, Math.max(fillW, Math.min(e.h, fillW)), e.h, e.h / 2);
        ctx.clip();
        ctx.fillStyle = g;
        ctx.fillRect(e.x, e.y, e.w, e.h);
        ctx.restore();
      }
      if (e.knob && fillW > 0) {
        const r = e.h / 2 + 2;
        const cy = e.y + e.h / 2;
        const kx = Math.max(e.x + r, Math.min(e.x + e.w - r, e.x + fillW));
        ctx.beginPath();
        ctx.arc(kx, cy, r, 0, Math.PI * 2);
        ctx.fillStyle = "#3c3836";
        ctx.fill();
        ctx.beginPath();
        ctx.arc(kx, cy, Math.max(1, r - 3), 0, Math.PI * 2);
        ctx.fillStyle = e.color2;
        ctx.fill();
      }
    } else if (e.type === "icon") {
      ctx.fillStyle = e.bg;
      ctx.fillRect(e.x, e.y, e.w, e.h);
      const st = Number(SE_SAMPLE_ICONS[e.field]) || 0;
      if (st) {
        ctx.fillStyle = e.color;
        const { x, y, w, h } = e;
        if (e.field === "track.status") {
          const p = Math.min(w, h) / 8;
          if (st === 2) {
            ctx.beginPath();
            ctx.moveTo(x + p, y + p);
            ctx.lineTo(x + p, y + h - p);
            ctx.lineTo(x + w - p, y + h / 2);
            ctx.closePath();
            ctx.fill();
          } else if (st === 3) {
            const bw = Math.max(2, w / 3);
            ctx.fillRect(x + p + bw / 3, y + p, bw, h - 2 * p);
            ctx.fillRect(x + w - p - bw - bw / 3, y + p, bw, h - 2 * p);
          } else {
            ctx.fillRect(x + p + 2, y + p + 2, w - 2 * p - 4, h - 2 * p - 4);
          }
        } else if (e.field === "track.liked") {
          const r = Math.max(2, w / 4);
          ctx.beginPath();
          ctx.arc(x + w / 4, y + h / 3, r, 0, Math.PI * 2);
          ctx.arc(x + 3 * w / 4, y + h / 3, r, 0, Math.PI * 2);
          ctx.fill();
          ctx.beginPath();
          ctx.moveTo(x + w / 8, y + h / 2);
          ctx.lineTo(x + w - w / 8, y + h / 2);
          ctx.lineTo(x + w / 2, y + h - 1);
          ctx.closePath();
          ctx.fill();
        } else {
          const r = Math.max(1, Math.min(w, h) / 2 - 1);
          ctx.beginPath();
          ctx.arc(x + w / 2, y + h / 2, r, 0, Math.PI * 2);
          ctx.fill();
        }
      }
    }
  }

  const sel = screenCfg.elements[screenSelected];
  if (sel) {
    const pad = sel.type === "bar" && sel.knob ? 3 : 0;
    ctx.save();
    ctx.strokeStyle = "rgba(231, 138, 78, 0.9)";
    ctx.lineWidth = 1;
    ctx.setLineDash([4, 3]);
    ctx.strokeRect(sel.x + 0.5, sel.y - pad + 0.5, Math.max(1, sel.w - 1), Math.max(1, sel.h + pad * 2 - 1));
    ctx.restore();
  }
  ctx.restore();
}

function seRenderTemplates() {
  const wrap = $("se-templates");
  if (!wrap) return;
  wrap.innerHTML = "";
  for (const tpl of SE_TEMPLATES) {
    const b = document.createElement("button");
    b.type = "button";
    b.className = "se-template" + (screenCfg && screenCfg.template === tpl.id ? " active" : "");
    b.dataset.template = tpl.id;
    b.innerHTML = `<b>${seEsc(tpl.name)}</b><span>${seEsc(tpl.desc)}</span>`;
    wrap.appendChild(b);
  }
}

function seSummary(e) {
  if (e.type === "text") return e.text ? e.text : "пустой текст";
  if (e.type === "bar" || e.type === "icon") {
    return `${SE_FIELD_LABELS[e.field] || e.field || "поле не выбрано"} · ${e.field}`;
  }
  if (e.type === "box") return `карточка ${e.w}×${e.h}, скругление ${e.radius}`;
  return `линия ${e.w}×${e.h}`;
}

function seRenderList() {
  const list = $("se-list");
  if (!list) return;
  list.innerHTML = "";
  screenCfg.elements.forEach((e, i) => {
    const item = document.createElement("div");
    item.className = "se-item" + (i === screenSelected ? " active" : "");
    item.dataset.index = String(i);
    item.setAttribute("role", "listitem");
    item.innerHTML = `
      <span class="se-item-type">${seEsc(SE_TYPE_LABELS[e.type] || e.type)}</span>
      <span class="se-item-desc" title="${seEsc(seSummary(e))}">${seEsc(seSummary(e))}</span>
      <span class="se-item-btns">
        <button type="button" data-act="up" title="Выше" aria-label="Выше">↑</button>
        <button type="button" data-act="down" title="Ниже" aria-label="Ниже">↓</button>
        <button type="button" data-act="dup" title="Дублировать" aria-label="Дублировать">⧉</button>
        <button type="button" data-act="del" class="danger" title="Удалить" aria-label="Удалить">✕</button>
      </span>`;
    list.appendChild(item);
  });
}

function seNumField(label, prop, value, min, max, step = 1) {
  return `<label class="se-field"><span>${label}</span>` +
    `<input type="number" data-prop="${prop}" min="${min}" max="${max}" step="${step}" value="${Number(value) || 0}"></label>`;
}

function seColorField(label, prop, value) {
  return `<label class="se-field"><span>${label}</span>` +
    `<input type="color" data-prop="${prop}" value="${seColor(value, "#000000")}"></label>`;
}

function seOptions(entries, selected) {
  return entries.map(([value, label]) =>
    `<option value="${seEsc(value)}"${value === selected ? " selected" : ""}>${seEsc(label)}</option>`
  ).join("");
}

function sePropsHtml(e) {
  const families = Object.entries(SE_FONT_FAMILIES).map(([id, f]) => [id, f.label]);
  const aligns = [["left", "Слева"], ["center", "По центру"], ["right", "Справа"]];
  let h = `<div class="se-props-head"><h3>${seEsc(SE_TYPE_LABELS[e.type] || e.type)}</h3>` +
    `<button type="button" class="ghost" data-act="delete">Удалить</button></div>`;

  h += `<div class="se-props-grid"><div class="se-grid-4">` +
    seNumField("X", "x", e.x, 0, 319) +
    seNumField("Y", "y", e.y, 0, 239) +
    seNumField("Ширина", "w", e.w, 1, 320) +
    seNumField("Высота", "h", e.h, 1, 240) +
    `</div>`;

  if (e.type === "text") {
    h += `<label class="se-field"><span>Текст или шаблон</span>` +
      `<input type="text" data-prop="text" value="${seEsc(e.text)}" placeholder="{track.title}"></label>`;
    let insertOpts = `<option value="">— выбрать поле —</option>`;
    for (const [group, items] of SE_FIELD_GROUPS) {
      insertOpts += `<optgroup label="${seEsc(group)}">` +
        items.map(([key, label]) =>
          `<option value="${seEsc(key)}">${seEsc(label)} · {${seEsc(key)}}</option>`
        ).join("") + `</optgroup>`;
    }
    h += `<label class="se-field"><span>Вставить поле данных</span>` +
      `<select id="se-insert-field">${insertOpts}</select></label>`;
    h += `<p class="se-hint-inline">В фигурных скобках подставляются живые данные: <code>{track.title}</code>, <code>{metrics.cpu.pct}</code>, <code>{volume.text}</code>. Обычный текст остаётся как есть.</p>`;
    h += `<div class="se-grid-2">` +
      `<label class="se-field"><span>Семейство шрифта</span><select data-prop="font_family">${seOptions(families, e.font_family)}</select></label>` +
      `<label class="se-field"><span>Выравнивание</span><select data-prop="align">${seOptions(aligns, e.align)}</select></label>` +
      `</div>`;
    h += `<div class="se-grid-3">` +
      seNumField("Размер, px", "font_size", e.font_size, 6, 64) +
      seNumField("Толщина", "font_weight", e.font_weight, 100, 900, 100) +
      seNumField("Интервал, px", "letter_spacing", e.letter_spacing, -4, 16) +
      `</div>`;
    h += `<p class="se-hint-inline">Размер 6–64 px; толщина 100–900 (400 обычный, 700 жирный, 900 тяжёлый); интервал букв от −4 до 16 px.</p>`;
    h += `<div class="se-colors-2">` +
      seColorField("Цвет текста", "color", e.color) +
      seColorField("Фон блока", "bg", e.bg) +
      `</div>`;
    h += `<label class="check-row"><input type="checkbox" data-prop="font_italic"${e.font_italic ? " checked" : ""}>` +
      `<span>Курсив (наклон шрифта)</span></label>`;
    h += `<label class="check-row"><input type="checkbox" data-prop="marquee"${e.marquee ? " checked" : ""}>` +
      `<span>Бегущая строка, если текст не помещается</span></label>`;
  } else if (e.type === "bar") {
    h += `<label class="se-field"><span>Поле данных (0..100%)</span>` +
      `<select data-prop="field">${seOptions(SE_BAR_FIELDS, e.field)}</select></label>`;
    h += `<div class="se-color-3">` +
      seColorField("Заливка", "color", e.color) +
      seColorField("Заливка 2", "color2", e.color2) +
      seColorField("Рельса", "rail", e.rail) +
      seColorField("Фон блока", "bg", e.bg) +
      `</div>`;
    h += `<label class="check-row"><input type="checkbox" data-prop="knob"${e.knob ? " checked" : ""}>` +
      `<span>Ручка на конце полосы (нужен отступ 3 px)</span></label>`;
  } else if (e.type === "icon") {
    h += `<label class="se-field"><span>Поле данных</span>` +
      `<select data-prop="field">${seOptions(SE_ICON_FIELDS, e.field)}</select></label>`;
    h += `<div class="se-colors-2">` +
      seColorField("Цвет значка", "color", e.color) +
      seColorField("Фон блока", "bg", e.bg) +
      `</div>`;
  } else if (e.type === "box") {
    h += `<div class="se-colors-2">` +
      seColorField("Цвет карточки", "color", e.color) +
      `<label class="se-field"><span>Скругление</span>` +
      `<input type="number" data-prop="radius" min="0" max="30" step="1" value="${Number(e.radius) || 0}"></label>` +
      `</div>`;
  } else if (e.type === "line") {
    h += `<div class="se-colors-2">` +
      seColorField("Цвет 1", "color", e.color) +
      seColorField("Цвет 2", "color2", e.color2) +
      `</div>`;
  }
  h += `</div>`;
  return h;
}

function seRenderProps() {
  const box = $("se-props");
  if (!box) return;
  const e = screenCfg.elements[screenSelected];
  if (!e) {
    box.innerHTML = `<p class="hint">Выбери элемент в списке или нажми на экран.</p>`;
    return;
  }
  box.innerHTML = sePropsHtml(e);
}

function seUpdateUi() {
  const badge = $("se-badge");
  if (badge) {
    if (screenDirty) {
      badge.textContent = "не сохранено";
      badge.className = "badge soon-badge";
    } else if (screenCfg.template === "default") {
      badge.textContent = "встроенный";
      badge.className = "badge";
    } else if (screenCfg.template === "custom") {
      badge.textContent = "свой экран";
      badge.className = "badge";
    } else {
      const tpl = SE_TEMPLATES.find((t) => t.id === screenCfg.template);
      badge.textContent = tpl ? tpl.name.toLowerCase() : "свой экран";
      badge.className = "badge";
    }
  }
  const apply = $("se-apply");
  if (apply) apply.disabled = !screenDirty;
  const bg = $("se-bg");
  if (bg && document.activeElement !== bg) bg.value = seColor(screenCfg.bg, SE_DEFAULT_BG);
  const count = $("se-count");
  if (count) count.textContent = `${screenCfg.elements.length} / ${SE_MAX_ELEMENTS}`;
  const full = screenCfg.elements.length >= SE_MAX_ELEMENTS;
  document.querySelectorAll("#se-add button").forEach((b) => { b.disabled = full; });
  const note = $("se-dirty");
  if (note) {
    if (screenDirty) note.textContent = "Есть несохранённые изменения. Нажми «Применить на плату».";
    else if (!connected) note.textContent = "Нет связи с платой — раскладку можно подготовить локально и применить после подключения.";
    else note.textContent = "Раскладка совпадает с платой.";
  }
}

function seRenderAll() {
  seRenderTemplates();
  seRenderList();
  seRenderProps();
  seRenderPreview();
  seUpdateUi();
}

function seMarkDirty() {
  screenDirty = true;
  screenCfg.template = "custom";
  seRenderTemplates();
  seUpdateUi();
}

function seSelectElement(i) {
  if (i < 0 || i >= screenCfg.elements.length) return;
  screenSelected = i;
  seRenderList();
  seRenderProps();
  seRenderPreview();
}

function seLoadTemplate(id) {
  const tpl = SE_TEMPLATES.find((t) => t.id === id);
  if (!tpl) return;
  screenCfg = {
    template: tpl.id,
    bg: tpl.bg,
    elements: tpl.elements.map((el) => seNormEl(JSON.parse(JSON.stringify(el)))),
  };
  screenSelected = screenCfg.elements.length ? 0 : -1;
  screenDirty = true;
  seRenderAll();
}

function seAddElement(type) {
  if (screenCfg.elements.length >= SE_MAX_ELEMENTS) {
    showError("На экране уже 20 элементов — это максимум");
    return;
  }
  const idx = screenCfg.elements.length;
  const bg = screenCfg.bg;
  const y = Math.min(12 + idx * 14, 190);
  let el;
  if (type === "text") {
    el = seNormEl({
      type: "text", x: 16, y, w: 288, h: 28, text: "Новый текст",
      color: "#d4be98", bg, font_family: "mono", font_size: 13,
      font_weight: 400, font_italic: false, letter_spacing: 0, align: "left",
    });
  } else if (type === "bar") {
    el = seNormEl({
      type: "bar", x: 16, y: Math.min(y, 210), w: 200, h: 10, field: "track.progress",
      color: "#d8a657", color2: "#e78a4e", rail: "#45403d", bg, knob: false,
    });
  } else if (type === "icon") {
    el = seNormEl({
      type: "icon", x: 16, y, w: 24, h: 24, field: "track.status",
      color: "#d4be98", bg,
    });
  } else if (type === "box") {
    el = seNormEl({
      type: "box", x: 16, y: Math.min(y, 130), w: 288, h: 80,
      color: "#32302f", radius: 10,
    });
  } else if (type === "line") {
    el = seNormEl({
      type: "line", x: 0, y: Math.min(y, 230), w: 320, h: 2,
      color: "#d8a657", color2: "#e78a4e",
    });
  } else {
    return;
  }
  screenCfg.elements.push(el);
  screenSelected = screenCfg.elements.length - 1;
  seMarkDirty();
  seRenderAll();
}

function seListAction(i, act) {
  const els = screenCfg.elements;
  if (i < 0 || i >= els.length) return;
  if (act === "up" && i > 0) {
    [els[i - 1], els[i]] = [els[i], els[i - 1]];
    screenSelected = i - 1;
  } else if (act === "down" && i < els.length - 1) {
    [els[i + 1], els[i]] = [els[i], els[i + 1]];
    screenSelected = i + 1;
  } else if (act === "dup") {
    if (els.length >= SE_MAX_ELEMENTS) {
      showError("На экране уже 20 элементов — это максимум");
      return;
    }
    const copy = seNormEl(JSON.parse(JSON.stringify(els[i])));
    copy.x = Math.min(copy.x + 6, 320 - copy.w);
    copy.y = Math.min(copy.y + 6, 240 - copy.h);
    els.splice(i + 1, 0, copy);
    screenSelected = i + 1;
  } else if (act === "del") {
    els.splice(i, 1);
    screenSelected = els.length ? Math.min(i, els.length - 1) : -1;
  } else {
    return;
  }
  seMarkDirty();
  seRenderAll();
}

function seUpdateProp(target) {
  const e = screenCfg.elements[screenSelected];
  if (!e) return;
  const prop = target.dataset.prop;
  if (!prop) return;
  let v;
  if (target.type === "checkbox") {
    v = target.checked;
  } else if (target.type === "number") {
    if (target.value === "") return;
    v = Math.round(Number(target.value));
    if (!Number.isFinite(v)) return;
  } else {
    v = target.value;
  }
  e[prop] = v;
  seMarkDirty();
  seRenderList();
  seRenderPreview();
}

function seInsertField(key) {
  const e = screenCfg.elements[screenSelected];
  if (!e || e.type !== "text" || !key) return;
  const input = $("se-props").querySelector('[data-prop="text"]');
  if (!input) return;
  const start = input.selectionStart == null ? input.value.length : input.selectionStart;
  const end = input.selectionEnd == null ? input.value.length : input.selectionEnd;
  const ins = `{${key}}`;
  const next = input.value.slice(0, start) + ins + input.value.slice(end);
  input.value = next;
  e.text = next;
  try { input.setSelectionRange(start + ins.length, start + ins.length); } catch { /* ignore */ }
  seMarkDirty();
  seRenderList();
  seRenderPreview();
}

function seValidate() {
  const els = screenCfg.elements;
  if (els.length > SE_MAX_ELEMENTS) return "Не больше 20 элементов на экране";
  const enc = new TextEncoder();
  for (let i = 0; i < els.length; i++) {
    const e = seNormEl(els[i]);
    const name = `${i + 1}. ${SE_TYPE_LABELS[e.type] || e.type}`;
    if (![e.x, e.y, e.w, e.h].every(Number.isInteger)) {
      return `${name}: координаты и размеры должны быть целыми`;
    }
    if (e.w < 1 || e.h < 1 || e.x < 0 || e.y < 0 || e.x + e.w > 320 || e.y + e.h > 240) {
      return `${name}: элемент выходит за пределы 320×240`;
    }
    if ((e.type === "text" || e.type === "bar" || e.type === "icon") && e.h > 64) {
      return `${name}: высота не больше 64 px`;
    }
    if (e.type === "bar" && e.knob && (e.y < 3 || e.y + e.h + 3 > 240 || e.h + 6 > 64)) {
      return `${name}: ручке полосы нужен отступ 3 px и высота до 58 px`;
    }
    if (e.type === "icon" && (e.w < 4 || e.h < 4)) {
      return `${name}: иконка не меньше 4×4`;
    }
    if (e.type === "text" && !SE_FONT_FAMILIES[e.font_family]) {
      return `${name}: выбери семейство шрифта sans/mono/serif`;
    }
    if (e.type === "text" && (!Number.isInteger(e.font_size) || e.font_size < 6 || e.font_size > 64)) {
      return `${name}: размер шрифта должен быть 6..64 px`;
    }
    if (e.type === "text" && (!Number.isInteger(e.font_weight) || e.font_weight < 100 || e.font_weight > 900)) {
      return `${name}: толщина шрифта должна быть 100..900`;
    }
    if (e.type === "text" && (!Number.isInteger(e.letter_spacing) || e.letter_spacing < -4 || e.letter_spacing > 16)) {
      return `${name}: интервал букв должен быть от -4 до 16 px`;
    }
    if (e.type === "text" && enc.encode(e.text || "").length > 71) {
      return `${name}: текст длиннее 71 байта (кириллица занимает ~2 байта на букву)`;
    }
    if (e.type === "text" && /[\x00-\x1f]/.test(e.text || "")) {
      return `${name}: убери управляющие символы из текста`;
    }
    if ((e.type === "bar" || e.type === "icon") && !(e.field || "").trim()) {
      return `${name}: выбери поле данных`;
    }
    if ((e.type === "bar" || e.type === "icon") && enc.encode(e.field || "").length > 71) {
      return `${name}: имя поля слишком длинное`;
    }
  }
  return null;
}

function seSendPayload(payload, okText) {
  if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
    showError("Нет связи с платой. Открой «Подключение».");
    return false;
  }
  ws.send(JSON.stringify({ t: "config.set", key: "screen.config", value: payload }));
  screenBoardSig = seConfigSig(payload);
  screenPending = true;
  screenIgnoreUntil = Date.now() + 300;
  clearTimeout(screenPendingTimer);
  screenPendingTimer = setTimeout(() => { screenPending = false; }, 700);
  screenDirty = false;
  seUpdateUi();
  if (okText) showToast(okText);
  return true;
}

function seApply() {
  if (!screenDirty) return;
  const err = seValidate();
  if (err) {
    showError(err);
    return;
  }
  const payload = sePayloadFromCfg(screenCfg);
  seSendPayload(payload, "Экран отправлен на плату");
}

function seResetBuiltin() {
  if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
    showError("Нет связи с платой. Открой «Подключение».");
    return;
  }
  const tpl = SE_TEMPLATES.find((t) => t.id === "default");
  screenCfg = {
    template: "default",
    bg: tpl.bg,
    elements: tpl.elements.map((el) => seNormEl(JSON.parse(JSON.stringify(el)))),
  };
  screenSelected = 0;
  seRenderAll();
  seSendPayload(
    { template: "default", bg: SE_DEFAULT_BG, elements: [] },
    "Встроенный экран возвращён",
  );
}

function seReloadFromBoard() {
  if (!state || !state.config || !state.config.screen) {
    showError("Плата ещё не прислала раскладку экрана");
    return;
  }
  screenDirty = false;
  screenBoardSig = "";
  seApplyStateConfig(state.config.screen, true);
  showToast("Раскладка загружена с платы");
}

function seApplyStateConfig(raw, force = false) {
  if (!raw) return;
  const now = Date.now();
  if (!force && now < screenIgnoreUntil) return;
  if (!force && screenPending && now >= screenIgnoreUntil) screenPending = false;
  const sig = seConfigSig(raw);
  if (!force && sig === screenBoardSig) return;
  screenBoardSig = sig;
  if (screenDirty && !force) return;
  const next = seCfgFromState(raw);
  if (!force && seConfigSig(next) === seConfigSig(screenCfg)) {
    screenDirty = false;
    seUpdateUi();
    return;
  }
  const keepSel = screenSelected;
  screenCfg = next;
  screenSelected = screenCfg.elements.length
    ? Math.min(Math.max(keepSel, 0), screenCfg.elements.length - 1) : -1;
  screenDirty = false;
  screenPending = false;
  seRenderAll();
}

function bindScreenEditor() {
  screenCfg = seCfgFromState(null);
  screenSelected = 0;
  seRenderAll();

  $("se-preview").addEventListener("click", (ev) => {
    const canvas = $("se-preview");
    const rect = canvas.getBoundingClientRect();
    if (!rect.width || !rect.height) return;
    const x = (ev.clientX - rect.left) / rect.width * 320;
    const y = (ev.clientY - rect.top) / rect.height * 240;
    for (let i = screenCfg.elements.length - 1; i >= 0; i--) {
      const e = screenCfg.elements[i];
      const pad = e.type === "bar" && e.knob ? 3 : 0;
      if (x >= e.x && x <= e.x + e.w && y >= e.y - pad && y <= e.y + e.h + pad) {
        seSelectElement(i);
        return;
      }
    }
  });

  $("se-bg").addEventListener("input", (ev) => {
    screenCfg.bg = ev.target.value;
    seMarkDirty();
    seRenderPreview();
  });

  $("se-templates").addEventListener("click", (ev) => {
    const b = ev.target.closest("button[data-template]");
    if (b) seLoadTemplate(b.dataset.template);
  });

  $("se-list").addEventListener("click", (ev) => {
    const item = ev.target.closest(".se-item");
    if (!item) return;
    const i = Number(item.dataset.index);
    const btn = ev.target.closest("button[data-act]");
    if (btn) {
      ev.stopPropagation();
      seListAction(i, btn.dataset.act);
    } else {
      seSelectElement(i);
    }
  });

  $("se-add").addEventListener("click", (ev) => {
    const b = ev.target.closest("button[data-add]");
    if (b) seAddElement(b.dataset.add);
  });

  $("se-props").addEventListener("click", (ev) => {
    const b = ev.target.closest('button[data-act="delete"]');
    if (!b) return;
    const i = screenSelected;
    if (i < 0) return;
    screenCfg.elements.splice(i, 1);
    screenSelected = screenCfg.elements.length ? Math.min(i, screenCfg.elements.length - 1) : -1;
    seMarkDirty();
    seRenderAll();
  });

  $("se-props").addEventListener("input", (ev) => {
    const t = ev.target;
    if (!t.dataset || !t.dataset.prop) return;
    if (t.tagName === "SELECT" || t.type === "checkbox") return;
    seUpdateProp(t);
  });

  $("se-props").addEventListener("change", (ev) => {
    const t = ev.target;
    if (t.id === "se-insert-field") {
      seInsertField(t.value);
      t.value = "";
      return;
    }
    if (!t.dataset || !t.dataset.prop) return;
    if (t.tagName === "SELECT" || t.type === "checkbox") seUpdateProp(t);
  });

  $("se-apply").addEventListener("click", seApply);
  $("se-builtin").addEventListener("click", seResetBuiltin);
  $("se-reload").addEventListener("click", seReloadFromBoard);
}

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
  setOut("ambi-preview-meta", `Зон: ${ambiCfg.zones} — как их видит плата`);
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
  setOut("ambi-preview-meta", `Зон: ${zones.length} — как их видит плата`);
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

/* ---------------------------------------------------------------- метрики */

const METRIC_ORDER = ["cpu", "ram", "gpu", "swap", "disk", "zram"];
const METRIC_NAMES = { cpu: "CPU", ram: "RAM", gpu: "GPU", swap: "Swap", disk: "Диск", zram: "ZRAM" };
const METRIC_HINTS = {
  cpu: "загрузка, температура, частота, турбо",
  ram: "занято и свободно",
  gpu: "загрузка, температура, ватты, VRAM",
  swap: "занято, I/O",
  disk: "занято, чтение/запись, busy",
  zram: "занято, сжатие",
};
const METRIC_COLOR_DEFAULTS = {
  cpu: "#a9b665", ram: "#7daea3", gpu: "#d3869b",
  swap: "#e78a4e", disk: "#89b482", zram: "#d8a657",
};
const METRIC_DEFAULTS = {
  interval_ms: 1000,
  order: [...METRIC_ORDER],
  enabled: { cpu: true, ram: true, gpu: true, swap: true, disk: true, zram: true },
  units: { temp: "C", mem: "auto", net: "auto", freq: "auto" },
  colors: { ...METRIC_COLOR_DEFAULTS },
  thresholds: { warn: 60, crit: 85 },
  net: { rx_color: "#89b482", tx_color: "#7daea3", scale: "auto" },
};
const METRIC_SAMPLE = {
  cpu: { pct: 28, temp: 54, freq_mhz: 3200, cores: 16, turbo_cores: 10, non_turbo_cores: 6 },
  ram: { pct: 63, used_mb: 9800, total_mb: 15600, free_mb: 5800 },
  gpu: { pct: 14, temp: 41, power_w: 38, vram_pct: 15, vram_used_mb: 1200, vram_total_mb: 8000 },
  swap: { pct: 41, used_mb: 3300, total_mb: 8000, in_mb_s: 0, out_mb_s: 0 },
  disk: { pct: 87, used_gb: 420, total_gb: 500, read_mb_s: 1.2, write_mb_s: 0.4, busy_pct: 3 },
  zram: { pct: 22, used_mb: 1100, total_mb: 5000, compr_ratio: 2.4 },
  net: {
    iface: "eno1", up: true, speed_mbps: 1000, rx_bps: 120000, tx_bps: 40000,
    rx_total: 123456789, tx_total: 98765432, rx_session: 1234567, tx_session: 765432,
  },
};

let metricsCfg = cloneMetrics(METRIC_DEFAULTS);
let metricsValid = true;
let latestMetrics = null;
let netData = null;
let netHistory = [];
let netHistoryIface = "";
let netHistoryIntervalMs = 1000;
let netResizeRaf = 0;
let components = { encoder: true, display: true, light_back: true, light_top: true };

const isNum = (v) => typeof v === "number" && Number.isFinite(v);
const clampNum = (v, lo, hi) => Math.min(hi, Math.max(lo, v));

function cloneMetrics(src) {
  return {
    interval_ms: src.interval_ms,
    order: [...src.order],
    enabled: { ...src.enabled },
    units: { ...src.units },
    colors: { ...src.colors },
    thresholds: { ...src.thresholds },
    net: { ...src.net },
  };
}

function normHex(v, fallback) {
  const s = String(v || "").toLowerCase();
  return /^#[0-9a-f]{6}$/.test(s) ? s : fallback;
}

function hexToRgba(hex, alpha) {
  const h = normHex(hex, "#89b482");
  const r = parseInt(h.slice(1, 3), 16);
  const g = parseInt(h.slice(3, 5), 16);
  const b = parseInt(h.slice(5, 7), 16);
  return `rgba(${r}, ${g}, ${b}, ${alpha})`;
}

function fmtTemp(c) {
  if (!isNum(c)) return "--";
  if (metricsCfg.units.temp === "F") return `${Math.round(c * 9 / 5 + 32)}°F`;
  return `${Math.round(c)}°C`;
}

function fmtMem(mb) {
  if (!isNum(mb) || mb < 0) return "--";
  const u = metricsCfg.units.mem;
  if (u === "GB") return `${(mb / 1024).toFixed(1)} ГБ`;
  if (u === "MB") return `${Math.round(mb)} МБ`;
  return mb >= 1024 ? `${(mb / 1024).toFixed(1)} ГБ` : `${Math.round(mb)} МБ`;
}

function fmtFreq(mhz) {
  if (!isNum(mhz) || mhz <= 0) return "--";
  const u = metricsCfg.units.freq;
  if (u === "MHz") return `${Math.round(mhz)} МГц`;
  if (u === "GHz") return `${(mhz / 1000).toFixed(2)} ГГц`;
  return mhz >= 1000 ? `${(mhz / 1000).toFixed(1)} ГГц` : `${Math.round(mhz)} МГц`;
}

function fmtRate(bps) {
  if (!isNum(bps) || bps < 0) return "--";
  const u = metricsCfg.units.net;
  if (u === "B/s") return `${Math.round(bps)} Б/с`;
  if (u === "KB/s") return `${(bps / 1024).toFixed(1)} КБ/с`;
  if (u === "MB/s") return `${(bps / 1048576).toFixed(2)} МБ/с`;
  if (u === "Mbit/s") return `${(bps * 8 / 1000000).toFixed(2)} Мбит/с`;
  if (bps < 1024) return `${Math.round(bps)} Б/с`;
  if (bps < 1048576) return `${(bps / 1024).toFixed(1)} КБ/с`;
  if (bps < 1073741824) return `${(bps / 1048576).toFixed(1)} МБ/с`;
  return `${(bps / 1073741824).toFixed(2)} ГБ/с`;
}

function fmtBytes(bytes) {
  if (!isNum(bytes) || bytes < 0) return "--";
  if (bytes < 1024) return `${Math.round(bytes)} Б`;
  if (bytes < 1048576) return `${Math.round(bytes / 1024)} КБ`;
  if (bytes < 1073741824) return `${(bytes / 1048576).toFixed(1)} МБ`;
  if (bytes < 1099511627776) return `${(bytes / 1073741824).toFixed(1)} ГБ`;
  return `${(bytes / 1099511627776).toFixed(2)} ТБ`;
}

function fmtUptime(sec) {
  if (!isNum(sec) || sec < 0) return "--";
  const s = Math.floor(sec);
  const d = Math.floor(s / 86400);
  const h = Math.floor((s / 3600) % 24);
  const m = Math.floor((s / 60) % 60);
  if (d) return `${d}d ${h}h ${m}m`;
  if (h) return `${h}h ${m}m`;
  if (m) return `${m}m ${s % 60}s`;
  return `${s}s`;
}

function metPct(id, data) {
  if (!data || typeof data !== "object") return NaN;
  const o = data[id];
  return o && typeof o === "object" && isNum(o.pct) ? o.pct : NaN;
}

function metricDetailText(id, m) {
  const parts = [];
  const o = m && typeof m === "object" && m[id] && typeof m[id] === "object" ? m[id] : {};
  if (id === "cpu") {
    if (isNum(o.temp)) parts.push(fmtTemp(o.temp));
    if (isNum(o.freq_mhz)) parts.push(fmtFreq(o.freq_mhz));
    if (isNum(o.turbo_cores) && isNum(o.cores)) parts.push(`турбо ${Math.round(o.turbo_cores)}/${Math.round(o.cores)}`);
    else if (isNum(o.cores)) parts.push(`ядер ${Math.round(o.cores)}`);
    if (isNum(m.ram && m.ram.free_mb)) parts.push(`RAM своб. ${fmtMem(m.ram.free_mb)}`);
  } else if (id === "ram") {
    if (isNum(o.used_mb)) parts.push(`занято ${fmtMem(o.used_mb)}`);
    if (isNum(o.free_mb)) parts.push(`свободно ${fmtMem(o.free_mb)}`);
    if (!parts.length && isNum(o.total_mb)) parts.push(`всего ${fmtMem(o.total_mb)}`);
  } else if (id === "gpu") {
    if (isNum(o.temp)) parts.push(fmtTemp(o.temp));
    if (isNum(o.power_w)) parts.push(`${Math.round(o.power_w)} Вт`);
    if (isNum(o.vram_used_mb) && isNum(o.vram_total_mb)) {
      parts.push(`VRAM ${fmtMem(o.vram_used_mb)} / ${fmtMem(o.vram_total_mb)}`);
    } else if (isNum(o.vram_pct)) parts.push(`VRAM ${Math.round(o.vram_pct)}%`);
  } else if (id === "swap") {
    if (isNum(o.used_mb) && isNum(o.total_mb)) parts.push(`${fmtMem(o.used_mb)} / ${fmtMem(o.total_mb)}`);
    if (isNum(o.in_mb_s) || isNum(o.out_mb_s)) {
      parts.push(`I/O ${isNum(o.in_mb_s) ? o.in_mb_s.toFixed(1) : "--"} / ${isNum(o.out_mb_s) ? o.out_mb_s.toFixed(1) : "--"} МБ/с`);
    }
  } else if (id === "disk") {
    if (isNum(o.used_gb) && isNum(o.total_gb)) parts.push(`${Math.round(o.used_gb)} / ${Math.round(o.total_gb)} ГБ`);
    if (isNum(o.read_mb_s) || isNum(o.write_mb_s)) {
      parts.push(`чт ${isNum(o.read_mb_s) ? o.read_mb_s.toFixed(1) : "--"} · зап ${isNum(o.write_mb_s) ? o.write_mb_s.toFixed(1) : "--"} МБ/с`);
    }
    if (isNum(o.busy_pct)) parts.push(`занят ${Math.round(o.busy_pct)}%`);
  } else if (id === "zram") {
    if (isNum(o.used_mb) && isNum(o.total_mb)) parts.push(`${fmtMem(o.used_mb)} / ${fmtMem(o.total_mb)}`);
    if (isNum(o.compr_ratio)) parts.push(`сжатие ${o.compr_ratio.toFixed(1)}x`);
  }
  return parts.length ? parts.join(" · ") : "--";
}

function updateMetBadge() {
  const el = $("met-badge");
  if (!el) return;
  const count = METRIC_ORDER.filter((id) => metricsCfg.enabled[id]).length;
  el.textContent = `${count} / ${METRIC_ORDER.length}`;
  el.className = "badge" + (count ? "" : " muted");
}

let metricsOrderSig = "";

function renderMetricsOrder() {
  const el = $("met-order");
  if (!el) return;
  const sig = metricsCfg.order.join(",");
  if (metricsOrderSig === sig && el.children.length === metricsCfg.order.length) {
    for (const id of metricsCfg.order) {
      const row = el.querySelector(`.met-order-row[data-met-id="${id}"]`);
      if (!row) return renderMetricsOrder.force();
      const on = !!metricsCfg.enabled[id];
      const cb = row.querySelector("input[data-met-enable]");
      if (cb && document.activeElement !== cb) cb.checked = on;
      row.classList.toggle("off", !on);
    }
    return;
  }
  renderMetricsOrder.force();
}

renderMetricsOrder.force = function () {
  const el = $("met-order");
  if (!el) return;
  metricsOrderSig = metricsCfg.order.join(",");
  el.innerHTML = metricsCfg.order.map((id, i) => {
    const on = !!metricsCfg.enabled[id];
    return `<div class="met-order-row${on ? "" : " off"}" role="listitem" data-met-id="${id}">
      <label class="met-order-toggle">
        <input type="checkbox" data-met-enable="${id}"${on ? " checked" : ""} aria-label="Показывать ${METRIC_NAMES[id]}">
        <span class="met-order-name"><b>${METRIC_NAMES[id]}</b><small>${METRIC_HINTS[id] || ""}</small></span>
      </label>
      <div class="met-order-btns">
        <button type="button" class="ghost" data-met-move="up" data-id="${id}" aria-label="Поднять ${METRIC_NAMES[id]}"${i === 0 ? " disabled" : ""}>↑</button>
        <button type="button" class="ghost" data-met-move="down" data-id="${id}" aria-label="Опустить ${METRIC_NAMES[id]}"${i === metricsCfg.order.length - 1 ? " disabled" : ""}>↓</button>
      </div>
    </div>`;
  }).join("");
};

function renderMetricsPreview() {
  const el = $("met-preview");
  if (!el) return;
  const data = latestMetrics || METRIC_SAMPLE;
  const src = $("met-preview-src");
  if (src) src.textContent = latestMetrics ? "Живые данные от агента" : "Пример данных — агент ещё не присылал metrics";
  const ids = metricsCfg.order.filter((id) => metricsCfg.enabled[id]);
  if (!ids.length) {
    el.innerHTML = '<p class="met-preview-empty">Все метрики выключены — экран платы покажет подсказку «включи в metrics.config».</p>';
    return;
  }
  const warn = metricsCfg.thresholds.warn;
  const crit = metricsCfg.thresholds.crit;
  el.innerHTML = ids.map((id) => {
    const pct = metPct(id, data);
    const ok = isNum(pct);
    const width = ok ? clampNum(pct, 0, 100) : 0;
    let col = metricsCfg.colors[id];
    if (ok && pct >= crit) col = "#ea6962";
    else if (ok && pct >= warn) col = "#d8a657";
    return `<div class="met-preview-row">
      <span class="met-preview-name">${METRIC_NAMES[id]}</span>
      <div class="met-preview-mid">
        <div class="met-preview-track"><i style="width:${width}%;background:${col}"></i></div>
        <div class="met-preview-detail">${seEsc(metricDetailText(id, data))}</div>
      </div>
      <span class="met-preview-pct${ok ? "" : " dim"}">${ok ? `${Math.round(pct)}%` : "--"}</span>
    </div>`;
  }).join("");
}

function syncNetColors() {
  const rx = normHex(metricsCfg.net.rx_color, "#89b482");
  const tx = normHex(metricsCfg.net.tx_color, "#7daea3");
  if ($("net-rx-swatch")) $("net-rx-swatch").style.background = rx;
  if ($("net-tx-swatch")) $("net-tx-swatch").style.background = tx;
  setOut("net-scale-label", `масштаб: ${metricsCfg.net.scale === "fixed" ? "фиксированный" : "авто"} · точек ${netHistory.length}/120`);
}

function renderMetricsConfigUI() {
  setIfIdle("met-interval", metricsCfg.interval_ms);
  setOut("met-interval-v", `${metricsCfg.interval_ms} мс`);
  setIfIdle("met-warn", metricsCfg.thresholds.warn);
  setOut("met-warn-v", `${metricsCfg.thresholds.warn}%`);
  setIfIdle("met-crit", metricsCfg.thresholds.crit);
  setOut("met-crit-v", `${metricsCfg.thresholds.crit}%`);
  setIfIdle("met-unit-temp", metricsCfg.units.temp);
  setIfIdle("met-unit-mem", metricsCfg.units.mem);
  setIfIdle("met-unit-net", metricsCfg.units.net);
  setIfIdle("met-unit-freq", metricsCfg.units.freq);
  document.querySelectorAll("[data-met-color]").forEach((input) => {
    const id = input.dataset.metColor;
    if (document.activeElement !== input && metricsCfg.colors[id]) input.value = metricsCfg.colors[id];
  });
  setIfIdle("met-net-rx", metricsCfg.net.rx_color);
  setIfIdle("met-net-tx", metricsCfg.net.tx_color);
  setIfIdle("met-net-scale", metricsCfg.net.scale);
  updateMetBadge();
  renderMetricsOrder();
  renderMetricsPreview();
  syncNetColors();
}

function applyMetricsConfig(raw) {
  if (!raw || typeof raw !== "object" || !metricsValid) return;
  const next = cloneMetrics(METRIC_DEFAULTS);

  if (isNum(raw.interval_ms)) {
    next.interval_ms = clampNum(Math.round(raw.interval_ms), 500, 10000);
  }

  const seen = new Set();
  const order = [];
  if (Array.isArray(raw.order)) {
    for (const id of raw.order) {
      if (METRIC_ORDER.includes(id) && !seen.has(id)) {
        seen.add(id);
        order.push(id);
      }
    }
  }
  for (const id of METRIC_ORDER) {
    if (!seen.has(id)) {
      seen.add(id);
      order.push(id);
    }
  }
  next.order = order;

  const en = raw.enabled && typeof raw.enabled === "object" ? raw.enabled : {};
  for (const id of METRIC_ORDER) {
    next.enabled[id] = typeof en[id] === "boolean" ? en[id] : true;
  }

  const allowedUnits = {
    temp: ["auto", "C", "F"],
    mem: ["auto", "MB", "GB"],
    net: ["auto", "B/s", "KB/s", "MB/s", "Mbit/s"],
    freq: ["auto", "MHz", "GHz"],
  };
  const units = raw.units && typeof raw.units === "object" ? raw.units : {};
  for (const key of Object.keys(allowedUnits)) {
    if (typeof units[key] === "string" && allowedUnits[key].includes(units[key])) next.units[key] = units[key];
  }

  const colors = raw.colors && typeof raw.colors === "object" ? raw.colors : {};
  for (const id of METRIC_ORDER) {
    next.colors[id] = normHex(colors[id], METRIC_COLOR_DEFAULTS[id]);
  }

  const thr = raw.thresholds && typeof raw.thresholds === "object" ? raw.thresholds : {};
  let warn = isNum(thr.warn) ? clampNum(Math.round(thr.warn), 0, 100) : 60;
  let crit = isNum(thr.crit) ? clampNum(Math.round(thr.crit), 0, 100) : 85;
  if (warn >= crit) {
    warn = 60;
    crit = 85;
  }
  next.thresholds = { warn, crit };

  const net = raw.net && typeof raw.net === "object" ? raw.net : {};
  next.net.rx_color = normHex(net.rx_color, "#89b482");
  next.net.tx_color = normHex(net.tx_color, "#7daea3");
  next.net.scale = net.scale === "fixed" ? "fixed" : "auto";

  if (isNum(next.interval_ms)) netHistoryIntervalMs = next.interval_ms;
  metricsCfg = next;
  metricsValid = true;
  const errEl = $("met-error");
  if (errEl) {
    errEl.textContent = "";
    errEl.classList.add("hidden");
  }
  renderMetricsConfigUI();
  renderNetwork();
}

function metricsPayload() {
  return {
    interval_ms: metricsCfg.interval_ms,
    order: [...metricsCfg.order],
    enabled: { ...metricsCfg.enabled },
    units: { ...metricsCfg.units },
    colors: { ...metricsCfg.colors },
    thresholds: { ...metricsCfg.thresholds },
    net: { ...metricsCfg.net },
  };
}

function pushMetricsConfig(delay = 180) {
  const { warn, crit } = metricsCfg.thresholds;
  const errEl = $("met-error");
  if (!(Number.isInteger(warn) && Number.isInteger(crit) && warn >= 0 && crit <= 100 && warn < crit)) {
    metricsValid = false;
    if (errEl) {
      errEl.textContent = "Порог warn должен быть ниже crit (оба в диапазоне 0..100).";
      errEl.classList.remove("hidden");
    }
    return false;
  }
  metricsValid = true;
  if (errEl) {
    errEl.textContent = "";
    errEl.classList.add("hidden");
  }
  if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
    showError("Нет связи с платой. Открой «Подключение».");
    return false;
  }
  sendConfig("metrics.config", metricsPayload(), delay);
  return true;
}

function bindMetrics() {
  renderMetricsConfigUI();

  $("met-interval").addEventListener("input", (e) => {
    const v = Math.round(Number(e.target.value));
    metricsCfg.interval_ms = clampNum(v, 500, 10000);
    setOut("met-interval-v", `${metricsCfg.interval_ms} мс`);
    pushMetricsConfig();
  });

  $("met-warn").addEventListener("input", (e) => {
    const v = Math.round(Number(e.target.value));
    metricsCfg.thresholds.warn = clampNum(v, 0, 100);
    setOut("met-warn-v", `${metricsCfg.thresholds.warn}%`);
    renderMetricsPreview();
    pushMetricsConfig();
  });

  $("met-crit").addEventListener("input", (e) => {
    const v = Math.round(Number(e.target.value));
    metricsCfg.thresholds.crit = clampNum(v, 0, 100);
    setOut("met-crit-v", `${metricsCfg.thresholds.crit}%`);
    renderMetricsPreview();
    pushMetricsConfig();
  });

  const unitMap = [
    ["met-unit-temp", "temp"],
    ["met-unit-mem", "mem"],
    ["met-unit-net", "net"],
    ["met-unit-freq", "freq"],
  ];
  for (const [id, key] of unitMap) {
    $(id).addEventListener("change", (e) => {
      metricsCfg.units[key] = e.target.value;
      renderMetricsPreview();
      renderNetwork();
      pushMetricsConfig(0);
    });
  }

  $("met-order").addEventListener("change", (e) => {
    const cb = e.target.closest("input[data-met-enable]");
    if (!cb) return;
    const id = cb.dataset.metEnable;
    if (!METRIC_ORDER.includes(id)) return;
    metricsCfg.enabled[id] = cb.checked;
    const row = cb.closest(".met-order-row");
    if (row) row.classList.toggle("off", !cb.checked);
    updateMetBadge();
    renderMetricsPreview();
    pushMetricsConfig(0);
  });

  $("met-order").addEventListener("click", (e) => {
    const b = e.target.closest("button[data-met-move]");
    if (!b) return;
    const id = b.dataset.id;
    const i = metricsCfg.order.indexOf(id);
    const j = b.dataset.metMove === "up" ? i - 1 : i + 1;
    if (i < 0 || j < 0 || j >= metricsCfg.order.length) return;
    [metricsCfg.order[i], metricsCfg.order[j]] = [metricsCfg.order[j], metricsCfg.order[i]];
    renderMetricsOrder();
    renderMetricsPreview();
    pushMetricsConfig(0);
  });

  document.querySelectorAll("[data-met-color]").forEach((input) => {
    input.addEventListener("input", (e) => {
      const id = e.target.dataset.metColor;
      if (!METRIC_ORDER.includes(id)) return;
      metricsCfg.colors[id] = normHex(e.target.value, METRIC_COLOR_DEFAULTS[id]);
      renderMetricsPreview();
      pushMetricsConfig();
    });
  });

  $("met-net-rx").addEventListener("input", (e) => {
    metricsCfg.net.rx_color = normHex(e.target.value, "#89b482");
    renderNetwork();
    pushMetricsConfig();
  });

  $("met-net-tx").addEventListener("input", (e) => {
    metricsCfg.net.tx_color = normHex(e.target.value, "#7daea3");
    renderNetwork();
    pushMetricsConfig();
  });

  $("met-net-scale").addEventListener("change", (e) => {
    metricsCfg.net.scale = e.target.value === "fixed" ? "fixed" : "auto";
    renderNetwork();
    pushMetricsConfig(0);
  });
}

function applyMetricsMessage(m) {
  if (!m || typeof m !== "object") return;
  latestMetrics = m;
  netData = m.net && typeof m.net === "object" ? m.net : null;
  if (netData) {
    const rx = netData.rx_bps;
    const tx = netData.tx_bps;
    if (isNum(rx) && isNum(tx)) {
      netHistory.push([Math.max(0, rx), Math.max(0, tx)]);
      while (netHistory.length > 120) netHistory.shift();
    }
  }
  renderMetricsPreview();
  renderNetwork();
}

/* ---------------------------------------------------------------- сеть */

function renderNetwork() {
  if (!$("page-network")) return;
  const hasNet = !!netData && typeof netData === "object";
  const n = hasNet ? netData : {};
  const iface = (hasNet && n.iface) ? String(n.iface) : (netHistoryIface || "");
  setOut("net-iface", iface || "--");
  const up = hasNet && typeof n.up === "boolean" ? n.up : null;
  setOut("net-up", up === null ? "--" : up ? "подключено" : "нет линка");
  setOut("net-speed", hasNet && isNum(n.speed_mbps) && n.speed_mbps > 0 ? `${Math.round(n.speed_mbps)} Мбит/с` : "--");
  setOut("net-rx-now", hasNet && isNum(n.rx_bps) ? fmtRate(n.rx_bps) : "--");
  setOut("net-tx-now", hasNet && isNum(n.tx_bps) ? fmtRate(n.tx_bps) : "--");
  setOut("net-rx-total", hasNet && isNum(n.rx_total) ? fmtBytes(n.rx_total) : "--");
  setOut("net-tx-total", hasNet && isNum(n.tx_total) ? fmtBytes(n.tx_total) : "--");
  setOut("net-rx-session", hasNet && isNum(n.rx_session) ? fmtBytes(n.rx_session) : "--");
  setOut("net-tx-session", hasNet && isNum(n.tx_session) ? fmtBytes(n.tx_session) : "--");

  const badge = $("net-state");
  if (badge) {
    if (!hasNet) {
      badge.textContent = "нет данных";
      badge.className = "badge muted";
    } else if (up) {
      badge.textContent = "подключено";
      badge.className = "badge";
    } else {
      badge.textContent = "нет линка";
      badge.className = "badge offline";
    }
  }
  setOut("net-hint", `До 120 точек с интервалом ${netHistoryIntervalMs} мс из metrics.config. «Сбросить историю» очищает только график в webui, история в RAM платы остаётся.`);
  syncNetColors();
  drawNetGraph();
}

function drawNetGraph() {
  const canvas = $("net-graph");
  if (!canvas || !canvas.getContext) return;
  const ctx = canvas.getContext("2d");
  if (!ctx) return;

  const cssW = canvas.clientWidth || 640;
  const cssH = canvas.clientHeight || 260;
  const dpr = Math.min(window.devicePixelRatio || 1, 2);
  const pxW = Math.round(cssW * dpr);
  const pxH = Math.round(cssH * dpr);
  if (canvas.width !== pxW || canvas.height !== pxH) {
    canvas.width = pxW;
    canvas.height = pxH;
  }
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, cssW, cssH);

  let maxV = 0;
  for (const s of netHistory) maxV = Math.max(maxV, s[0], s[1]);
  const scaleMax = metricsCfg.net.scale === "fixed" ? 1048576 : (maxV > 0 ? maxV * 1.15 : 1024);

  ctx.font = '12px ui-monospace, SFMono-Regular, Consolas, monospace';
  ctx.textBaseline = "middle";
  let maxLabelW = 0;
  for (let i = 0; i <= 4; i++) {
    maxLabelW = Math.max(maxLabelW, ctx.measureText(fmtRate(Math.max(0, scaleMax * (1 - i / 4)))).width);
  }
  const padL = Math.min(cssW * 0.42, Math.max(58, Math.ceil(maxLabelW) + 20));
  const padR = 14;
  const padT = 14;
  const padB = 18;
  const plotW = Math.max(1, cssW - padL - padR);
  const plotH = Math.max(1, cssH - padT - padB);

  for (let i = 0; i <= 4; i++) {
    const y = padT + plotH * i / 4;
    ctx.strokeStyle = "rgba(90, 82, 76, .55)";
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(padL, y);
    ctx.lineTo(padL + plotW, y);
    ctx.stroke();
    ctx.fillStyle = "#928374";
    ctx.textAlign = "right";
    ctx.fillText(fmtRate(Math.max(0, scaleMax * (1 - i / 4))), padL - 8, y);
  }

  if (!netHistory.length) {
    ctx.fillStyle = "#928374";
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    ctx.font = '13px system-ui, -apple-system, "Segoe UI", Roboto, sans-serif';
    ctx.fillText("нет данных — ждём metrics от агента", padL + plotW / 2, padT + plotH / 2);
    return;
  }

  const xAt = (i) => padL + plotW - ((netHistory.length - 1 - i) * plotW / 119);
  const yAt = (v) => padT + plotH - clampNum(v / scaleMax, 0, 1) * plotH;
  const rxCol = normHex(metricsCfg.net.rx_color, "#89b482");
  const txCol = normHex(metricsCfg.net.tx_color, "#7daea3");

  const fillArea = (idx, col) => {
    if (netHistory.length < 2) return;
    ctx.beginPath();
    netHistory.forEach((s, i) => {
      const x = xAt(i);
      const y = yAt(s[idx]);
      if (i === 0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    });
    ctx.lineTo(xAt(netHistory.length - 1), padT + plotH);
    ctx.lineTo(xAt(0), padT + plotH);
    ctx.closePath();
    const grad = ctx.createLinearGradient(0, padT, 0, padT + plotH);
    grad.addColorStop(0, hexToRgba(col, 0.20));
    grad.addColorStop(1, hexToRgba(col, 0));
    ctx.fillStyle = grad;
    ctx.fill();
  };

  const strokeLine = (idx, col) => {
    ctx.beginPath();
    netHistory.forEach((s, i) => {
      const x = xAt(i);
      const y = yAt(s[idx]);
      if (i === 0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    });
    ctx.strokeStyle = col;
    ctx.lineWidth = 2.2;
    ctx.lineJoin = "round";
    ctx.lineCap = "round";
    ctx.stroke();
    if (netHistory.length === 1) {
      const s = netHistory[0];
      ctx.beginPath();
      ctx.arc(xAt(0), yAt(s[idx]), 3, 0, Math.PI * 2);
      ctx.fillStyle = col;
      ctx.fill();
    }
  };

  fillArea(0, rxCol);
  fillArea(1, txCol);
  strokeLine(0, rxCol);
  strokeLine(1, txCol);
}

function applyNetHistory(m) {
  if (!m || typeof m !== "object") return;
  if (m.iface) netHistoryIface = String(m.iface);
  if (isNum(m.interval_ms)) netHistoryIntervalMs = Math.round(m.interval_ms);
  else if (isNum(metricsCfg.interval_ms)) netHistoryIntervalMs = metricsCfg.interval_ms;
  const samples = Array.isArray(m.samples) ? m.samples : [];
  netHistory = samples.slice(-120).map((pair) => {
    const rx = Array.isArray(pair) && isNum(pair[0]) ? Math.max(0, pair[0]) : 0;
    const tx = Array.isArray(pair) && isNum(pair[1]) ? Math.max(0, pair[1]) : 0;
    return [rx, tx];
  });
  renderNetwork();
}

function bindNetwork() {
  $("net-clear").addEventListener("click", () => {
    netHistory = [];
    renderNetwork();
    showToast("История сети в webui очищена");
  });

  window.addEventListener("resize", () => {
    cancelAnimationFrame(netResizeRaf);
    netResizeRaf = requestAnimationFrame(drawNetGraph);
  });
}

/* ---------------------------------------------------------------- плата */

const RESET_REASON_LABELS = {
  power_on: "включение питания",
  external: "внешний сброс",
  software: "программный сброс",
  panic: "паника",
  int_wdt: "watchdog (interrupt)",
  task_wdt: "watchdog (task)",
  watchdog: "watchdog",
  deepsleep: "deep sleep",
  brownout: "просадка питания",
  sdio: "SDIO",
  unknown: "неизвестно",
};

const COMPONENT_KEYS = ["encoder", "display", "light_back", "light_top"];
const COMPONENT_INPUTS = {
  encoder: "comp-encoder",
  display: "comp-display",
  light_back: "comp-light-back",
  light_top: "comp-light-top",
};

function applyBoard(b) {
  if (!b || typeof b !== "object") return;
  setOut("board-temp", isNum(b.temp_c) ? `${b.temp_c.toFixed(1)} °C` : "--");
  setOut("board-uptime", isNum(b.uptime_s) ? fmtUptime(b.uptime_s) : "--");
  setOut("board-heap-free", isNum(b.heap_free) ? fmtBytes(b.heap_free) : "--");
  setOut("board-heap-min", isNum(b.heap_min) ? fmtBytes(b.heap_min) : "--");
  setOut("board-rssi", isNum(b.rssi) ? `${Math.round(b.rssi)} dBm` : "--");
  setOut("board-ip", b.ip ? String(b.ip) : "--");
  setOut("board-fw", b.fw ? String(b.fw) : "--");
  setOut("board-fw-badge", b.fw ? `fw ${b.fw}` : "--");
  const code = b.reset_reason ? String(b.reset_reason) : "";
  const label = RESET_REASON_LABELS[code];
  setOut("board-reset", code ? (label && label !== code ? `${code} · ${label}` : code) : "--");
}

function renderComponents() {
  for (const key of COMPONENT_KEYS) {
    const el = $(COMPONENT_INPUTS[key]);
    if (!el) continue;
    if (document.activeElement !== el) el.checked = !!components[key];
    const row = el.closest(".comp-row");
    if (row) row.classList.toggle("off", !components[key]);
  }
}

function applyComponents(c) {
  if (!c || typeof c !== "object") {
    renderComponents();
    return;
  }
  for (const key of COMPONENT_KEYS) {
    if (typeof c[key] === "boolean") components[key] = c[key];
  }
  renderComponents();
}

function bindBoard() {
  renderComponents();

  for (const key of COMPONENT_KEYS) {
    const el = $(COMPONENT_INPUTS[key]);
    if (!el) continue;
    el.addEventListener("change", (e) => {
      const on = e.target.checked;
      if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
        showError("Нет связи с платой. Открой «Подключение».");
        e.target.checked = !on;
        components[key] = !on;
        renderComponents();
        return;
      }
      components[key] = on;
      renderComponents();
      sendConfig(`comp.${key}`, on, 0);
    });
  }

  $("comp-reset").addEventListener("click", () => {
    if (!connected || !ws || ws.readyState !== WebSocket.OPEN) {
      showError("Нет связи с платой. Открой «Подключение».");
      return;
    }
    for (const key of COMPONENT_KEYS) {
      components[key] = true;
      sendConfig(`comp.${key}`, true, 0);
    }
    renderComponents();
    showToast("Флаги компонентов сброшены");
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
  if (cfg.screen) seApplyStateConfig(cfg.screen);
  if (cfg.metrics) applyMetricsConfig(cfg.metrics);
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
  applyBoard(m.board);
  applyComponents(m.components);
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
    if (screenCfg) seUpdateUi();
  };

  ws.onmessage = (ev) => {
    let m;
    try { m = JSON.parse(ev.data); } catch { return; }
    if (m.t === "state") applyState(m);
    else if (m.t === "sources") applySources(m);
    else if (m.t === "metrics") applyMetricsMessage(m);
    else if (m.t === "net.history") applyNetHistory(m);
    else if (m.t === "ambi.preview") renderAmbiPreview(m.zones);
    else if (m.t === "hello") {
      setFw(m.fw);
      setStatus("online", `плата ${m.fw || ""}`.trim());
      if (ws && ws.readyState === WebSocket.OPEN) {
        ws.send(JSON.stringify({ t: "net.history.get" }));
      }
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
    if (screenCfg) seUpdateUi();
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
  if (name === "network") {
    renderNetwork();
    requestAnimationFrame(drawNetGraph);
  } else if (name === "metrics") {
    renderMetricsPreview();
  }
  try { history.replaceState(null, "", `#${name}`); } catch { /* file:// */ }
}

/* ---------------------------------------------------------------- старт */

function init() {
  const saved = loadUrl();
  $("url").value = saved || defaultUrl();

  STRIPS.forEach(bindStrip);
  bindAmbilight();
  bindEncoder();
  bindScreenEditor();
  bindMetrics();
  bindNetwork();
  bindBoard();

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
