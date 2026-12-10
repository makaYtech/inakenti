// inakenti, прошивка 0.5: показывает на экране данные от ПК-агента.
// Добавлен статичный тест LED-ленты WS2812B на пине 21 (~1 А белого).
// Протокол: docs/protocol.md (версия 1).
#include <Adafruit_GFX.h>
#include <Adafruit_NeoPixel.h>
#include <Adafruit_ST7789.h>
#include <Arduino.h>
#include <ESPmDNS.h>
#include <SPI.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <WebSocketsServer.h>
#include <WiFi.h>
#include <ESP32Encoder.h>
#include "esp_wifi.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Создай firmware/include/secrets.h по образцу secrets.example.h (имя и пароль Wi-Fi)"
#endif

#include "proto.h"
#include "util.h"

using namespace inak;

#define FW_VERSION "0.5.0"
#define PROTO_VERSION 1
#define PC_TIMEOUT_MS 5000

// ---------------------------------------------------------------- железо
#ifndef TFT_SCK
#define TFT_SCK 1
#endif
#ifndef TFT_MOSI
#define TFT_MOSI 2
#endif
#ifndef TFT_RST
#define TFT_RST 42
#endif
#ifndef TFT_DC
#define TFT_DC 41
#endif
#ifndef TFT_CS
#define TFT_CS 40
#endif
#ifndef TFT_BLK
#define TFT_BLK 39
#endif
#ifndef TFT_INVERT
#define TFT_INVERT 0
#endif

// Энкодер KY-040. Питание модуля берётся прямо с пинов GPIO (потребление меньше 1 мА):
// ENC_VCC держим HIGH, ENC_GND держим LOW. Пять пинов подряд в порядке выводов модуля.
#ifndef ENC_CLK
#define ENC_CLK 9
#endif
#ifndef ENC_DT
#define ENC_DT 10
#endif
#ifndef ENC_SW
#define ENC_SW 11
#endif
#ifndef ENC_VCC
#define ENC_VCC 12
#endif
#ifndef ENC_GND
#define ENC_GND 13
#endif
#ifndef ENC_STEPS      // отсчётов на один щелчок; у KY-040 обычно 4 (если на щелчок меняется на 2, поставь 2)
#define ENC_STEPS 4
#endif
#ifndef ENC_INVERT     // 1: поменять направление вращения
#define ENC_INVERT 1
#endif
#define ENC_VOL_STEP 2     // процентов громкости на щелчок
#define ENC_LONG_MS 2000    // долгое нажатие (лайк)
#define ENC_DEBOUNCE_MS 25

// LED-лента WS2812B на пине 21.
// NUM_LEDS должен точно совпадать с числом светодиодов в ленте!
#define LED_PIN 21
#ifndef NUM_LEDS
#define NUM_LEDS 44
#endif
#define LED_MA_PER_LED 60    // WS2812B при полном белом: ~60 мА на светодиод

Adafruit_ST7789 tft(&SPI, TFT_CS, TFT_DC, TFT_RST);
constexpr int SCR_W = 320, SCR_H = 240;
constexpr int SCRATCH_H = 28;     // выше самого высокого блока (заголовок, 26)
GFXcanvas16 scratch(SCR_W, SCRATCH_H);  // один буфер на любой текстовый блок, 17 КБ
U8G2_FOR_ADAFRUIT_GFX u8g2;
WebSocketsServer ws(80);
ESP32Encoder enc;
Adafruit_NeoPixel strip(NUM_LEDS, LED_PIN, NEO_GRB + NEO_KHZ800);

// ---------------------------------------------------------------- состояние
enum class Role : uint8_t { None, Agent, Web };
Role roles[WEBSOCKETS_SERVER_CLIENT_MAX];

Track track;
Volume volume;
Metrics metrics;
bool pcOnline = false, pcIdle = false, everOnline = false;
uint32_t lastAgentMs = 0;
bool servicesUp = false;

// ---------------------------------------------------------------- рисование
static void pushScratch(int x, int y, int w, int h) {
  if (h > SCRATCH_H) h = SCRATCH_H;
  if (w > SCR_W) w = SCR_W;
  tft.startWrite();
  tft.setAddrWindow(x, y, w, h);
  uint16_t* b = scratch.getBuffer();
  for (int r = 0; r < h; r++) tft.writePixels(b + r * SCR_W, w);  // шаг строки буфера = ширина буфера
  tft.endWrite();
}

static int textWidth(const char* s, const uint8_t* font) {
  u8g2.begin(scratch);
  u8g2.setFont(font);
  return u8g2.getUTF8Width(s);
}

// Текстовый блок x,y,w,h. align: 0 слева, 1 справа, 2 по центру. dx: сдвиг (для бегущей строки),
// dx2: второй экземпляр текста (замыкание бегущей строки), NO2 = не рисовать.
constexpr int NO2 = -32768;
static void drawText(int x, int y, int w, int h, const char* s, const uint8_t* font, uint16_t fg, uint16_t bg,
                     int align = 0, int dx = 0, int dx2 = NO2) {
  if (h > SCRATCH_H) h = SCRATCH_H;
  scratch.fillRect(0, 0, w, h, bg);
  u8g2.begin(scratch);
  u8g2.setFontMode(1);
  u8g2.setFontDirection(0);
  u8g2.setForegroundColor(fg);
  u8g2.setFont(font);
  int asc = u8g2.getFontAscent(), desc = u8g2.getFontDescent();
  int base = (h - (asc - desc)) / 2 + asc;
  int tw = u8g2.getUTF8Width(s);
  int px = align == 1 ? w - tw : align == 2 ? (w - tw) / 2 : 0;
  u8g2.drawUTF8(px + dx, base, s);
  if (dx2 != NO2) u8g2.drawUTF8(px + dx2, base, s);
  pushScratch(x, y, w, h);
}

static void drawBar(int x, int y, int w, int h, int fillPx, uint16_t color) {
  if (h > SCRATCH_H) h = SCRATCH_H;
  if (w > SCR_W) w = SCR_W;
  scratch.fillRect(0, 0, w, h, C_BAR_BG);
  if (fillPx > 0) scratch.fillRect(0, 0, fillPx > w ? w : fillPx, h, color);
  pushScratch(x, y, w, h);
}

static void drawHeart(int x, int y, bool on) {
  tft.fillRect(x, y, 16, 15, C_BG);
  if (!on) return;
  tft.fillCircle(x + 4, y + 4, 4, C_RED);
  tft.fillCircle(x + 11, y + 4, 4, C_RED);
  tft.fillTriangle(x, y + 6, x + 15, y + 6, x + 7, y + 14, C_RED);
}

// Бегущая строка: короткий текст стоит, длинный едет с паузой в начале
struct Marquee {
  char text[128] = "";
  int off = 0;
  uint32_t nextStep = 0;
  bool dirty = true;
  void set(const char* s, uint32_t now) {
    if (!strcmp(text, s)) return;
    copyStr(text, sizeof text, s);
    off = 0;
    nextStep = now + 1500;
    dirty = true;
  }
  void tick(int x, int y, int w, int h, const uint8_t* font, uint16_t fg, uint32_t now) {
    int tw = textWidth(text, font);
    if (tw <= w) {
      if (dirty) drawText(x, y, w, h, text, font, fg, C_BG);
      dirty = false;
      return;
    }
    const int GAP = 40;
    if (dirty || now >= nextStep) {
      drawText(x, y, w, h, text, font, fg, C_BG, 0, -off, -off + tw + GAP);
      if (dirty) dirty = false;
      else {
        off += 2;
        if (off >= tw + GAP) {
          off = 0;
          nextStep = now + 1500;
        } else nextStep = now + 30;
      }
    }
  }
};
Marquee mqTitle, mqArtist;

// Кеш уже нарисованного, чтобы не перерисовывать то, что не менялось
static bool changed(char* cache, size_t cap, const char* now) {
  if (!strcmp(cache, now)) return false;
  copyStr(cache, cap, now);
  return true;
}

// ---------------------------------------------------------------- раскладка 320x240
constexpr int X0 = 10;
constexpr int Y_STATUS = 0, Y_TITLE = 26, Y_ARTIST = 54, Y_PROG = 82, Y_VOL = 102, Y_SEP = 124, Y_MET = 132, ROW_H = 17;

static void drawStatic() {
  tft.fillScreen(C_BG);
  tft.drawFastHLine(0, Y_SEP, SCR_W, C_BAR_BG);
  tft.drawFastHLine(0, 21, SCR_W, C_BAR_BG);
  const char* labels[] = {"CPU", "GPU", "RAM", "SWAP", "DISK", "PSI"};
  for (int i = 0; i < 6; i++)
    drawText(X0, Y_MET + i * ROW_H, 40, ROW_H, labels[i], u8g2_font_6x13B_t_cyrillic, C_DIM, C_BG);
  drawText(X0, Y_VOL, 34, 16, "VOL", u8g2_font_6x13B_t_cyrillic, C_DIM, C_BG);
}

static void drawStatus(uint32_t now) {
  static char cName[16], cIp[24], cPc[40];
  static uint16_t cPcColor = 0;
  if (changed(cName, sizeof cName, "inakenti")) drawText(X0, Y_STATUS, 90, 20, "inakenti", u8g2_font_7x13_t_cyrillic, C_FG, C_BG);

  char ip[24] = "";
  if (WiFi.status() == WL_CONNECTED) snprintf(ip, sizeof ip, "%s", WiFi.localIP().toString().c_str());
  if (changed(cIp, sizeof cIp, ip)) drawText(104, Y_STATUS, 100, 20, ip, u8g2_font_6x13_t_cyrillic, C_DIM, C_BG, 2);

  char pc[40];
  uint16_t col;
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(pc, sizeof pc, "Wi-Fi: ожидание");
    col = C_YELLOW;
  } else if (pcOnline) {
    snprintf(pc, sizeof pc, "%s", pcIdle ? "ПК: простой" : "ПК: онлайн");
    col = pcIdle ? C_YELLOW : C_GREEN;
  } else if (everOnline) {
    snprintf(pc, sizeof pc, "ПК: оффлайн %uс", (unsigned)((now - lastAgentMs) / 1000));
    col = C_RED;
  } else {
    snprintf(pc, sizeof pc, "ПК: нет связи");
    col = C_RED;
  }
  if (changed(cPc, sizeof cPc, pc) || col != cPcColor) {
    cPcColor = col;
    drawText(210, Y_STATUS, 104, 20, pc, u8g2_font_6x13_t_cyrillic, col, C_BG, 1);
  }
}

static void drawPlayer(uint32_t now) {
  // заголовок и исполнитель
  if (track.valid && (track.title[0] || track.artist[0])) {
    mqTitle.set(track.title[0] ? track.title : "Без названия", now);
    mqArtist.set(track.artist, now);
  } else if (track.valid) {
    mqTitle.set("Ничего не играет", now);
    mqArtist.set("", now);
  } else {
    mqTitle.set("Ожидание данных от ПК", now);
    mqArtist.set("", now);
  }
  bool dim = !track.valid || !pcOnline;
  static bool lastDim = false;
  if (dim != lastDim) {
    lastDim = dim;
    mqTitle.dirty = mqArtist.dirty = true;
  }
  mqTitle.tick(X0, Y_TITLE, 300, 26, u8g2_font_10x20_t_cyrillic, dim ? C_DIM : C_FG, now);
  mqArtist.tick(X0, Y_ARTIST, 300, 20, u8g2_font_9x15_t_cyrillic, dim ? C_DIM : C_CYAN, now);

  // позиция в треке: между сообщениями агента досчитываем сами
  uint32_t pos = track.pos_ms;
  if (track.status == Status::Playing) pos += now - track.rx_ms;
  if (track.len_ms && pos > track.len_ms) pos = track.len_ms;

  static int cIcon = -1;
  int icon = !track.valid ? 0 : (int)track.status + 1;
  if (icon != cIcon) {
    cIcon = icon;
    tft.fillRect(X0, Y_PROG, 16, 16, C_BG);
    if (icon == 2) tft.fillTriangle(X0 + 2, Y_PROG + 1, X0 + 2, Y_PROG + 14, X0 + 14, Y_PROG + 7, C_GREEN);
    else if (icon == 3) { tft.fillRect(X0 + 2, Y_PROG + 1, 4, 14, C_YELLOW); tft.fillRect(X0 + 9, Y_PROG + 1, 4, 14, C_YELLOW); }
    else if (icon == 1) tft.fillRect(X0 + 2, Y_PROG + 2, 12, 12, C_DIM);
  }
  static int cBar = -1;
  float frac = (track.valid && track.len_ms) ? 100.0f * pos / track.len_ms : 0;
  int px = barPx(frac, 190);
  if (px != cBar) {
    cBar = px;
    drawBar(32, Y_PROG + 4, 190, 8, px, C_CYAN);
  }
  static char cTime[32];
  char a[12], b[12], tm[32];
  fmtTime(a, sizeof a, pos);
  fmtTime(b, sizeof b, track.len_ms);
  if (track.valid) snprintf(tm, sizeof tm, "%s / %s", a, b);
  else tm[0] = 0;
  if (changed(cTime, sizeof cTime, tm)) drawText(228, Y_PROG, 90, 16, tm, u8g2_font_6x13_t_cyrillic, C_FG, C_BG, 1);

  // громкость
  static int cVol = -2;
  static bool cMute = false;
  if (volume.pct != cVol || volume.muted != cMute) {
    cVol = volume.pct;
    cMute = volume.muted;
    uint16_t col = volume.muted ? C_RED : C_CYAN;
    drawBar(44, Y_VOL + 4, 178, 8, volume.valid ? barPx((float)volume.pct, 178) : 0, col);
    char vt[12];
    if (!volume.valid) snprintf(vt, sizeof vt, "--");
    else if (volume.muted) snprintf(vt, sizeof vt, "MUTE");
    else snprintf(vt, sizeof vt, "%d%%", volume.pct);
    drawText(228, Y_VOL, 60, 16, vt, u8g2_font_6x13B_t_cyrillic, col, C_BG, 1);
  }
  // лайк
  static int cLike = -2;
  if (track.liked != cLike) {
    cLike = track.liked;
    drawHeart(296, Y_VOL, track.liked == 1);
  }
}

static void metricRow(int i, float pct, const char* text, uint16_t col) {
  static int cPx[6];
  static uint16_t cCol[6];
  static char cTxt[6][40];
  int y = Y_MET + i * ROW_H;
  int px = barPx(pct, 150);
  if (px != cPx[i] || col != cCol[i]) {
    cPx[i] = px;
    drawBar(50, y + 4, 150, 9, px, col);
  }
  if (changed(cTxt[i], sizeof cTxt[i], text) || col != cCol[i]) {
    drawText(206, y, 108, ROW_H, text, u8g2_font_6x13_t_cyrillic, pcOnline ? C_FG : C_DIM, C_BG);
  }
  cCol[i] = col;
}

static void drawMetrics() {
  const Metrics& m = metrics;
  char t[40], a[12];
  auto col = [&](float p) { return pcOnline ? pctColor(p) : C_DIM; };

  // CPU
  if (isnan(m.cpu_pct)) snprintf(t, sizeof t, "--");
  else if (isnan(m.cpu_temp)) snprintf(t, sizeof t, "%.0f%%", m.cpu_pct);
  else snprintf(t, sizeof t, "%.0f%%  %.0fC", m.cpu_pct, m.cpu_temp);
  metricRow(0, m.cpu_pct, t, col(m.cpu_pct));
  // GPU
  if (isnan(m.gpu_pct)) snprintf(t, sizeof t, "--");
  else {
    int n = snprintf(t, sizeof t, "%.0f%%", m.gpu_pct);
    if (!isnan(m.gpu_temp)) n += snprintf(t + n, sizeof t - n, "  %.0fC", m.gpu_temp);
    if (!isnan(m.gpu_w)) snprintf(t + n, sizeof t - n, " %.0fW", m.gpu_w);
  }
  metricRow(1, m.gpu_pct, t, col(m.gpu_pct));
  // RAM
  fmtMB(a, sizeof a, m.ram_used_mb);
  if (isnan(m.ram_pct)) snprintf(t, sizeof t, "--");
  else snprintf(t, sizeof t, "%.0f%%  %s", m.ram_pct, a);
  metricRow(2, m.ram_pct, t, col(m.ram_pct));
  // SWAP: «!» если идёт активный обмен с диском
  fmtMB(a, sizeof a, m.swap_used_mb);
  bool swapping = (!isnan(m.swap_in) && m.swap_in > 1) || (!isnan(m.swap_out) && m.swap_out > 1);
  if (isnan(m.swap_pct)) snprintf(t, sizeof t, "--");
  else snprintf(t, sizeof t, "%.0f%%  %s%s", m.swap_pct, a, swapping ? " !" : "");
  metricRow(3, m.swap_pct, t, swapping && pcOnline ? C_RED : col(m.swap_pct));
  // DISK
  if (isnan(m.disk_pct)) snprintf(t, sizeof t, "--");
  else snprintf(t, sizeof t, "%.0f%%", m.disk_pct);
  metricRow(4, m.disk_pct, t, col(m.disk_pct));
  // PSI (давление: чем выше, тем ближе зависание). Полоса: 20% и больше это «полная»
  float pm = isnan(m.psi_mem) ? 0 : m.psi_mem, pi = isnan(m.psi_io) ? 0 : m.psi_io;
  float worst = pm > pi ? pm : pi;
  if (isnan(m.psi_mem) && isnan(m.psi_io) && isnan(m.psi_cpu)) snprintf(t, sizeof t, "--");
  else snprintf(t, sizeof t, "m%.1f i%.1f c%.1f", pm, pi, isnan(m.psi_cpu) ? 0 : m.psi_cpu);
  float psiPct = worst * 5;
  metricRow(5, psiPct, t, !pcOnline ? C_DIM : worst >= 15 ? C_RED : worst >= 5 ? C_YELLOW : C_GREEN);
}

// ---------------------------------------------------------------- протокол
static void sendError(uint8_t num, const char* forT, const char* msg) {
  char buf[160];
  snprintf(buf, sizeof buf, "{\"t\":\"error\",\"for\":\"%s\",\"msg\":\"%s\"}", forT, msg);
  ws.sendTXT(num, buf);
}

static void sendState(uint8_t num) {
  char buf[200];
  snprintf(buf, sizeof buf,
           "{\"t\":\"state\",\"pc\":{\"online\":%s,\"idle\":%s},\"sleeping\":false,\"lcd_on\":true,\"fw\":\"%s\"}",
           pcOnline ? "true" : "false", pcIdle ? "true" : "false", FW_VERSION);
  ws.sendTXT(num, buf);
}

static void relayToWeb(const char* payload, size_t length) {
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Web) ws.sendTXT(i, payload, length);
}

static void handleText(uint8_t num, const char* payload, size_t length, uint32_t now) {
  JsonDocument doc;
  if (deserializeJson(doc, payload, length)) {
    sendError(num, "", "ожидался JSON-объект");
    return;
  }
  const char* t = doc["t"] | "";
  Msg type = msgType(t);

  if (roles[num] == Role::None) {  // первое сообщение обязано быть hello
    Serial.printf("msg t=%-10s dt=%u\n", t, (unsigned)(now - lastAgentMs));
    lastAgentMs = now;
    const char* role = doc["role"] | "";
    if (type != Msg::Hello || (doc["proto"] | 0) != PROTO_VERSION || (strcmp(role, "agent") && strcmp(role, "web"))) {
      sendError(num, "hello", "нужен hello с proto=1 и role agent или web");
      ws.disconnect(num);
      return;
    }
    roles[num] = !strcmp(role, "agent") ? Role::Agent : Role::Web;
    char hello[96];
    snprintf(hello, sizeof hello, "{\"t\":\"hello\",\"role\":\"device\",\"proto\":%d,\"fw\":\"%s\"}", PROTO_VERSION, FW_VERSION);
    ws.sendTXT(num, hello);
    sendState(num);
    Serial.printf("клиент %u: %s (%s)\n", num, role, ws.remoteIP(num).toString().c_str());
    if (roles[num] == Role::Agent) { lastAgentMs = now; pcOnline = true; everOnline = true; }
    return;
  }

  if (roles[num] == Role::Agent) {  // любое сообщение агента это признак жизни ПК
    lastAgentMs = now;
    if (!pcOnline) Serial.println("ПК онлайн");
    pcOnline = true;
    everOnline = true;
  }
  switch (type) {
    case Msg::Track:
      if (roles[num] == Role::Agent) {
        applyTrack(doc, track, now);
        Serial.printf("трек: %s - %s\n", track.artist, track.title);
        relayToWeb(payload, length);
      }
      break;
    case Msg::Volume:
      if (roles[num] == Role::Agent) { applyVolume(doc, volume); relayToWeb(payload, length); }
      break;
    case Msg::Metrics:
      if (roles[num] == Role::Agent) { applyMetrics(doc, metrics); relayToWeb(payload, length); }
      break;
    case Msg::Idle:
      if (roles[num] == Role::Agent) pcIdle = doc["idle"] | false;
      break;
    case Msg::Bye:
      if (roles[num] == Role::Agent) { pcOnline = false; pcIdle = false; Serial.println("агент попрощался: ПК оффлайн"); }
      break;
    case Msg::StateGet:
      sendState(num);
      break;
    case Msg::Unsupported:
      sendError(num, t, "не реализовано в прошивке 0.4");
      break;
    default:
      sendError(num, t, "неизвестный тип сообщения");
  }
}

static void onWsEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (num >= WEBSOCKETS_SERVER_CLIENT_MAX) return;
  switch (type) {
    case WStype_CONNECTED:
      roles[num] = Role::None;
      break;
    case WStype_DISCONNECTED:
      if (roles[num] != Role::None) Serial.printf("клиент %u отключился\n", num);
      roles[num] = Role::None;  // ПК считается оффлайн по таймауту, как в протоколе
      break;
    case WStype_TEXT:
      handleText(num, (const char*)payload, length, millis());
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------- энкодер
// Вращение: громкость. Нажатие: play/pause. Нажать и вращать: следующий/предыдущий трек.
// Долгое нажатие (без вращения): лайк.
static void sendInput(const char* action, int delta = 0) {
  char buf[96];
  if (delta) snprintf(buf, sizeof buf, "{\"t\":\"input\",\"action\":\"%s\",\"delta\":%d}", action, delta);
  else snprintf(buf, sizeof buf, "{\"t\":\"input\",\"action\":\"%s\"}", action);
  bool sent = false;
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Agent) { ws.sendTXT(i, buf); sent = true; }
  Serial.printf("энкодер: %s %d%s\n", action, delta, sent ? "" : " (агент не подключён)");
}

static void setupEncoder() {
  pinMode(ENC_VCC, OUTPUT);
  digitalWrite(ENC_VCC, HIGH);
  pinMode(ENC_GND, OUTPUT);
  digitalWrite(ENC_GND, LOW);
  pinMode(ENC_SW, INPUT_PULLUP);
  delay(20);  // дать модулю запитаться
  ESP32Encoder::useInternalWeakPullResistors = puType::up;
  enc.attachFullQuad(ENC_CLK, ENC_DT);
  enc.setFilter(1023);
  enc.setCount(0);
}

static void pollEncoder(uint32_t now) {
  static int64_t lastCount = 0;
  static bool pressed = false, raw = false, rotated = false, longDone = false;
  static uint32_t rawSince = 0, pressedAt = 0;

  // кнопка с антидребезгом (SW замыкается на землю: LOW = нажата)
  bool r = digitalRead(ENC_SW) == LOW;
  if (r != raw) { raw = r; rawSince = now; }
  if (raw != pressed && now - rawSince >= ENC_DEBOUNCE_MS) {
    pressed = raw;
    if (pressed) { pressedAt = now; rotated = false; longDone = false; }
    else if (!rotated && !longDone) sendInput("play_pause");
  }

  // вращение: считаем целые щелчки, дребезг между отсчётами сам сокращается
  int64_t c = enc.getCount();
  int d = (int)((c - lastCount) / ENC_STEPS);
  if (d != 0) {
    lastCount += (int64_t)d * ENC_STEPS;
    if (ENC_INVERT) d = -d;
    if (pressed) {
      rotated = true;
      for (int i = 0; i < abs(d) && i < 5; i++) sendInput(d > 0 ? "next" : "prev");
    } else {
      sendInput("vol_delta", d * ENC_VOL_STEP);
    }
  }

  // долгое нажатие без вращения: лайк, один раз за нажатие
  if (pressed && !rotated && !longDone && now - pressedAt >= ENC_LONG_MS) {
    longDone = true;
    sendInput("like");
  }
}

// ---------------------------------------------------------------- LED-лента
// Статичный белый свет с расчётным током ~LED_TARGET_MA.
static void setupLedStrip() {
  strip.begin();
  strip.setBrightness(255);   // МАКС. Полный белый на 48 диодах ≈ 2.9 А
  for (int i = 0; i < NUM_LEDS; i++) strip.setPixelColor(i, strip.Color(255, 255, 255));
  strip.show();
  Serial.printf("LED: %d шт, ЯРКОСТЬ МАКС (255/255), ожидаемый ток ~%.1f А (БП >= 4 А)\n",
                NUM_LEDS, NUM_LEDS * LED_MA_PER_LED / 1000.0f);
}

// ---------------------------------------------------------------- setup / loop
static void startServices() {
  if (servicesUp) return;
  servicesUp = true;
  if (MDNS.begin("inakenti")) MDNS.addService("ws", "tcp", 80);
  ws.begin();
  ws.onEvent(onWsEvent);
  ws.enableHeartbeat(15000, 5000, 2);
  Serial.printf("готово: ws://%s/ws  (и ws://inakenti.local/ws, если в системе работает mDNS)\n",
                WiFi.localIP().toString().c_str());
                WiFi.setTxPower(WIFI_POWER_8_5dBm);
}

void setup() {
  setCpuFrequencyMhz(80);
  Serial.begin(115200);
  delay(1000);
  Serial.println("=== inakenti " FW_VERSION " ===");
  Serial.printf("FW=%s PC_TIMEOUT_MS=%u\n", FW_VERSION, (unsigned)PC_TIMEOUT_MS);

  pinMode(TFT_BLK, OUTPUT);
  digitalWrite(TFT_BLK, HIGH);
  SPI.begin(TFT_SCK, -1, TFT_MOSI, -1);
  tft.init(240, 320, SPI_MODE0);
  tft.setSPISpeed(40000000);
  tft.invertDisplay(TFT_INVERT);
  tft.setRotation(1);
  drawStatic();
  setupEncoder();

  WiFi.persistent(false);
  WiFi.setHostname("inakenti");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("Wi-Fi: подключаюсь к %s\n", WIFI_SSID);
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    startServices();
    ws.loop();                       // ← lastAgentMs может обновиться здесь
  }
  uint32_t now = millis();           // ← ФИКС 1: захват now ПОСЛЕ ws.loop()
  if (pcOnline && (int32_t)(now - lastAgentMs) > PC_TIMEOUT_MS) {  // ← ФИКС 2: signed-сравнение
    pcOnline = false;
    Serial.printf("ПК ОФФЛАЙН (нет сообщений), dt=%ld\n", (long)(int32_t)(now - lastAgentMs));
  }

  pollEncoder(now);

  static uint32_t lastUi = 0;
  if (now - lastUi >= 30) {
    lastUi = now;
    static uint32_t lastSlow = 0;
    drawPlayer(now);
    if (now - lastSlow >= 250) {  // статус и метрики меняются медленно
      lastSlow = now;
      drawStatus(now);
      drawMetrics();
    }
  }
}