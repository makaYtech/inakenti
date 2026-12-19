// inakenti, плата-лент (вторая ESP32-S3).
//
// Держит обе ленты, рендерит режимы локально, принимает зоны ambilight от
// ПК-агента (UDP 4210), команды от кеши (UDP 4211) и шлёт телеметрию (4212).
// Экрана, энкодера и WebSocket-сервера здесь нет.
//
// Форматы кадров: docs/tz/protocol.md, раздел 8.
#include <Adafruit_NeoPixel.h>
#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <math.h>
#include <string.h>
#include "esp_wifi.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Создай firmware/include/secrets.h по образцу secrets.example.h"
#endif

#define FW_VERSION "0.1.0-leds"

// ---------------------------------------------------------------- пины и ленты
#ifndef LED_BACK_PIN
#define LED_BACK_PIN 47
#endif
#ifndef LED_BACK_COUNT
#define LED_BACK_COUNT 49
#endif
#ifndef LED_TOP_PIN
#define LED_TOP_PIN 21
#endif
#ifndef LED_TOP_COUNT
#define LED_TOP_COUNT 43
#endif

// ---------------------------------------------------------------- питание и сеть
#define PSU_VOLTS 5.0f
#define PSU_WATTS 25.0f
#define PSU_LOAD_LIMIT 0.80f
#define POWER_BUDGET_MA ((int)(PSU_WATTS / PSU_VOLTS * 1000.0f * PSU_LOAD_LIMIT))
#define LED_MA_PER_CHANNEL 20
#define LED_IDLE_MA 1
#define LIGHT_FRAME_MS 33
#define AMBI_STALE_MS 1500   // запас на редкие медленные кадры grim

#ifndef CPU_MHZ
#define CPU_MHZ 160
#endif
#ifndef WIFI_TX_POWER
// Плата-лент стоит рядом с лентой, поэтому лишняя мощность Wi-Fi ей не нужна.
// 8.5 dBm заметно снижает пики тока и RF-помехи — проверяем, не они ли
// причина точечного мерцания WS2812B. При проблемах со связью поднять до 11/15.
#define WIFI_TX_POWER WIFI_POWER_8_5dBm
#endif

#define IK_PORT 4210
#define LC_PORT 4211
#define LT_PORT 4212
#define PROTO_VERSION 1

Adafruit_NeoPixel stripBack(LED_BACK_COUNT, LED_BACK_PIN, NEO_GRB + NEO_KHZ800);
Adafruit_NeoPixel stripTop(LED_TOP_COUNT, LED_TOP_PIN, NEO_GRB + NEO_KHZ800);
WiFiUDP ikUdp, lcUdp, ltUdp;

// ---------------------------------------------------------------- состояние света
enum class LightMode : uint8_t {
  Off = 0, Color = 1, Rainbow = 2, Chase = 3, Breathe = 4, Desk = 5, Ambilight = 6
};

struct Rgb { uint8_t r, g, b; };

struct LightCfg {
  LightMode mode = LightMode::Off;
  uint8_t r = 255, g = 255, b = 255;
  uint8_t brightness = 100;
  uint8_t speed = 50;
};

struct Lights {
  LightCfg back;
  LightCfg top;
};

enum class Scene : uint8_t { Normal = 0, Desk = 1, AllOff = 2 };

struct AmbiCfg {
  uint8_t fps = 30;
  uint16_t smoothingMs = 120;
  uint8_t gammaX10 = 22;
  uint8_t brightness = 80;
  bool blackOff = true;
  uint8_t zones = LED_BACK_COUNT;
  bool reverse = true;
  uint16_t maxWidth = 480;
  bool colorInvert = false;
};

Lights lights;
Lights stored;              // что лежит в NVS; применим после первой команды
Scene scene = Scene::Normal;
int transitionMs = 300;

Rgb backShown[LED_BACK_COUNT];
Rgb topShown[LED_TOP_COUNT];
bool backShownValid = false, topShownValid = false;
bool backFade = false, topFade = false;
LightMode lastBackMode = LightMode::Off, lastTopMode = LightMode::Off;
uint32_t fadeLastMs = 0;

bool lightsDirty = true;
uint32_t lastLightMs = 0;
int lastBackMa = 0, lastTopMa = 0;
bool lastLimited = false;

// Пока не пришла ни одна команда/кадр, ленты не зажигаем (ТЗ, раздел 6).
bool armed = false;
// Кеша уснула: ленты гасим, но `lights`/сцену не трогаем. В NVS не пишем.
bool asleep = false;

Rgb ambiTarget[LED_BACK_COUNT];
float ambiOut[LED_BACK_COUNT][3];
uint8_t ambiGammaLut[256];
uint8_t ambiGammaLutX10 = 0;
uint32_t ambiLastFrameMs = 0;
uint32_t ambiLastMathMs = 0;
bool ambiFrameSeen = false;
uint16_t ambiLastSeq = 0;
bool ambiSeqValid = false;

AmbiCfg ambiCfg;

Preferences prefs;
bool savePending = false;
uint32_t saveAt = 0;

// ---------------------------------------------------------------- сеть: кто где
IPAddress cacheIp;          // выучили из LC
bool cacheKnown = false;
uint32_t cacheLastMs = 0;

IPAddress lastSender;       // отправитель последнего LC/IK

uint32_t lastTelemetryMs = 0;
bool telemetryNow = true;

// ---------------------------------------------------------------- утилиты
static uint8_t scale8(uint8_t v, uint8_t k) {
  return (uint16_t)v * k / 255;
}

static inline uint8_t u8clamp(float v) {
  if (v <= 0) return 0;
  if (v >= 255) return 255;
  return (uint8_t)(v + 0.5f);
}

// Один шаг перехода. Шаг не меньше 1: иначе при малом dt/tau приращение
// меньше 0.5 округлялось обратно к текущему значению, и лента застревала
// на 1-2/255 (тусклый белый после desk) навсегда.
static inline uint8_t fadeStep(uint8_t cur, float d, float a) {
  float v = (float)cur + d * a;
  if (d > 0 && v < (float)cur + 1.0f) v = (float)cur + 1.0f;
  if (d < 0 && v > (float)cur - 1.0f) v = (float)cur - 1.0f;
  return u8clamp(v);
}

static const char* modeName(LightMode m) {
  switch (m) {
    case LightMode::Off: return "off";
    case LightMode::Color: return "color";
    case LightMode::Rainbow: return "rainbow";
    case LightMode::Chase: return "chase";
    case LightMode::Breathe: return "breathe";
    case LightMode::Desk: return "desk";
    case LightMode::Ambilight: return "ambilight";
  }
  return "off";
}

static bool isAnimated(LightMode m) {
  return m == LightMode::Rainbow || m == LightMode::Chase || m == LightMode::Breathe ||
         m == LightMode::Ambilight;
}

static void hueToRgb(uint16_t hue, uint8_t &r, uint8_t &g, uint8_t &b) {
  const uint8_t h = hue >> 8;
  const uint8_t region = h / 43;
  const uint8_t rem = (h - region * 43) * 6;
  const uint8_t p = 0;
  const uint8_t q = 255 - rem;
  const uint8_t t = rem;
  switch (region) {
    case 0: r = 255; g = t;   b = p;   break;
    case 1: r = q;   g = 255; b = p;   break;
    case 2: r = p;   g = 255; b = t;   break;
    case 3: r = p;   g = q;   b = 255; break;
    case 4: r = t;   g = p;   b = 255; break;
    default: r = 255; g = p;  b = q;   break;
  }
}

// Что реально горит с учётом сцены.
static LightCfg effectiveCfg(bool top) {
  if (scene == Scene::AllOff) return LightCfg{};
  if (scene == Scene::Desk) {
    if (!top) return LightCfg{};
    LightCfg c;
    c.mode = LightMode::Color;
    c.r = c.g = c.b = 255;
    c.brightness = 100;
    c.speed = 50;
    return c;
  }
  LightCfg c = top ? lights.top : lights.back;
  if (asleep) c.mode = LightMode::Off;   // как и на кеше: сон гасит, desk остаётся
  return c;
}

// ---------------------------------------------------------------- гамма и сглаживание
static void ambiBuildGamma() {
  if (ambiGammaLutX10 == ambiCfg.gammaX10) return;
  const float g = ambiCfg.gammaX10 / 10.0f;
  for (int i = 0; i < 256; i++)
    ambiGammaLut[i] = (uint8_t)(powf(i / 255.0f, g) * 255.0f + 0.5f);
  ambiGammaLutX10 = ambiCfg.gammaX10;
}

static bool ambiStale(uint32_t now) {
  // Знаковая разница: handleIk ставит ambiLastFrameMs по своему millis(),
  // который может быть на 1 мс больше `now`, снятого в начале loop().
  // Беззнаковая разница тогда даёт 0xFFFFFFFF и ложно включает stale:
  // каждый принятый кадр на один рендер гасил ленту в ноль (мерцание).
  return !ambiFrameSeen || (int32_t)(now - ambiLastFrameMs) > (int32_t)AMBI_STALE_MS;
}

static void ambiStep(uint32_t now) {
  if (!ambiLastMathMs) ambiLastMathMs = now;
  float dt = (float)(now - ambiLastMathMs);
  ambiLastMathMs = now;
  if (dt < 0) dt = 0;
  if (dt > 100) dt = 100;

  const bool stale = ambiStale(now);
  const float tau = (float)ambiCfg.smoothingMs;
  const float a = tau <= 0.0f ? 1.0f : 1.0f - expf(-dt / tau);

  for (int i = 0; i < LED_BACK_COUNT; i++) {
    const float tr = stale ? 0.0f : (float)ambiGammaLut[ambiTarget[i].r];
    const float tg = stale ? 0.0f : (float)ambiGammaLut[ambiTarget[i].g];
    const float tb = stale ? 0.0f : (float)ambiGammaLut[ambiTarget[i].b];
    ambiOut[i][0] += (tr - ambiOut[i][0]) * a;
    ambiOut[i][1] += (tg - ambiOut[i][1]) * a;
    ambiOut[i][2] += (tb - ambiOut[i][2]) * a;
  }
}

static int fillStrip(int count, const LightCfg& c, uint32_t now, Rgb* out) {
  const uint8_t level = c.mode == LightMode::Desk ? 255 : (uint16_t)c.brightness * 255 / 100;
  const bool ambi = c.mode == LightMode::Ambilight && count == LED_BACK_COUNT;
  if (ambi) {
    ambiBuildGamma();
    ambiStep(now);
  }
  int ma = 0;
  for (int i = 0; i < count; i++) {
    uint8_t r = 0, g = 0, b = 0;
    if (c.mode == LightMode::Off) {
      out[i] = {0, 0, 0};
      continue;
    }
    switch (c.mode) {
      case LightMode::Off:
        break;
      case LightMode::Ambilight: {
        if (!ambi) break;
        const float k = ambiCfg.brightness / 100.0f;
        r = u8clamp(ambiOut[i][0] * k);
        g = u8clamp(ambiOut[i][1] * k);
        b = u8clamp(ambiOut[i][2] * k);
        break;
      }
      case LightMode::Color:
        r = scale8(c.r, level);
        g = scale8(c.g, level);
        b = scale8(c.b, level);
        break;
      case LightMode::Desk:
        r = g = b = 255;
        break;
      case LightMode::Rainbow: {
        uint16_t hue = (uint32_t)i * 65536UL / count;
        hue += (uint16_t)((uint32_t)now * (uint32_t)(5 + c.speed * 3) / 10);
        hueToRgb(hue, r, g, b);
        r = scale8(r, level); g = scale8(g, level); b = scale8(b, level);
        break;
      }
      case LightMode::Chase: {
        const int tail = count / 8 + 2;
        const int period = count + tail;
        const int head = (int)(((uint64_t)now * (uint32_t)(4 + c.speed) / 1000) % period);
        const int d = head - i;
        if (d >= 0 && d < tail) {
          const uint8_t f = (uint16_t)(tail - d) * 255 / tail;
          r = scale8(scale8(c.r, f), level);
          g = scale8(scale8(c.g, f), level);
          b = scale8(scale8(c.b, f), level);
        }
        break;
      }
      case LightMode::Breathe: {
        const float phase = (float)now * (0.0006f + c.speed * 0.00002f);
        const float f = (sinf(phase) + 1.0f) * 0.5f;
        const uint8_t f8 = (uint8_t)(40 + f * 215);
        r = scale8(scale8(c.r, f8), level);
        g = scale8(scale8(c.g, f8), level);
        b = scale8(scale8(c.b, f8), level);
        break;
      }
    }
    out[i] = {r, g, b};
    ma += LED_IDLE_MA + ((int)r + g + b) * LED_MA_PER_CHANNEL / 255;
  }
  return ma;
}

static void showStrip(Adafruit_NeoPixel& strip, int count, const Rgb* px, float k) {
  if (k > 1) k = 1;
  if (k < 0) k = 0;
  for (int i = 0; i < count; i++) {
    strip.setPixelColor(i, strip.Color((uint8_t)(px[i].r * k), (uint8_t)(px[i].g * k),
                                       (uint8_t)(px[i].b * k)));
  }
  strip.show();
}

static bool fadeStrip(Rgb* out, const Rgb* target, int n, bool& active, bool& valid, uint32_t dt) {
  if (!valid) {
    memcpy(out, target, sizeof(Rgb) * n);
    valid = true;
    active = false;
    return false;
  }
  if (!active) {
    memcpy(out, target, sizeof(Rgb) * n);
    return false;
  }
  const float tau = (float)transitionMs;
  const float a = tau <= 0.0f ? 1.0f : 1.0f - expf(-(float)dt / tau);
  bool moving = false;
  for (int i = 0; i < n; i++) {
    const float dr = (float)target[i].r - out[i].r;
    const float dg = (float)target[i].g - out[i].g;
    const float db = (float)target[i].b - out[i].b;
    if (fabsf(dr) < 1.5f && fabsf(dg) < 1.5f && fabsf(db) < 1.5f) {
      out[i] = target[i];
      continue;
    }
    out[i].r = fadeStep(out[i].r, dr, a);
    out[i].g = fadeStep(out[i].g, dg, a);
    out[i].b = fadeStep(out[i].b, db, a);
    moving = true;
  }
  if (!moving) active = false;
  return moving;
}

static int stripMa(const Rgb* px, int n) {
  int ma = 0;
  for (int i = 0; i < n; i++)
    ma += LED_IDLE_MA + ((int)px[i].r + px[i].g + px[i].b) * LED_MA_PER_CHANNEL / 255;
  return ma;
}

static void renderLights(uint32_t now) {
  if (!armed) return;
  LightCfg backEff = effectiveCfg(false), topEff = effectiveCfg(true);
  const bool animated = isAnimated(backEff.mode) || isAnimated(topEff.mode) || backFade || topFade;
  // Даже статичную картинку повторяем раз в 0.5 с: одиночный побитый кадр
  // на длинной линии иначе залипает на ленте (после выключения остаётся
  // последний пиксель/цвет). Раньше это лечилось повторными действиями в меню.
  const uint32_t period = animated ? LIGHT_FRAME_MS : 500;
  if (!lightsDirty && (uint32_t)(now - lastLightMs) < period) return;
  lightsDirty = false;
  lastLightMs = now;

  static Rgb backPix[LED_BACK_COUNT];
  static Rgb topPix[LED_TOP_COUNT];
  fillStrip(LED_BACK_COUNT, backEff, now, backPix);
  fillStrip(LED_TOP_COUNT, topEff, now, topPix);

  if (backEff.mode != lastBackMode) { lastBackMode = backEff.mode; backFade = true; }
  if (topEff.mode != lastTopMode) { lastTopMode = topEff.mode; topFade = true; }

  uint32_t dt = now - fadeLastMs;
  fadeLastMs = now;
  if (dt > 100) dt = 100;
  if (transitionMs <= 0) { backFade = topFade = false; }

  fadeStrip(backShown, backPix, LED_BACK_COUNT, backFade, backShownValid, dt);
  fadeStrip(topShown, topPix, LED_TOP_COUNT, topFade, topShownValid, dt);

  const int backNeed = stripMa(backShown, LED_BACK_COUNT);
  const int topNeed = stripMa(topShown, LED_TOP_COUNT);

  float backK = 1.0f, topK = 1.0f;
  const int budget = POWER_BUDGET_MA;
  const int total = backNeed + topNeed;
  if (total > budget) {
    // Приоритет: desk (3) -> ambilight (2) -> остальные (1).
    const auto prio = [](LightMode m, bool top) {
      if (m == LightMode::Desk || (scene == Scene::Desk && top)) return 3;
      if (m == LightMode::Ambilight) return 2;
      return 1;
    };
    const int backPrio = prio(backEff.mode, false);
    const int topPrio = prio(topEff.mode, true);
    if (backPrio > topPrio) {
      if (backNeed >= budget) {
        backK = (float)budget / backNeed;
        topK = 0;
      } else {
        backK = 1;
        topK = topNeed > 0 ? (float)(budget - backNeed) / topNeed : 0;
        if (topK > 1) topK = 1;
      }
    } else if (topPrio > backPrio) {
      if (topNeed >= budget) {
        topK = (float)budget / topNeed;
        backK = 0;
      } else {
        topK = 1;
        backK = backNeed > 0 ? (float)(budget - topNeed) / backNeed : 0;
        if (backK > 1) backK = 1;
      }
    } else {
      const float k = (float)budget / total;
      backK = topK = k;
    }
  }

  showStrip(stripBack, LED_BACK_COUNT, backShown, backK);
  showStrip(stripTop, LED_TOP_COUNT, topShown, topK);

  lastBackMa = (int)(backNeed * backK + 0.5f);
  lastTopMa = (int)(topNeed * topK + 0.5f);
  lastLimited = backK < 0.999f || topK < 0.999f;
}

// ---------------------------------------------------------------- NVS
static void loadStored() {
  if (!prefs.begin("lights2", true)) return;
  const uint8_t bm = prefs.getUChar("bm", (uint8_t)LightMode::Off);
  stored.back.mode = bm <= (uint8_t)LightMode::Ambilight ? (LightMode)bm : LightMode::Off;
  stored.back.r = prefs.getUChar("br", 255);
  stored.back.g = prefs.getUChar("bg", 255);
  stored.back.b = prefs.getUChar("bb", 255);
  stored.back.brightness = prefs.getUChar("bl", 60);
  stored.back.speed = prefs.getUChar("bs", 50);

  const uint8_t tm = prefs.getUChar("tm", (uint8_t)LightMode::Color);
  stored.top.mode = tm < (uint8_t)LightMode::Desk ? (LightMode)tm : LightMode::Color;
  stored.top.r = prefs.getUChar("tr", 255);
  stored.top.g = prefs.getUChar("tg", 255);
  stored.top.b = prefs.getUChar("tb", 255);
  stored.top.brightness = prefs.getUChar("tl", 100);
  stored.top.speed = prefs.getUChar("ts", 50);
  prefs.end();
}

static void saveStored() {
  if (!prefs.begin("lights2", false)) return;
  prefs.putUChar("bm", (uint8_t)lights.back.mode);
  prefs.putUChar("br", lights.back.r);
  prefs.putUChar("bg", lights.back.g);
  prefs.putUChar("bb", lights.back.b);
  prefs.putUChar("bl", lights.back.brightness);
  prefs.putUChar("bs", lights.back.speed);
  prefs.putUChar("tm", (uint8_t)lights.top.mode);
  prefs.putUChar("tr", lights.top.r);
  prefs.putUChar("tg", lights.top.g);
  prefs.putUChar("tb", lights.top.b);
  prefs.putUChar("tl", lights.top.brightness);
  prefs.putUChar("ts", lights.top.speed);
  prefs.end();

  if (prefs.begin("ambi", false)) {
    prefs.putUShort("smooth", ambiCfg.smoothingMs);
    prefs.putUChar("gamma", ambiCfg.gammaX10);
    prefs.putUChar("bright", ambiCfg.brightness);
    prefs.putBool("black", ambiCfg.blackOff);
    prefs.putUChar("zones", ambiCfg.zones);
    prefs.putBool("rev", ambiCfg.reverse);
    prefs.putUShort("maxw", ambiCfg.maxWidth);
    prefs.putBool("invert", ambiCfg.colorInvert);
    prefs.putUShort("trans", (uint16_t)transitionMs);
    prefs.end();
  }
}

static void loadAmbi() {
  if (!prefs.begin("ambi", true)) return;
  ambiCfg.smoothingMs = prefs.getUShort("smooth", 120);
  ambiCfg.gammaX10 = prefs.getUChar("gamma", 22);
  ambiCfg.brightness = prefs.getUChar("bright", 80);
  ambiCfg.blackOff = prefs.getBool("black", true);
  ambiCfg.zones = prefs.getUChar("zones", LED_BACK_COUNT);
  ambiCfg.reverse = prefs.getBool("rev", true);
  ambiCfg.maxWidth = prefs.getUShort("maxw", 480);
  ambiCfg.colorInvert = prefs.getBool("invert", false);
  transitionMs = prefs.getUShort("trans", 300);
  prefs.end();

  if (ambiCfg.gammaX10 < 10 || ambiCfg.gammaX10 > 30) ambiCfg.gammaX10 = 22;
  if (ambiCfg.brightness > 100) ambiCfg.brightness = 80;
  if (ambiCfg.smoothingMs > 1000) ambiCfg.smoothingMs = 120;
  // zones — число зон сэмплирования (1..64), не число диодов.
  if (ambiCfg.zones < 1 || ambiCfg.zones > 64) ambiCfg.zones = LED_BACK_COUNT;
  if (transitionMs < 0) transitionMs = 0;
  if (transitionMs > 3000) transitionMs = 3000;
}

static void markDirty() {
  lightsDirty = true;
  telemetryNow = true;
}

// Кеша раз в 2 с присылает полное состояние. В NVS пишем только реальные
// изменения, иначе флеш перезаписывается каждые 2 секунды и подтормаживает.
static void markSave() {
  savePending = true;
  saveAt = millis();
}

static bool sameCfg(const LightCfg& a, const LightCfg& b) {
  return a.mode == b.mode && a.r == b.r && a.g == b.g && a.b == b.b &&
         a.brightness == b.brightness && a.speed == b.speed;
}

static bool sameAmbi(const AmbiCfg& a, const AmbiCfg& b) {
  return a.fps == b.fps && a.smoothingMs == b.smoothingMs && a.gammaX10 == b.gammaX10 &&
         a.brightness == b.brightness && a.blackOff == b.blackOff && a.zones == b.zones &&
         a.reverse == b.reverse && a.maxWidth == b.maxWidth && a.colorInvert == b.colorInvert;
}

// ---------------------------------------------------------------- ambilight зоны
static void ambiMapZones(const uint8_t* zones, int n) {
  if (n <= 0) return;
  const bool inv = ambiCfg.colorInvert;
  uint8_t maxv = 0;
  for (int z = 0; z < n; z++) {
    const uint8_t* p = zones + z * 3;
    // Инверсия до проверки «чёрный кадр»: иначе белый экран (0 после
    // инверсии) принимался бы за чёрный и лента гасла бы.
    for (int c = 0; c < 3; c++) {
      const uint8_t v = inv ? (uint8_t)(255 - p[c]) : p[c];
      if (v > maxv) maxv = v;
    }
  }
  const bool black = ambiCfg.blackOff && maxv < 8;

  for (int i = 0; i < LED_BACK_COUNT; i++) {
    if (black) {
      ambiTarget[i] = {0, 0, 0};
      continue;
    }
    float pos = LED_BACK_COUNT > 1 ? (float)i / (LED_BACK_COUNT - 1) : 0.0f;
    if (ambiCfg.reverse) pos = 1.0f - pos;
    float z = pos * (n - 1);
    int z0 = (int)z;
    if (z0 < 0) z0 = 0;
    if (z0 >= n) z0 = n - 1;
    int z1 = z0 + 1 < n ? z0 + 1 : z0;
    const float f = z - z0;
    const uint8_t* a = zones + z0 * 3;
    const uint8_t* b = zones + z1 * 3;
    uint8_t r = (uint8_t)(a[0] + (b[0] - a[0]) * f + 0.5f);
    uint8_t g = (uint8_t)(a[1] + (b[1] - a[1]) * f + 0.5f);
    uint8_t bl = (uint8_t)(a[2] + (b[2] - a[2]) * f + 0.5f);
    if (inv) { r = 255 - r; g = 255 - g; bl = 255 - bl; }
    ambiTarget[i].r = r;
    ambiTarget[i].g = g;
    ambiTarget[i].b = bl;
  }
}

// ---------------------------------------------------------------- LC: команды кеши
static void applyMode(uint8_t side, uint8_t mode, uint8_t r, uint8_t g, uint8_t b,
                      uint8_t brightness, uint8_t speed) {
  if (mode > (uint8_t)LightMode::Ambilight) return;
  if (side == 1) {
    if (mode == (uint8_t)LightMode::Desk) {
      scene = Scene::Desk;
    } else {
      lights.top.mode = (LightMode)mode;
      lights.top.r = r; lights.top.g = g; lights.top.b = b;
      lights.top.brightness = brightness; lights.top.speed = speed;
    }
  } else {
    if (mode == (uint8_t)LightMode::Desk) {
      lights.back.mode = LightMode::Off;
    } else {
      lights.back.mode = (LightMode)mode;
      lights.back.r = r; lights.back.g = g; lights.back.b = b;
      lights.back.brightness = brightness; lights.back.speed = speed;
    }
  }
}

static void applyLc(const uint8_t* buf, int len, const IPAddress& from) {
  if (len < 3 || buf[0] != 'L' || buf[1] != 'C' || buf[2] != PROTO_VERSION) return;
  const uint8_t type = buf[3];
  if (type == 1) {
    if (len < 3 + 8) return;
    const LightCfg before = buf[4] == 1 ? lights.top : lights.back;
    const Scene sceneBefore = scene;
    applyMode(buf[4], buf[5], buf[6], buf[7], buf[8], buf[9], buf[10]);
    armed = true;
    markDirty();
    const bool changed = buf[4] == 1 ? !sameCfg(before, lights.top) : !sameCfg(before, lights.back);
    if (changed || scene != sceneBefore) markSave();
  } else if (type == 2) {
    if (len < 5) return;
    const uint8_t s = buf[4];
    const Scene next = s <= 2 ? (Scene)s : Scene::Normal;
    const bool changed = next != scene;
    scene = next;
    armed = true;
    markDirty();
    if (changed) markSave();
  } else if (type == 3) {
    if (len < 3 + 1 + 13) return;
    const AmbiCfg before = ambiCfg;
    const int beforeTrans = transitionMs;
    ambiCfg.fps = buf[4];
    ambiCfg.smoothingMs = (uint16_t)buf[5] | ((uint16_t)buf[6] << 8);
    ambiCfg.gammaX10 = buf[7];
    ambiCfg.brightness = buf[8];
    ambiCfg.blackOff = buf[9] != 0;
    ambiCfg.zones = buf[10];
    if (ambiCfg.zones < 1 || ambiCfg.zones > 64) ambiCfg.zones = LED_BACK_COUNT;
    ambiCfg.reverse = buf[11] != 0;
    ambiCfg.maxWidth = (uint16_t)buf[12] | ((uint16_t)buf[13] << 8);
    transitionMs = (int)((uint16_t)buf[14] | ((uint16_t)buf[15] << 8));
    ambiCfg.colorInvert = buf[16] != 0;
    if (ambiCfg.gammaX10 < 10 || ambiCfg.gammaX10 > 30) ambiCfg.gammaX10 = 22;
    if (ambiCfg.brightness > 100) ambiCfg.brightness = 80;
    if (ambiCfg.smoothingMs > 1000) ambiCfg.smoothingMs = 120;
    if (transitionMs > 3000) transitionMs = 3000;
    ambiGammaLutX10 = 0;
    armed = true;
    markDirty();
    if (!sameAmbi(before, ambiCfg) || transitionMs != beforeTrans) markSave();
  } else if (type == 4) {
    // ping: только обновляем адрес кеши и отвечаем телеметрией
    telemetryNow = true;
  } else if (type == 5) {
    // сон кеши: гасим ленты, состояние `lights`/сцену не меняем
    if (len < 5) return;
    asleep = buf[4] != 0;
    armed = true;
    markDirty();
  } else {
    return;
  }

  cacheIp = from;
  cacheKnown = true;
  cacheLastMs = millis();
}

// ---------------------------------------------------------------- IK: кадры агента
static void handleIk(const uint8_t* buf, int len, const IPAddress& from) {
  if (len < 7 || buf[0] != 'I' || buf[1] != 'K' || buf[2] != PROTO_VERSION) return;
  const int nl = buf[5], nr = buf[6];
  if (nl < 1 || nl > 64 || nr < 0 || nr > 64) return;
  if (len < 7 + 3 * (nl + nr)) return;

  // Кадры вне ambilight выбрасываем: сцена/режим важнее.
  const LightCfg back = effectiveCfg(false);
  if (scene != Scene::Normal || back.mode != LightMode::Ambilight) return;

  const uint16_t seq = (uint16_t)buf[3] | ((uint16_t)buf[4] << 8);
  const uint32_t now = millis();
  if (ambiSeqValid && (uint32_t)(now - ambiLastFrameMs) < 500) {
    // В непрерывном потоке (кадры идут чаще 0.5 с) seq обязан расти:
    // d<=0 — дубликат или опоздавший кадр. Если пауза была длиннее,
    // это перезапуск агента, и seq мог начаться заново — принимаем.
    const int16_t d = (int16_t)(seq - ambiLastSeq);
    if (d <= 0) return;
  }

  ambiMapZones(buf + 7, nl);
  ambiLastSeq = seq;
  ambiSeqValid = true;
  ambiLastFrameMs = now;
  ambiFrameSeen = true;
  armed = true;
  lightsDirty = true;

  // Адрес кеши учим из LC (type 4 ping раз в 2 с): from здесь — IP
  // ПК-агента, и перезапись cacheIp уводила телеметрию LT на ПК,
  // оставляя интерфейс и кешу age_ms ~2000 вместо ~1000.
  if (!cacheKnown) {
    cacheIp = from;
    cacheKnown = true;
  }
}

// ---------------------------------------------------------------- LT: телеметрия
static void sendTelemetry() {
  uint8_t flags = 0;
  const bool active = armed && scene == Scene::Normal && lights.back.mode == LightMode::Ambilight;
  const bool stale = active && ambiStale(millis());
  if (active) flags |= 1;
  if (stale) flags |= 2;
  if (armed) flags |= 4;

  uint8_t buf[12];
  buf[0] = 'L'; buf[1] = 'T'; buf[2] = PROTO_VERSION; buf[3] = flags;
  const uint16_t bm = (uint16_t)lastBackMa, tm = (uint16_t)lastTopMa;
  buf[4] = bm & 0xFF; buf[5] = bm >> 8;
  buf[6] = tm & 0xFF; buf[7] = tm >> 8;
  buf[8] = (uint8_t)effectiveCfg(false).mode;
  buf[9] = (uint8_t)effectiveCfg(true).mode;
  buf[10] = ambiLastSeq & 0xFF; buf[11] = ambiLastSeq >> 8;

  ltUdp.beginPacket(cacheKnown ? cacheIp : IPAddress(255, 255, 255, 255), LT_PORT);
  ltUdp.write(buf, sizeof buf);
  ltUdp.endPacket();
}

// ---------------------------------------------------------------- сеть
static void printNetInfo() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi: не подключено");
    return;
  }
  Serial.printf("inakenti-leds: IP=%s MAC=%s host=inakenti-leds.local\n",
                WiFi.localIP().toString().c_str(), WiFi.macAddress().c_str());
}

static void setupWifi() {
  WiFi.persistent(false);
  WiFi.setHostname("inakenti-leds");
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setTxPower(WIFI_TX_POWER);
  Serial.printf("Wi-Fi: подключаюсь к %s, TX %.1f dBm\n", WIFI_SSID,
                (double)WIFI_TX_POWER / 4.0);
}

void setup() {
  setCpuFrequencyMhz(CPU_MHZ);
  Serial.begin(115200);
  delay(500);
  Serial.println("=== inakenti leds " FW_VERSION " ===");
  Serial.printf("ленты: задняя %d (GPIO%d), верхняя %d (GPIO%d), бюджет %d мА\n",
                LED_BACK_COUNT, LED_BACK_PIN, LED_TOP_COUNT, LED_TOP_PIN, POWER_BUDGET_MA);

  stripBack.begin();
  stripBack.setBrightness(255);
  stripBack.clear();
  stripBack.show();
  stripTop.begin();
  stripTop.setBrightness(255);
  stripTop.clear();
  stripTop.show();

  loadStored();
  loadAmbi();
  ambiBuildGamma();

  // Сеть поднимаем ДО UDP: `udp.begin()` регистрирует приём в lwip, а до
  // инициализации TCP/IP-стека это роняет плату в перезагрузку.
  setupWifi();
  ikUdp.begin(IK_PORT);
  lcUdp.begin(LC_PORT);
  ltUdp.begin(LT_PORT);
  Serial.printf("UDP: IK %d, LC %d, LT %d\n", IK_PORT, LC_PORT, LT_PORT);

  if (MDNS.begin("inakenti-leds")) {
    MDNS.addService("inakenti", "udp", LT_PORT);
    Serial.println("mDNS: inakenti-leds.local");
  }
}

uint32_t lastWifiCheck = 0;
void loop() {
  const uint32_t now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiCheck >= 5000) {
      lastWifiCheck = now;
      Serial.println("Wi-Fi: переподключаюсь");
      WiFi.reconnect();
    }
  } else if (now - lastWifiCheck >= 10000) {
    lastWifiCheck = now;
    printNetInfo();
  }

  // IK — кадры ambilight.
  for (;;) {
    int avail = ikUdp.parsePacket();
    if (avail <= 0) break;
    // 7 + 3*(64+64) = 391: с запасом на максимальный кадр IK.
    uint8_t buf[400];
    if (avail > (int)sizeof buf) {
      while (ikUdp.available()) ikUdp.read();
      continue;
    }
    int len = ikUdp.read(buf, sizeof buf);
    if (len > 0) handleIk(buf, len, ikUdp.remoteIP());
  }

  // LC — редкие команды кеши.
  for (;;) {
    int avail = lcUdp.parsePacket();
    if (avail <= 0) break;
    uint8_t buf[64];
    if (avail > (int)sizeof buf) {
      while (lcUdp.available()) lcUdp.read();
      continue;
    }
    int len = lcUdp.read(buf, sizeof buf);
    if (len > 0) applyLc(buf, len, lcUdp.remoteIP());
  }

  renderLights(millis());

  if (telemetryNow || now - lastTelemetryMs >= 1000) {
    lastTelemetryMs = now;
    telemetryNow = false;
    sendTelemetry();
  }

  if (savePending && now - saveAt >= 2000) {
    savePending = false;
    saveStored();
  }

  delay(1);
}
