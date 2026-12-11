// inakenti, прошивка 0.10.0: показывает на экране данные от ПК-агента.
// 0.6.1: тема gruvbox light (бежевый фон, тёмный текст), карточки, градиентные полосы,
//        ручка на прогрессе, динамический шаг громкости на энкодере.
// 0.6.2: фикс чёрного фона под буквами (bg цвет u8g2); SPI 20 МГц; самолечение (циклическая перерисовка) есть, но выключено: HEAL_MS=0.
// 0.7.0: две ленты: GPIO21 — белая на 100%, GPIO47 — радуга с ограничением по мощности БП.
// 0.8.0: управление лентами по WebSocket (lights.set), динамическое распределение мощности БП,
//        режимы off/color/rainbow/chase/breathe/desk. Webui лежит в webui/ и работает с ПК.
// 0.9.0: задняя лента — GPIO47 (49 диодов), верхняя — GPIO21 (43 диода).
//        Выбор источника музыки (MPRIS) с экрана/энкодера, сохранение в NVS.
//        Сон по sleep_after_s: гаснут ленты и подсветка, кроме desk.
// 0.10.0: главное меню с быстрыми действиями «весь свет» и «верхняя белым 100%».
// Протокол: docs/protocol.md (версия 1).
#include <Adafruit_GFX.h>
#ifndef LEDS_REMOTE
#include <Adafruit_NeoPixel.h>
#endif
#include <Adafruit_ST7789.h>
#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <SPI.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <WebSocketsServer.h>
#include <WiFi.h>
#include <WiFiUdp.h>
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

#define FW_VERSION "0.11.0"
#define PROTO_VERSION 1
#define PC_TIMEOUT_MS 5000

// ---------------------------------------------------------------- настройки производительности и питания
#ifndef CPU_MHZ
#define CPU_MHZ 160                       // при idle-цикле (delay(1) в loop) нагрев почти не растёт
#endif
#ifndef TFT_SPI_HZ
#define TFT_SPI_HZ 20000000               // ниже скорость = меньше ошибок передачи на длинных проводах
#endif
#ifndef WIFI_TX_POWER
#define WIFI_TX_POWER WIFI_POWER_15dBm    // компромисс между пиками тока и стабильностью связи
#endif
#ifndef PANEL_REFRESH_MS
#define PANEL_REFRESH_MS 2000             // как часто тихо переписывать регистры дисплея
#endif
#ifndef HEAL_MS
#define HEAL_MS 0                         // 0 = самолечение выключено (ухудшало картинку); >0: период перерисовки, мс
#endif
#ifndef DEBUG_LOG
#define DEBUG_LOG 0                       // 1: подробные логи на каждое сообщение/событие энкодера
#endif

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
#ifndef ENC_STEPS      // отсчётов на один щелчок (у этого энкодера 2)
#define ENC_STEPS 2
#endif
#ifndef ENC_INVERT     // 1: поменять направление вращения
#define ENC_INVERT 1
#endif
#define ENC_VOL_STEP 1     // процентов громкости на щелчок при медленном вращении
// Ускорение: чем быстрее крутишь (меньше мс между щелчками), тем больше множитель шага.
#define ENC_ACCEL_T1_MS 120  // медленнее этого: x1
#define ENC_ACCEL_T2_MS 70   // от T1 до T2: x2
#define ENC_ACCEL_T3_MS 40   // от T2 до T3: x3, быстрее: x5
#define ENC_VOL_MAX_JUMP 15  // максимум процентов за один пакет
#define ENC_LONG_MS 2000    // долгое нажатие (лайк)
#define ENC_DOUBLE_MS 350   // окно двойного нажатия (главное меню)
#define ENC_DEBOUNCE_MS 25

// Две ленты WS2812B. Задняя — GPIO47 (49 диодов), верхняя — GPIO21 (43 диода).
// Количество диодов должно точно совпадать с реальным, иначе поедут последние пиксели.
#define LED_BACK_PIN 47
#ifndef LED_BACK_COUNT
#define LED_BACK_COUNT 49
#endif
#define LED_TOP_PIN 21
#ifndef LED_TOP_COUNT
#define LED_TOP_COUNT 43
#endif

// Паспортная мощность БП и запас. Питание лент 5 В, БП 25 Вт => 5 А.
// Нагрузку выше 80% не закладываем: БП и провода греются, а яркость растёт нелинейно.
#define PSU_VOLTS 5.0f
#define PSU_WATTS 25.0f
#define PSU_LOAD_LIMIT 0.80f
#define POWER_BUDGET_MA ((int)(PSU_WATTS / PSU_VOLTS * 1000.0f * PSU_LOAD_LIMIT))
#define LED_MA_PER_CHANNEL 20      // один цветовой канал WS2812B на полной яркости
#define LED_IDLE_MA 1              // собственное потребление диода
#define LIGHT_FRAME_MS 33          // ~30 кадров/с для анимаций
#define AMBI_UDP_PORT 4210         // сюда агент шлёт кадры ambilight (только LEDS_LOCAL)
#define LED_CMD_PORT 4211          // кеша -> плата-лент: команды LC
#define LED_TELEM_PORT 4212        // плата-лент -> кеша: телеметрия LT
#define LED_TIMEOUT_MS 3500        // нет LT дольше: плата-лент считается оффлайн
#define AMBI_STALE_MS 1500         // нет кадров дольше: считаем захват зависшим
#define AMBI_PREVIEW_MS 200        // не чаще 5 раз в секунду отдаём предпросмотр в webui

Adafruit_ST7789 tft(&SPI, TFT_CS, TFT_DC, TFT_RST);
constexpr int SCR_W = 320, SCR_H = 240;
constexpr int SCRATCH_H = 28;     // выше самого высокого блока (заголовок, 26)
GFXcanvas16 scratch(SCR_W, SCRATCH_H);  // один буфер на любой текстовый блок, 17 КБ
U8G2_FOR_ADAFRUIT_GFX u8g2;
WebSocketsServer ws(80);
ESP32Encoder enc;
#ifndef LEDS_REMOTE
Adafruit_NeoPixel stripBack(LED_BACK_COUNT, LED_BACK_PIN, NEO_GRB + NEO_KHZ800);
Adafruit_NeoPixel stripTop(LED_TOP_COUNT, LED_TOP_PIN, NEO_GRB + NEO_KHZ800);
#endif

// ---------------------------------------------------------------- палитра
// Gruvbox light. Фон бежевый, а не белый: на IPS так мягче и нет «ядерной» белизны.
// P_* (яркие) идут на полосы и значки, T_* (тёмные «faded») на цветной текст, чтобы читался на светлом.
// Всё в одном месте: правь цифры RGB под вкус.
constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
constexpr uint16_t P_BG     = rgb565(235, 219, 178);  // bg1: общий фон
constexpr uint16_t P_PANEL  = rgb565(251, 241, 199);  // bg0: карточки и шапка
constexpr uint16_t P_TRACK  = rgb565(213, 196, 161);  // bg2: «рельса» полос
constexpr uint16_t P_FG     = rgb565(60, 56, 54);     // fg1: основной текст
constexpr uint16_t P_DIM    = rgb565(124, 111, 100);  // приглушённый текст
constexpr uint16_t P_GRAY   = rgb565(168, 153, 132);  // полосы при потере связи
// яркие (полосы, значки)
constexpr uint16_t P_RED    = rgb565(204, 36, 29);
constexpr uint16_t P_GREEN  = rgb565(152, 151, 26);
constexpr uint16_t P_YELLOW = rgb565(215, 153, 33);
constexpr uint16_t P_BLUE   = rgb565(69, 133, 136);
constexpr uint16_t P_PURPLE = rgb565(177, 98, 134);
constexpr uint16_t P_AQUA   = rgb565(104, 157, 106);
constexpr uint16_t P_ORANGE = rgb565(214, 93, 14);
// тёмные (цветной текст)
constexpr uint16_t T_RED    = rgb565(157, 0, 6);
constexpr uint16_t T_GREEN  = rgb565(121, 116, 14);
constexpr uint16_t T_YELLOW = rgb565(181, 118, 20);
constexpr uint16_t T_BLUE   = rgb565(7, 102, 120);
constexpr uint16_t T_PURPLE = rgb565(143, 63, 113);
constexpr uint16_t T_AQUA   = rgb565(66, 123, 88);
constexpr uint16_t T_ORANGE = rgb565(175, 58, 3);

// Смешивание двух RGB565 цветов, t = 0..255
static uint16_t mix(uint16_t a, uint16_t b, int t) {
  if (t < 0) t = 0;
  if (t > 255) t = 255;
  int r1 = (a >> 11) & 31, g1 = (a >> 5) & 63, b1 = a & 31;
  int r2 = (b >> 11) & 31, g2 = (b >> 5) & 63, b2 = b & 31;
  int r = r1 + (r2 - r1) * t / 255;
  int g = g1 + (g2 - g1) * t / 255;
  int bl = b1 + (b2 - b1) * t / 255;
  return (r << 11) | (g << 5) | bl;
}

// Цвет нагрузки: зелёный до ~50%, жёлтый ~70%, красный от ~90%
static uint16_t loadColor(float p) {
  if (isnan(p)) return P_DIM;
  if (p <= 0) return P_GREEN;
  if (p < 60) return mix(P_GREEN, P_YELLOW, (int)(p * 255 / 60));
  if (p < 100) return mix(P_YELLOW, P_RED, (int)((p - 60) * 255 / 40));
  return P_RED;
}

// ---------------------------------------------------------------- состояние
enum class Role : uint8_t { None, Agent, Web };
Role roles[WEBSOCKETS_SERVER_CLIENT_MAX];

Track track;
Volume volume;
Metrics metrics;
bool pcOnline = false, pcIdle = false, everOnline = false;
uint32_t lastAgentMs = 0;
bool servicesUp = false;
bool forceBars = false;  // принудительная перерисовка полос плеера (смена dim-состояния)
// Самолечение: если при передаче по SPI прилетел битый кусок, он не должен висеть вечно.
// Раз в HEAL_MS перерисовываем один из четырёх блоков экрана целиком, даже если данные не менялись.
bool healLabels = false, healStatus = false, healPlayer = false, healMetrics = false;
bool rowForce = false;

// ---------------------------------------------------------------- состояние света
enum class LightMode : uint8_t { Off, Color, Rainbow, Chase, Breathe, Desk, Ambilight };

struct Rgb { uint8_t r, g, b; };

struct LightCfg {
  LightMode mode = LightMode::Off;
  uint8_t r = 255, g = 255, b = 255;
  uint8_t brightness = 100;  // 0..100
  uint8_t speed = 50;        // 0..100, для анимаций
};

struct Lights {
  LightCfg back;  // GPIO47, 49 диодов, задняя
  LightCfg top;   // GPIO21, 43 диода, верхняя
};

// Настройки ambilight. Захват делает агент, плата применяет сглаживание,
// гамму, яркость и раскладку зон на физические диоды.
struct AmbiCfg {
  bool autoResume = true;
  char output[20] = "auto";
  uint8_t sample = 1;          // 0 stripes, 1 bottom, 2 average
  uint8_t bottomPct = 35;      // 5..100
  uint8_t zones = LED_BACK_COUNT;
  bool reverse = true;
  uint8_t fps = 30;            // 1..60
  uint16_t smoothingMs = 120;  // 0..1000
  uint8_t gammaX10 = 22;       // 10..30 => 1.0..3.0
  uint8_t brightness = 80;     // 0..100
  bool blackOff = true;
  uint16_t maxWidth = 480;
  bool colorInvert = false;    // инверсия RGB: если кадр приходит «наоборот»
  bool preview = false;
};

Lights lights;                 // запрошенное состояние каждой ленты

// Сцена — это оверлей поверх запрошенного состояния. `lights` не ломается при
// входе в desk/all_off, поэтому выход из сцены возвращает ровно то, что было.
enum class Scene : uint8_t { Normal, Desk, AllOff };
Scene scene = Scene::Normal;

Scene allOffPrevScene = Scene::Normal;  // куда вернуться после «Весь свет: вкл»
Scene deskPrevScene = Scene::Normal;    // Normal или AllOff

LightCfg deskTopSnapshot;      // верхняя до desk, чтобы предложить вернуть
bool deskTopValid = false;

LightCfg restoreTopSnapshot;   // верхняя до desk, если ушли в другой режим
bool restoreTopValid = false;
uint32_t restorePromptUntil = 0;

LightCfg ambiPrev;             // задняя лента до включения ambient
bool ambiPrevValid = false;

int transitionMs = 300;        // плавность включения/выключения, 0..3000

// Плавный переход: последний показанный кадр каждой ленты. При смене режима
// ведём его к новому состоянию, пока не совпадёт.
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
Preferences lightPrefs;
bool lightsSavePending = false;
uint32_t lightsSaveAt = 0;

AmbiCfg ambiCfg;
Rgb ambiTarget[LED_BACK_COUNT];             // последний кадр в sRGB, по физическим диодам
float ambiOut[LED_BACK_COUNT][3];           // сглаженные линейные значения 0..255
uint8_t ambiGammaLut[256];
uint8_t ambiGammaLutX10 = 0;
uint32_t ambiLastFrameMs = 0;
uint32_t ambiLastPreviewMs = 0;
uint32_t ambiLastMathMs = 0;
bool ambiFrameSeen = false;
bool ambiDemandActive = false;
bool ambiDemandKnown = false;
bool ambiCaptureOk = false;
char ambiBackend[16] = "";
char ambiError[32] = "";
#ifdef LEDS_REMOTE
// Связь с платой-лент: команды LC и телеметрия LT.
WiFiUDP ledsUdp;
IPAddress ledsIp;
bool ledsIpValid = false;
bool ledsOnline = false;
uint32_t ledsLastMs = 0;
uint32_t ledsLastSyncMs = 0;
uint32_t ledsLastStateMs = 0;
uint16_t ledsLastSeq = 0;
LightMode ledsBackMode = LightMode::Off;
LightMode ledsTopMode = LightMode::Off;
bool ledsAmbiActive = false;
bool ledsAmbiStale = false;
bool ledsArmed = false;
bool ledsIpPending = false;   // найденный адрес ждёт сохранения в NVS
#else
WiFiUDP ambiUdp;
#endif

// ---------------------------------------------------------------- источники музыки
// Плата — источник правды: выбранный источник хранится в NVS и переживает
// перезагрузку. Агент на ПК присылает список MPRIS-плееров, которые видит
// playerctl, а плата просит его переключиться на сохранённый.
constexpr int MAX_SOURCES = 12;
constexpr int SOURCE_ID_LEN = 48;
constexpr int SOURCE_LABEL_LEN = 40;

struct SourceInfo {
  char id[SOURCE_ID_LEN] = "";
  char label[SOURCE_LABEL_LEN] = "";
};

SourceInfo sources[MAX_SOURCES];
int sourceCount = 0;
int sourceSel = 0;
char sourceId[SOURCE_ID_LEN] = "";

// ---------------------------------------------------------------- UI, сон и настройки
Preferences uiPrefs;
bool prefsBusy = false;  // true, пока какое-то хранилище Preferences открыто
int sleepAfterS = 600;        // сон при оффлайн-ПК и бездействии
int lcdBrightness = 100;      // 0..100, ШИМ на TFT_BLK
bool sleeping = false;
uint32_t lastActivityMs = 0;
enum class MenuPage : uint8_t { Main, Sources, Metrics, Network, Board };
bool menuOpen = false;
MenuPage menuPage = MenuPage::Main;
int menuSel = 0;
int menuTop = 0;

// ---------------------------------------------------------------- энкодер: настройки
// Действия для привязки к жестам. Порядок совпадает с webui.
enum : uint8_t {
  A_NONE = 0, A_VOLUME, A_NEXT_PREV, A_PLAY_PAUSE, A_LIKE,
  A_MENU, A_DESK, A_AMBIENT, A_ALL, A_TOP, A_COUNT
};

struct EncCfg {
  uint8_t rotate = A_VOLUME;
  uint8_t holdRotate = A_NEXT_PREV;
  uint8_t click = A_PLAY_PAUSE;
  uint8_t doubleClick = A_MENU;
  uint8_t tripleClick = A_LIKE;
  uint8_t longPress = A_DESK;
  uint8_t clickHold = A_AMBIENT;
  uint16_t doubleMs = 320;         // окно двойного клика
  uint16_t tripleMs = 600;         // окно тройного клика
  uint16_t longMs = 700;           // порог долгого нажатия
  uint16_t clickHoldMs = 700;      // порог удержания после клика
  uint16_t clickHoldWindowMs = 400;// окно между кликом и удержанием
  uint8_t volumeStep = 2;          // % за щелчок
  bool volumeAccel = true;
  bool invertRotation = false;
};
EncCfg encCfg;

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
  u8g2.setBackgroundColor(bg);  // если библиотека вдруг рисует фон под буквами, он будет цвета карточки, а не чёрным
  u8g2.setFont(font);
  u8g2.setFontMode(1);          // повторно после setFont: на случай, если он сбрасывает режим
  int asc = u8g2.getFontAscent(), desc = u8g2.getFontDescent();
  int base = (h - (asc - desc)) / 2 + asc;
  int tw = u8g2.getUTF8Width(s);
  int px = align == 1 ? w - tw : align == 2 ? (w - tw) / 2 : 0;
  u8g2.drawUTF8(px + dx, base, s);
  if (dx2 != NO2) u8g2.drawUTF8(px + dx2, base, s);
  pushScratch(x, y, w, h);
}

// Скругление концов полосы: сдвиг по вертикали для колонки на расстоянии d от края
static int capInset(int d, int r) {
  if (d >= r) return 0;
  float dx = r - d - 0.5f;
  float hh = sqrtf((float)r * r - dx * dx);
  return (int)(r - hh + 0.5f);
}

// Скруглённая полоса с горизонтальным градиентом c1→c2 (по всей длине рельсы, заливка её «открывает»).
// knob: белая ручка на конце заливки (для прогресса трека). bg: цвет карточки под полосой.
static void drawBar(int x, int y, int w, int h, int fillPx, uint16_t c1, uint16_t c2, uint16_t bg, bool knob = false) {
  const int pad = knob ? 3 : 0;
  int bh = h + 2 * pad;
  if (bh > SCRATCH_H) bh = SCRATCH_H;
  if (w > SCR_W) w = SCR_W;
  const int r = h / 2;
  scratch.fillRect(0, 0, w, bh, bg);
  scratch.fillRoundRect(0, pad, w, h, r, P_TRACK);
  if (fillPx > w) fillPx = w;
  for (int i = 0; i < fillPx; i++) {
    int d = i < fillPx - 1 - i ? i : fillPx - 1 - i;
    int in = capInset(d, r);
    scratch.drawFastVLine(i, pad + in, h - 2 * in, mix(c1, c2, w > 1 ? i * 255 / (w - 1) : 0));
  }
  if (knob && fillPx > 0) {
    int kr = h / 2 + pad - 1;
    int cy = pad + h / 2;
    int kx = fillPx;
    if (kx < kr) kx = kr;
    if (kx > w - kr) kx = w - kr;
    scratch.fillCircle(kx, cy, kr, P_FG);
    scratch.fillCircle(kx, cy, kr - 3 > 0 ? kr - 3 : 1, mix(c1, c2, w > 1 ? kx * 255 / (w - 1) : 0));
  }
  pushScratch(x, y - pad, w, bh);
}

static void drawHeart(int x, int y, bool on) {
  tft.fillRect(x, y, 16, 15, P_PANEL);
  if (!on) return;
  tft.fillCircle(x + 4, y + 4, 4, P_RED);
  tft.fillCircle(x + 11, y + 4, 4, P_RED);
  tft.fillTriangle(x, y + 6, x + 15, y + 6, x + 7, y + 14, P_RED);
}

// Бегущая строка: короткий текст стоит, длинный едет с паузой в начале.
// Ширина текста кешируется (tw), чтобы не считать её на каждом тике.
struct Marquee {
  char text[128] = "";
  int off = 0, tw = -1;
  uint32_t nextStep = 0;
  bool dirty = true;
  void set(const char* s, uint32_t now) {
    if (!strcmp(text, s)) return;
    copyStr(text, sizeof text, s);
    off = 0;
    tw = -1;
    nextStep = now + 1500;
    dirty = true;
  }
  void tick(int x, int y, int w, int h, const uint8_t* font, uint16_t fg, uint32_t now) {
    if (tw < 0) tw = textWidth(text, font);
    if (tw <= w) {
      if (dirty) drawText(x, y, w, h, text, font, fg, P_PANEL);
      dirty = false;
      return;
    }
    const int GAP = 40;
    if (dirty || now >= nextStep) {
      drawText(x, y, w, h, text, font, fg, P_PANEL, 0, -off, -off + tw + GAP);
      if (dirty) dirty = false;
      else {
        off += 3;  // реже перерисовка, та же скорость
        if (off >= tw + GAP) {
          off = 0;
          nextStep = now + 1500;
        } else nextStep = now + 45;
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

// Самолечение панели: если просадка питания сбросила регистры ST7789 (формат цвета, поворот,
// инверсия, «display on»), кеши об этом не знают. Тихо переписываем регистры; на экране не видно.
static void refreshPanel() {
  uint8_t colmod = 0x55;  // RGB565
  tft.sendCommand(ST77XX_COLMOD, &colmod, 1);
  tft.setRotation(1);
  tft.invertDisplay(TFT_INVERT);
  tft.sendCommand(ST77XX_DISPON);
}

// ---------------------------------------------------------------- раскладка 320x240
// Шапка 0..21 + градиентная линия 22..23. Карточка плеера и карточка метрик со скруглением.
constexpr int X0 = 14;                 // левый отступ контента внутри карточек
constexpr int CARD_X = 4, CARD_W = 312, CARD_R = 8;
constexpr int CARD1_Y = 27, CARD1_H = 95;
constexpr int CARD2_Y = 126, CARD2_H = 111;
constexpr int Y_STATUS = 0, Y_TITLE = 30, Y_ARTIST = 56, Y_PROG = 80, Y_VOL = 100, Y_MET = 130, ROW_H = 17;

static const uint16_t LABEL_COL[6] = {T_BLUE, T_PURPLE, T_GREEN, T_ORANGE, T_AQUA, T_YELLOW};

// Подписи и линия под шапкой: перерисовываются при старте и по кругу для самолечения
static void drawLabels() {
  for (int x = 0; x < SCR_W; x++) tft.drawFastVLine(x, 22, 2, mix(P_YELLOW, P_ORANGE, x * 255 / (SCR_W - 1)));
  const char* labels[] = {"CPU", "GPU", "RAM", "SWAP", "DISK", "PSI"};
  for (int i = 0; i < 6; i++)
    drawText(X0, Y_MET + i * ROW_H, 40, ROW_H, labels[i], u8g2_font_6x13B_t_cyrillic, LABEL_COL[i], P_PANEL);
  drawText(X0, Y_VOL, 34, 16, "VOL", u8g2_font_6x13B_t_cyrillic, T_PURPLE, P_PANEL);
}

static void drawStatic() {
  tft.fillScreen(P_BG);
  tft.fillRect(0, 0, SCR_W, 22, P_PANEL);
  tft.fillRoundRect(CARD_X, CARD1_Y, CARD_W, CARD1_H, CARD_R, P_PANEL);
  tft.fillRoundRect(CARD_X, CARD2_Y, CARD_W, CARD2_H, CARD_R, P_PANEL);
  drawLabels();
}

static void drawStatus(uint32_t now) {
  static char cName[16], cIp[24], cPc[40];
  static uint16_t cPcColor = 0;
  bool f = healStatus;
  healStatus = false;
  if (changed(cName, sizeof cName, "inakenti") | f) drawText(10, Y_STATUS, 90, 20, "inakenti", u8g2_font_7x13_t_cyrillic, T_BLUE, P_PANEL);

  char ip[24] = "";
  if (WiFi.status() == WL_CONNECTED) snprintf(ip, sizeof ip, "%s", WiFi.localIP().toString().c_str());
  if (changed(cIp, sizeof cIp, ip) | f) drawText(104, Y_STATUS, 100, 20, ip, u8g2_font_6x13_t_cyrillic, P_DIM, P_PANEL, 2);

  char pc[40];
  uint16_t col;
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(pc, sizeof pc, "Wi-Fi: ожидание");
    col = T_YELLOW;
  } else if (pcOnline) {
    snprintf(pc, sizeof pc, "%s", pcIdle ? "ПК: простой" : "ПК: онлайн");
    col = pcIdle ? T_YELLOW : T_GREEN;
  } else if (everOnline) {
    snprintf(pc, sizeof pc, "ПК: оффлайн %uс", (unsigned)((now - lastAgentMs) / 1000));
    col = T_RED;
  } else {
    snprintf(pc, sizeof pc, "ПК: нет связи");
    col = T_RED;
  }
  if (changed(cPc, sizeof cPc, pc) | (col != cPcColor) | f) {
    cPcColor = col;
    drawText(210, Y_STATUS, 104, 20, pc, u8g2_font_6x13_t_cyrillic, col, P_PANEL, 1);
  }
}

static void drawPlayer(uint32_t now) {
  bool f = healPlayer;
  healPlayer = false;
  if (f) mqTitle.dirty = mqArtist.dirty = true;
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
    forceBars = true;
  }
  mqTitle.tick(X0, Y_TITLE, 292, 26, u8g2_font_10x20_t_cyrillic, dim ? P_DIM : P_FG, now);
  mqArtist.tick(X0, Y_ARTIST, 292, 20, u8g2_font_9x15_t_cyrillic, dim ? P_DIM : T_PURPLE, now);

  // позиция в треке: между сообщениями агента досчитываем сами
  uint32_t pos = track.pos_ms;
  if (track.status == Status::Playing) pos += now - track.rx_ms;
  if (track.len_ms && pos > track.len_ms) pos = track.len_ms;

  static int cIcon = -1;
  int icon = !track.valid ? 0 : (int)track.status + 1;
  if (icon != cIcon || f) {
    cIcon = icon;
    tft.fillRect(X0, Y_PROG, 16, 16, P_PANEL);
    if (icon == 2) tft.fillTriangle(X0 + 2, Y_PROG + 1, X0 + 2, Y_PROG + 14, X0 + 14, Y_PROG + 7, P_GREEN);
    else if (icon == 3) { tft.fillRect(X0 + 2, Y_PROG + 1, 4, 14, P_YELLOW); tft.fillRect(X0 + 9, Y_PROG + 1, 4, 14, P_YELLOW); }
    else if (icon == 1) tft.fillRoundRect(X0 + 2, Y_PROG + 2, 12, 12, 2, P_DIM);
  }
  static int cBar = -1;
  float frac = (track.valid && track.len_ms) ? 100.0f * pos / track.len_ms : 0;
  int px = barPx(frac, 184);
  if (px != cBar || forceBars || f) {
    cBar = px;
    if (dim) drawBar(36, Y_PROG + 4, 184, 8, px, P_GRAY, P_GRAY, P_PANEL, true);
    else drawBar(36, Y_PROG + 4, 184, 8, px, P_BLUE, P_PURPLE, P_PANEL, true);
  }
  static char cTime[32];
  char a[12], b[12], tm[32];
  fmtTime(a, sizeof a, pos);
  fmtTime(b, sizeof b, track.len_ms);
  if (track.valid) snprintf(tm, sizeof tm, "%s / %s", a, b);
  else tm[0] = 0;
  if (changed(cTime, sizeof cTime, tm) | f) drawText(226, Y_PROG, 82, 16, tm, u8g2_font_6x13_t_cyrillic, P_FG, P_PANEL, 1);

  // громкость
  static int cVol = -2;
  static bool cMute = false;
  if (volume.pct != cVol || volume.muted != cMute || f) {
    cVol = volume.pct;
    cMute = volume.muted;
    uint16_t col = volume.muted ? T_RED : T_AQUA;
    int vpx = volume.valid ? barPx((float)volume.pct, 168) : 0;
    if (volume.muted) drawBar(52, Y_VOL + 4, 168, 8, vpx, P_RED, P_RED, P_PANEL);
    else drawBar(52, Y_VOL + 4, 168, 8, vpx, P_AQUA, P_GREEN, P_PANEL);
    char vt[12];
    if (!volume.valid) snprintf(vt, sizeof vt, "--");
    else if (volume.muted) snprintf(vt, sizeof vt, "MUTE");
    else snprintf(vt, sizeof vt, "%d%%", volume.pct);
    drawText(226, Y_VOL, 58, 16, vt, u8g2_font_6x13B_t_cyrillic, col, P_PANEL, 1);
  }
  // лайк
  static int cLike = -2;
  if (track.liked != cLike || f) {
    cLike = track.liked;
    drawHeart(290, Y_VOL, track.liked == 1);
  }
  forceBars = false;
}

static void metricRow(int i, float pct, const char* text, uint16_t col) {
  static int cPx[6];
  static uint16_t cCol[6];
  static char cTxt[6][40];
  int y = Y_MET + i * ROW_H;
  int px = barPx(pct, 140);
  if (px != cPx[i] || col != cCol[i] || rowForce) {
    cPx[i] = px;
    // градиент от приглушённого оттенка к полному цвету нагрузки
    drawBar(56, y + 4, 140, 9, px, mix(col, P_TRACK, 120), col, P_PANEL);
  }
  if (changed(cTxt[i], sizeof cTxt[i], text) | (col != cCol[i]) | rowForce) {
    drawText(202, y, 104, ROW_H, text, u8g2_font_6x13_t_cyrillic, pcOnline ? P_FG : P_DIM, P_PANEL);
  }
  cCol[i] = col;
}

static void drawMetrics() {
  const Metrics& m = metrics;
  rowForce = healMetrics;
  healMetrics = false;
  char t[40], a[12];
  auto col = [&](float p) { return pcOnline ? loadColor(p) : P_DIM; };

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
  metricRow(3, m.swap_pct, t, swapping && pcOnline ? P_RED : col(m.swap_pct));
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
  metricRow(5, psiPct, t, !pcOnline ? P_DIM : worst >= 15 ? P_RED : worst >= 5 ? P_YELLOW : P_GREEN);
}

// ---------------------------------------------------------------- меню
// Меню рисуется поверх экрана. Открывается двойным нажатием энкодера,
// вращение выбирает, короткое нажатие применяет, долгое — назад/закрывает.
// Главная страница — быстрые действия со светом и вход в список источников.
enum : uint8_t {
  MI_DESK = 0, MI_AMBIENT, MI_METRICS, MI_ALL,
  MI_NETWORK, MI_BOARD, MI_SOURCE, MI_CLOSE, MI_COUNT
};

static bool anyLightOn() {
  return lights.back.mode != LightMode::Off || lights.top.mode != LightMode::Off;
}

static bool topWhiteFull() {
  return lights.top.mode == LightMode::Color &&
         lights.top.r == 255 && lights.top.g == 255 && lights.top.b == 255 &&
         lights.top.brightness == 100;
}

static int menuCount() {
  if (menuPage == MenuPage::Sources) return sourceCount;
  if (menuPage == MenuPage::Main) return MI_COUNT;
  return 0;
}

static void menuLabel(int idx, char* out, size_t cap) {
  if (menuPage == MenuPage::Sources) {
    if (idx >= 0 && idx < sourceCount) snprintf(out, cap, "%s", sources[idx].label);
    else out[0] = 0;
    return;
  }
  switch (idx) {
    case MI_DESK: snprintf(out, cap, "Desk: %s", scene == Scene::Desk ? "выключить" : "включить"); break;
    case MI_AMBIENT: snprintf(out, cap, "Ambient: %s",
                              lights.back.mode == LightMode::Ambilight ? "выключить" : "включить"); break;
    case MI_METRICS: snprintf(out, cap, "Метрики"); break;
    case MI_ALL: snprintf(out, cap, "Весь свет: %s",
                          (scene == Scene::Desk || (scene != Scene::AllOff && anyLightOn()))
                              ? "выключить" : "включить"); break;
    case MI_NETWORK: snprintf(out, cap, "Сеть"); break;
    case MI_BOARD: snprintf(out, cap, "Плата"); break;
    case MI_SOURCE: snprintf(out, cap, "Источник музыки"); break;
    default: snprintf(out, cap, "Закрыть"); break;
  }
}

static const char* menuTitle() {
  switch (menuPage) {
    case MenuPage::Sources: return "Источник музыки";
    case MenuPage::Metrics: return "Метрики";
    case MenuPage::Network: return "Сеть";
    case MenuPage::Board: return "Плата";
    default: return "Меню";
  }
}

static void drawMenuPage(int X, int Y, int W, int H) {
  const int x = X + 16, w = W - 32;
  int y = Y + 42;
  if (menuPage == MenuPage::Metrics) {
    drawText(x, y, w, 24, "Скоро", u8g2_font_9x15_t_cyrillic, P_DIM, P_PANEL, 2);
    drawText(x, y + 30, w, 20, "Страница метрик появится позже",
             u8g2_font_6x13_t_cyrillic, P_DIM, P_PANEL, 2);
  } else if (menuPage == MenuPage::Network) {
    drawText(x, y, w, 24, "Скоро", u8g2_font_9x15_t_cyrillic, P_DIM, P_PANEL, 2);
    drawText(x, y + 30, w, 20, "График RX/TX появится позже",
             u8g2_font_6x13_t_cyrillic, P_DIM, P_PANEL, 2);
  } else {
    char buf[64];
    snprintf(buf, sizeof buf, "fw %s", FW_VERSION);
    drawText(x, y, w, 20, buf, u8g2_font_6x13_t_cyrillic, P_FG, P_PANEL);
    snprintf(buf, sizeof buf, "IP %s", WiFi.localIP().toString().c_str());
    drawText(x, y + 20, w, 20, buf, u8g2_font_6x13_t_cyrillic, P_FG, P_PANEL);
    snprintf(buf, sizeof buf, "heap %u KB", (unsigned)(ESP.getFreeHeap() / 1024));
    drawText(x, y + 40, w, 20, buf, u8g2_font_6x13_t_cyrillic, P_FG, P_PANEL);
    snprintf(buf, sizeof buf, "RSSI %d dBm", (int)WiFi.RSSI());
    drawText(x, y + 60, w, 20, buf, u8g2_font_6x13_t_cyrillic, P_FG, P_PANEL);
  }
}

static void drawMenu() {
  const int X = 12, Y = 24, W = 296, H = 192;
  const int rowY = Y + 34, rowH = 24, maxRows = 5;
  const bool listPage = menuPage == MenuPage::Main || menuPage == MenuPage::Sources;
  const int count = menuCount();

  tft.fillRoundRect(X, Y, W, H, 10, P_PANEL);
  tft.drawRoundRect(X, Y, W, H, 10, P_TRACK);
  drawText(X + 10, Y + 4, W - 20, 24, menuTitle(),
           u8g2_font_9x15_t_cyrillic, T_BLUE, P_PANEL, 2);

  if (!listPage) {
    drawMenuPage(X, Y, W, H);
  } else if (count <= 0) {
    drawText(X + 12, rowY + 36, W - 24, 24, "Нет источников",
             u8g2_font_9x15_t_cyrillic, P_DIM, P_PANEL, 2);
    drawText(X + 12, rowY + 64, W - 24, 20, "ПК не подключён?",
             u8g2_font_6x13_t_cyrillic, P_DIM, P_PANEL, 2);
  } else {
    if (menuSel < 0) menuSel = 0;
    if (menuSel >= count) menuSel = count - 1;
    if (menuTop > menuSel) menuTop = menuSel;
    if (menuSel >= menuTop + maxRows) menuTop = menuSel - maxRows + 1;
    if (menuTop < 0) menuTop = 0;
    if (menuTop > count - maxRows) menuTop = count - maxRows;
    if (menuTop < 0) menuTop = 0;

    for (int r = 0; r < maxRows; r++) {
      const int idx = menuTop + r;
      const int y = rowY + r * rowH;
      if (idx >= count) break;
      const bool sel = idx == menuSel;
      if (sel) tft.fillRoundRect(X + 8, y - 2, W - 16, rowH - 2, 6, P_BG);
      else tft.fillRect(X + 8, y - 2, W - 16, rowH - 2, P_PANEL);
      char label[64], row[80];
      menuLabel(idx, label, sizeof label);
      snprintf(row, sizeof row, "%s%s", sel ? "> " : "  ", label);
      drawText(X + 16, y, W - 32, rowH - 2, row,
               u8g2_font_9x15_t_cyrillic, sel ? P_FG : P_DIM,
               sel ? P_BG : P_PANEL);
    }
  }

  drawText(X + 10, Y + H - 24, W - 20, 20,
           listPage ? "крути · нажми · удержи" : "нажми: play/pause · удерж: назад",
           u8g2_font_6x13_t_cyrillic, P_DIM, P_PANEL, 2);
}

// Полностью перерисовать экран после закрытия меню или выхода из сна.
static void redrawAll() {
  mqTitle.dirty = mqArtist.dirty = true;
  forceBars = true;
  healLabels = healStatus = healPlayer = healMetrics = true;
  drawStatic();
  uint32_t now = millis();
  drawPlayer(now);
  drawStatus(now);
  drawMetrics();
}

// ---------------------------------------------------------------- протокол
static void sendError(uint8_t num, const char* forT, const char* msg) {
  char buf[160];
  snprintf(buf, sizeof buf, "{\"t\":\"error\",\"for\":\"%s\",\"msg\":\"%s\"}", forT, msg);
  ws.sendTXT(num, buf);
}

// Объявления из блока LED-лент и UI, нужные протоколу.
static const char* modeName(LightMode m);
static const char* sampleName(uint8_t s);
static const char* actionName(uint8_t a);
static void openMenu(uint32_t now);
static bool ambiShouldRun();
static void sendAmbiConfig();
static void sendAmbiDemand();
static void updateAmbiDemand();
static void saveAmbiConfig();
static void loadAmbiConfig();
#ifndef LEDS_REMOTE
static void handleAmbiUdp(uint32_t now);
#else
static void handleLtUdp(uint32_t now);
static void ledsSyncAll();
static void sendLedsInfo();
#endif
static void redrawAll();
static void drawMenu();
static void wakeBoard(uint32_t now, const char* why);
static void saveUiConfig();
static const char* applyConfig(JsonVariantConst d);
static void toggleAllLights(uint32_t now);
static void toggleTopWhite(uint32_t now);
static void commitLightChange(uint32_t now);
static void enterDesk(uint32_t now);
static void exitDesk(uint32_t now, bool restore);
static bool promptActive(uint32_t now);
static void restoreTopNow(uint32_t now);
static void clearRestorePrompt();
static const char* applyScene(JsonVariantConst d, uint32_t now);
static void setAmbient(bool on, uint32_t now);

// Что реально горит с учётом сцены и сна. Сцена не меняет `lights`, поэтому
// выход из desk/all_off всегда возвращает запрошенное пользователем состояние.
static LightCfg effectiveCfg(bool top) {
  LightCfg c = top ? lights.top : lights.back;
  if (scene == Scene::AllOff) {
    c.mode = LightMode::Off;
    return c;
  }
  if (scene == Scene::Desk) {
    if (top) {
      c.mode = LightMode::Color;
      c.r = c.g = c.b = 255;
      c.brightness = 100;
      c.speed = 50;
    } else {
      c.mode = LightMode::Off;
    }
    return c;
  }
  if (sleeping) c.mode = LightMode::Off;
  return c;
}

// Экранировать строку для JSON. Буфер dst должен быть вдвое больше исходной строки.
static size_t jsonEsc(char* dst, size_t cap, const char* src) {
  if (cap == 0) return 0;
  size_t j = 0;
  for (const unsigned char* p = (const unsigned char*)src; p && *p; p++) {
    const char* rep = nullptr;
    char tmp[8];
    if (*p == '"' || *p == '\\') {
      tmp[0] = '\\'; tmp[1] = (char)*p; tmp[2] = 0; rep = tmp;
    } else if (*p == '\n') rep = "\\n";
    else if (*p == '\r') rep = "\\r";
    else if (*p == '\t') rep = "\\t";
    else if (*p < 0x20) { snprintf(tmp, sizeof tmp, "\\u%04x", *p); rep = tmp; }
    if (rep) {
      size_t l = strlen(rep);
      if (j + l >= cap) break;
      memcpy(dst + j, rep, l);
      j += l;
    } else {
      if (j + 1 >= cap) break;
      dst[j++] = (char)*p;
    }
  }
  dst[j] = 0;
  return j;
}

static int findSource(const char* id) {
  if (!id || !*id) return -1;
  for (int i = 0; i < sourceCount; i++)
    if (!strcmp(sources[i].id, id)) return i;
  return -1;
}

static const char* sceneName(Scene s) {
  return s == Scene::Desk ? "desk" : s == Scene::AllOff ? "all_off" : "normal";
}

static size_t buildState(char* buf, size_t cap) {
  const LightCfg backOut = effectiveCfg(false);
  const LightCfg topOut = effectiveCfg(true);
  char bc[8], tc[8], sid[SOURCE_ID_LEN * 2], out[40], be[40], er[96];
  snprintf(bc, sizeof bc, "#%02x%02x%02x", backOut.r, backOut.g, backOut.b);
  snprintf(tc, sizeof tc, "#%02x%02x%02x", topOut.r, topOut.g, topOut.b);
  jsonEsc(sid, sizeof sid, sourceId);
  jsonEsc(out, sizeof out, ambiCfg.output);
  if (ambiBackend[0]) {
    char tmp[40];
    jsonEsc(tmp, sizeof tmp, ambiBackend);
    snprintf(be, sizeof be, "\"%s\"", tmp);
  } else {
    snprintf(be, sizeof be, "null");
  }
  if (ambiError[0]) {
    char tmp[80];
    jsonEsc(tmp, sizeof tmp, ambiError);
    snprintf(er, sizeof er, "\"%s\"", tmp);
  } else {
    snprintf(er, sizeof er, "null");
  }

  const bool ambiEnabled = backOut.mode == LightMode::Ambilight;
  bool ambiActive = ambiShouldRun();
  bool ambiStale = ambiActive &&
                   (!ambiFrameSeen || (uint32_t)(millis() - ambiLastFrameMs) > AMBI_STALE_MS);
#ifdef LEDS_REMOTE
  // На второй плате состояние ambilight знает она сама.
  if (ledsOnline) {
    ambiActive = ambiActive && ledsAmbiActive;
    ambiStale = ledsAmbiStale;
  } else {
    ambiActive = false;
    ambiStale = false;
  }
#endif

  char ledsJson[192];
#ifdef LEDS_REMOTE
  {
    const uint32_t age = ledsOnline ? (uint32_t)(millis() - ledsLastMs) : 0;
    snprintf(ledsJson, sizeof ledsJson,
             ",\"leds\":{\"online\":%s,\"ip\":\"%s\",\"back_mode\":\"%s\",\"top_mode\":\"%s\","
             "\"back_ma\":%d,\"top_ma\":%d,\"last_seq\":%u,\"age_ms\":%u,\"armed\":%s}",
             ledsOnline ? "true" : "false",
             ledsIpValid ? ledsIp.toString().c_str() : "",
             modeName(ledsBackMode), modeName(ledsTopMode),
             ledsOnline ? lastBackMa : 0, ledsOnline ? lastTopMa : 0,
             (unsigned)ledsLastSeq, (unsigned)age, ledsArmed ? "true" : "false");
  }
#else
  ledsJson[0] = 0;
#endif

  char prompt[96];
  const uint32_t nowMs = millis();
  if (promptActive(nowMs)) {
    snprintf(prompt, sizeof prompt,
             ",\"prompt\":{\"id\":\"restore_top\",\"text\":\"Вернуть верхнюю ленту?\",\"ms_left\":%u}",
             (unsigned)(restorePromptUntil - nowMs));
  } else {
    snprintf(prompt, sizeof prompt, ",\"prompt\":null");
  }

  return snprintf(buf, cap,
                  "{\"t\":\"state\",\"pc\":{\"online\":%s,\"idle\":%s},"
                  "\"sleeping\":%s,\"lcd_on\":%s,\"source\":\"%s\",\"fw\":\"%s\","
                  "\"scene\":\"%s\",\"config\":{\"sleep_after_s\":%d,\"lcd_brightness\":%d,"
                  "\"transition_ms\":%d,\"enc\":{"
                  "\"rotate\":\"%s\",\"hold_rotate\":\"%s\",\"click\":\"%s\","
                  "\"double_click\":\"%s\",\"triple_click\":\"%s\",\"long_press\":\"%s\","
                  "\"click_hold\":\"%s\",\"double_ms\":%u,\"triple_ms\":%u,\"long_ms\":%u,"
                  "\"click_hold_ms\":%u,\"click_hold_window_ms\":%u,\"volume_step\":%u,"
                  "\"volume_accel\":%s,\"invert_rotation\":%s},\"ambi\":{"
                  "\"enabled\":%s,\"auto\":%s,\"output\":\"%s\",\"sample\":\"%s\","
                  "\"bottom_pct\":%u,\"zones\":%u,\"reverse\":%s,\"fps\":%u,"
                  "\"smoothing_ms\":%u,\"gamma\":%u.%u,\"brightness\":%u,"
                  "\"black_off\":%s,\"max_width\":%u,\"preview\":%s,\"color_invert\":%s}},"
                  "\"lights\":{"
                  "\"back\":{\"mode\":\"%s\",\"color\":\"%s\",\"brightness\":%u,\"speed\":%u},"
                  "\"top\":{\"mode\":\"%s\",\"color\":\"%s\",\"brightness\":%u,\"speed\":%u}},"
                  "\"effective\":{\"back\":{\"mode\":\"%s\"},\"top\":{\"mode\":\"%s\"}},"
                  "\"ambi\":{\"enabled\":%s,\"active\":%s,\"capture\":%s,\"stale\":%s,"
                  "\"backend\":%s,\"fps\":%u,\"zones\":%u,\"error\":%s}%s,"
                  "\"power\":{\"back_ma\":%d,\"top_ma\":%d,\"total_ma\":%d,"
                  "\"budget_ma\":%d,\"limited\":%s}%s}",
                  pcOnline ? "true" : "false", pcIdle ? "true" : "false",
                  sleeping ? "true" : "false", sleeping ? "false" : "true", sid, FW_VERSION,
                  sceneName(scene), sleepAfterS, lcdBrightness, transitionMs,
                  actionName(encCfg.rotate), actionName(encCfg.holdRotate), actionName(encCfg.click),
                  actionName(encCfg.doubleClick), actionName(encCfg.tripleClick), actionName(encCfg.longPress),
                  actionName(encCfg.clickHold), (unsigned)encCfg.doubleMs, (unsigned)encCfg.tripleMs,
                  (unsigned)encCfg.longMs, (unsigned)encCfg.clickHoldMs,
                  (unsigned)encCfg.clickHoldWindowMs, (unsigned)encCfg.volumeStep,
                  encCfg.volumeAccel ? "true" : "false", encCfg.invertRotation ? "true" : "false",
                  ambiEnabled ? "true" : "false", ambiCfg.autoResume ? "true" : "false", out,
                  sampleName(ambiCfg.sample), (unsigned)ambiCfg.bottomPct,
                  (unsigned)ambiCfg.zones, ambiCfg.reverse ? "true" : "false",
                  (unsigned)ambiCfg.fps, (unsigned)ambiCfg.smoothingMs,
                  (unsigned)(ambiCfg.gammaX10 / 10), (unsigned)(ambiCfg.gammaX10 % 10),
                  (unsigned)ambiCfg.brightness, ambiCfg.blackOff ? "true" : "false",
                  (unsigned)ambiCfg.maxWidth, ambiCfg.preview ? "true" : "false",
                  ambiCfg.colorInvert ? "true" : "false",
                  modeName(backOut.mode), bc, (unsigned)backOut.brightness, (unsigned)backOut.speed,
                  modeName(topOut.mode), tc, (unsigned)topOut.brightness, (unsigned)topOut.speed,
                  modeName(backOut.mode), modeName(topOut.mode),
                  ambiEnabled ? "true" : "false", ambiActive ? "true" : "false",
                  (ambiActive && ambiCaptureOk) ? "true" : "false", ambiStale ? "true" : "false",
                  be, (unsigned)ambiCfg.fps, (unsigned)ambiCfg.zones, er, prompt,
                  lastBackMa, lastTopMa, lastBackMa + lastTopMa, POWER_BUDGET_MA,
                  lastLimited ? "true" : "false", ledsJson);
}

static void sendState(uint8_t num) {
  static char buf[2048];
  size_t n = buildState(buf, sizeof buf);
  if (n >= sizeof buf) n = sizeof buf - 1;
  ws.sendTXT(num, buf, n);
}

static size_t buildSources(char* buf, size_t cap) {
  size_t n = 0;
  char active[SOURCE_ID_LEN * 2];
  jsonEsc(active, sizeof active, sourceId);
  if (cap) n = snprintf(buf, cap, "{\"t\":\"sources\",\"active\":\"%s\",\"list\":[", active);
  if (n >= cap) return cap - 1;
  for (int i = 0; i < sourceCount; i++) {
    char id[SOURCE_ID_LEN * 2], label[SOURCE_LABEL_LEN * 2];
    jsonEsc(id, sizeof id, sources[i].id);
    jsonEsc(label, sizeof label, sources[i].label);
    if (n < cap) n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"label\":\"%s\"}",
                               i ? "," : "", id, label);
  }
  if (n < cap) n += snprintf(buf + n, cap - n, "]}");
  return n < cap ? n : cap - 1;
}

static void sendSources(uint8_t num) {
  static char buf[2048];
  size_t n = buildSources(buf, sizeof buf);
  ws.sendTXT(num, buf, n);
}

static void broadcastSources() {
  static char buf[2048];
  size_t n = buildSources(buf, sizeof buf);
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Web) ws.sendTXT(i, buf, n);
}

// Попросить агента переключиться на sourceId.
static void sendSourceSet() {
  if (!sourceId[0]) return;
  char id[SOURCE_ID_LEN * 2], buf[160];
  jsonEsc(id, sizeof id, sourceId);
  snprintf(buf, sizeof buf, "{\"t\":\"source.set\",\"player\":\"%s\"}", id);
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Agent) ws.sendTXT(i, buf);
}

static bool hasWebClient() {
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Web) return true;
  return false;
}

static void broadcastState() {
  static char buf[2048];
  size_t n = buildState(buf, sizeof buf);
  if (n >= sizeof buf) n = sizeof buf - 1;
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] != Role::None) ws.sendTXT(i, buf, n);
}

// Применить список MPRIS-плееров от агента. Выбранный источник хранится на
// плате: если он ещё существует, просим агента переключиться именно на него.
static void applySources(JsonVariantConst d) {
  sourceCount = 0;
  JsonArrayConst arr = d["list"].as<JsonArrayConst>();
  for (JsonVariantConst v : arr) {
    if (sourceCount >= MAX_SOURCES) break;
    const char* id = v["id"] | "";
    if (!*id) continue;
    copyStr(sources[sourceCount].id, sizeof sources[sourceCount].id, id);
    const char* label = v["label"] | "";
    copyStr(sources[sourceCount].label, sizeof sources[sourceCount].label, *label ? label : id);
    sourceCount++;
  }

  const char* active = d["active"] | "";
  int found = findSource(sourceId);
  if (found < 0) found = findSource(active);
  if (found < 0 && sourceCount > 0) found = 0;

  if (found >= 0) {
    sourceSel = found;
    if (strcmp(sourceId, sources[found].id)) {
      copyStr(sourceId, sizeof sourceId, sources[found].id);
      saveUiConfig();
    }
  }
  if (*sourceId && strcmp(active, sourceId)) sendSourceSet();

  if (menuOpen) drawMenu();
  broadcastSources();
  broadcastState();
}

// Выбрать источник по индексу (с экрана или из webui).
static void selectSource(int idx, uint32_t now) {
  if (idx < 0 || idx >= sourceCount) return;
  if (strcmp(sourceId, sources[idx].id)) {
    copyStr(sourceId, sizeof sourceId, sources[idx].id);
    sourceSel = idx;
    saveUiConfig();
    sendSourceSet();
    broadcastState();
    broadcastSources();
  } else {
    sourceSel = idx;
  }
  if (menuOpen && menuPage == MenuPage::Sources) {
    menuSel = idx;
    drawMenu();
  }
  lastActivityMs = now;
  if (sleeping) wakeBoard(now, "выбор источника");
}

// Реализация ниже, в блоке LED-лент.
static const char* applyLights(JsonVariantConst d);

static void relayToWeb(const char* payload, size_t length) {
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Web) ws.sendTXT(i, payload, length);
}


static void handleText(uint8_t num, const char* payload, size_t length, uint32_t now) {
  static JsonDocument doc;  // не аллоцируем и не фрагментируем кучу на каждое сообщение
  doc.clear();
  if (deserializeJson(doc, payload, length)) {
    sendError(num, "", "ожидался JSON-объект");
    return;
  }
  const char* t = doc["t"] | "";
  Msg type = msgType(t);

  if (roles[num] == Role::None) {  // первое сообщение обязано быть hello
#if DEBUG_LOG
    Serial.printf("msg t=%-10s dt=%u\n", t, (unsigned)(now - lastAgentMs));
#endif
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
    Serial.printf("клиент %u: %s (%s)\n", num, role, ws.remoteIP(num).toString().c_str());
    if (roles[num] == Role::Agent) {
      lastAgentMs = now;
      pcOnline = true;
      everOnline = true;
      lastActivityMs = now;
      if (sleeping) wakeBoard(now, "ПК подключился");
      // Новому агенту сразу говорим, что и как захватывать.
      ambiDemandActive = ambiShouldRun();
      ambiDemandKnown = true;
      sendAmbiConfig();
      sendAmbiDemand();
#ifdef LEDS_REMOTE
      // Если плата-лент уже найдена, агент сразу узнаёт её адрес для IK-кадров.
      if (!ledsIpValid) ledsSyncAll();
      sendLedsInfo();
#endif
    }
    broadcastState();
    if (roles[num] == Role::Web) sendSources(num);
    return;
  }

  if (roles[num] == Role::Agent) {  // любое сообщение агента это признак жизни ПК
    lastAgentMs = now;
    lastActivityMs = now;
    if (sleeping) wakeBoard(now, "ПК");
    if (!pcOnline) Serial.println("ПК онлайн");
    pcOnline = true;
    everOnline = true;
  }
  switch (type) {
    case Msg::Track:
      if (roles[num] == Role::Agent) {
        applyTrack(doc, track, now);
#if DEBUG_LOG
        Serial.printf("трек: %s - %s\n", track.artist, track.title);
#endif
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
      if (roles[num] == Role::Agent) {
        pcIdle = doc["idle"] | false;
        updateAmbiDemand();
        broadcastState();
      }
      break;
    case Msg::AmbiStatus:
      if (roles[num] == Role::Agent) {
        const bool ok = doc["ok"] | false;
        ambiCaptureOk = ok;
        const char* be = doc["backend"] | "";
        copyStr(ambiBackend, sizeof ambiBackend, be);
        const char* er = doc["error"] | "";
        copyStr(ambiError, sizeof ambiError, ok ? "" : (*er ? er : "capture_unavailable"));
        broadcastState();
      }
      break;
    case Msg::AmbiPreviewSet:
      if (roles[num] == Role::Web) {
        ambiCfg.preview = doc["on"] | false;
        saveAmbiConfig();
        broadcastState();
      }
      break;
    case Msg::Bye:
      if (roles[num] == Role::Agent) {
        pcOnline = false;
        pcIdle = false;
        Serial.println("агент попрощался: ПК оффлайн");
        broadcastState();
      }
      break;
    case Msg::LightsSet: {
      lastActivityMs = now;
      if (sleeping) wakeBoard(now, "lights.set");
      const char* err = applyLights(doc);
      if (err) sendError(num, t, err);
      break;
    }
    case Msg::SceneSet: {
      lastActivityMs = now;
      if (sleeping) wakeBoard(now, "scene.set");
      const char* err = applyScene(doc, now);
      if (err) sendError(num, t, err);
      break;
    }
    case Msg::ConfigSet: {
      lastActivityMs = now;
      if (sleeping) wakeBoard(now, "config.set");
      const char* err = applyConfig(doc);
      if (err) sendError(num, t, err);
      else {
#ifdef LEDS_REMOTE
        ledsSyncAll();   // transition_ms, ambi.config и т.п.
#endif
        broadcastState();
      }
      break;
    }
    case Msg::Sources:
      if (roles[num] == Role::Agent) {
        applySources(doc);
      }
      break;
    case Msg::SourceSet: {
      if (roles[num] != Role::Agent) {
        const char* player = doc["player"] | "";
        int idx = findSource(player);
        if (idx >= 0) selectSource(idx, now);
        else sendError(num, t, "нет такого источника, дождись списка от агента");
      }
      break;
    }
    case Msg::StateGet:
      sendState(num);
      if (roles[num] == Role::Web) sendSources(num);
      break;
    case Msg::Unsupported:
      sendError(num, t, "не реализовано в этой прошивке");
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
// Вращение, клики и удержания настраиваются через enc.config. Действия
// выполняются на плате; агенту уходят только play/pause, next/prev, громкость и лайк.
static const char* actionName(uint8_t a) {
  switch (a) {
    case A_VOLUME: return "volume";
    case A_NEXT_PREV: return "next_prev";
    case A_PLAY_PAUSE: return "play_pause";
    case A_LIKE: return "like";
    case A_MENU: return "menu";
    case A_DESK: return "desk_toggle";
    case A_AMBIENT: return "ambient_toggle";
    case A_ALL: return "all_lights_toggle";
    case A_TOP: return "top_white_toggle";
    default: return "none";
  }
}

static bool parseAction(const char* s, uint8_t& a) {
  for (uint8_t i = 0; i < A_COUNT; i++)
    if (!strcmp(s, actionName(i))) { a = i; return true; }
  return false;
}

static void sendInput(const char* action, int delta = 0) {
  char buf[96];
  if (delta) snprintf(buf, sizeof buf, "{\"t\":\"input\",\"action\":\"%s\",\"delta\":%d}", action, delta);
  else snprintf(buf, sizeof buf, "{\"t\":\"input\",\"action\":\"%s\"}", action);
  bool sent = false;
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Agent) { ws.sendTXT(i, buf); sent = true; }
#if DEBUG_LOG
  Serial.printf("энкодер: %s %d%s\n", action, delta, sent ? "" : " (агент не подключён)");
#else
  (void)sent;
#endif
}

static void execAction(uint8_t a, uint32_t now) {
  switch (a) {
    case A_PLAY_PAUSE: sendInput("play_pause"); break;
    case A_LIKE: sendInput("like"); break;
    case A_MENU: openMenu(now); break;
    case A_DESK:
      if (scene == Scene::Desk) exitDesk(now, true);
      else enterDesk(now);
      break;
    case A_AMBIENT:
      // Из desk ambient всегда включает заднюю и выключает верхнюю с подсказкой.
      setAmbient(scene == Scene::Desk || lights.back.mode != LightMode::Ambilight, now);
      break;
    case A_ALL: toggleAllLights(now); break;
    case A_TOP: toggleTopWhite(now); break;
    default: break;  // volume/next_prev — только для вращения, none — ничего
  }
}

static void openMenu(uint32_t now) {
  menuOpen = true;
  menuPage = MenuPage::Main;
  menuSel = 0;
  menuTop = 0;
  wakeBoard(now, "меню");
  drawMenu();
}

static void closeMenu(uint32_t now, bool applySource) {
  if (!menuOpen) return;
  const bool wasSources = menuPage == MenuPage::Sources;
  menuOpen = false;
  if (applySource && wasSources) selectSource(menuSel, now);
  redrawAll();
}

static void menuBack(uint32_t now) {
  if (!menuOpen) return;
  lastActivityMs = now;
  if (menuPage != MenuPage::Main) {
    const MenuPage was = menuPage;
    menuPage = MenuPage::Main;
    menuSel = was == MenuPage::Sources ? MI_SOURCE
            : was == MenuPage::Metrics ? MI_METRICS
            : was == MenuPage::Network ? MI_NETWORK : MI_BOARD;
    menuTop = 0;
    drawMenu();
    return;
  }
  closeMenu(now, false);
}

static void menuActivate(int idx, uint32_t now) {
  if (!menuOpen) return;
  lastActivityMs = now;
  if (menuPage == MenuPage::Sources) {
    if (idx >= 0 && idx < sourceCount) closeMenu(now, true);
    return;
  }
  if (menuPage != MenuPage::Main) {
    // На страницах метрик/сети/платы короткое нажатие — play/pause.
    sendInput("play_pause");
    return;
  }
  switch (idx) {
    case MI_DESK:
      if (scene == Scene::Desk) exitDesk(now, true);
      else enterDesk(now);
      closeMenu(now, false);
      break;
    case MI_AMBIENT:
      execAction(A_AMBIENT, now);
      closeMenu(now, false);
      break;
    case MI_METRICS:
      menuPage = MenuPage::Metrics;
      menuSel = 0;
      menuTop = 0;
      drawMenu();
      break;
    case MI_ALL:
      toggleAllLights(now);
      closeMenu(now, false);
      break;
    case MI_NETWORK:
      menuPage = MenuPage::Network;
      menuSel = 0;
      menuTop = 0;
      drawMenu();
      break;
    case MI_BOARD:
      menuPage = MenuPage::Board;
      menuSel = 0;
      menuTop = 0;
      drawMenu();
      break;
    case MI_SOURCE:
      menuPage = MenuPage::Sources;
      menuSel = sourceSel;
      if (menuSel < 0 || menuSel >= sourceCount) menuSel = 0;
      menuTop = 0;
      drawMenu();
      break;
    default:
      closeMenu(now, false);
      break;
  }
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
  static bool pressed = false, raw = false, rotated = false, consumed = false;
  static bool chainArmed = false, repeatPress = false;
  static uint32_t rawSince = 0, pressedAt = 0, chainDeadline = 0;
  static uint8_t clicks = 0;

  // Если подсказка истекла — закрываем.
  if (restoreTopValid && !promptActive(now)) restoreTopValid = false;

  bool menu = menuOpen;
  const bool hasDouble = encCfg.doubleClick != A_NONE;
  const bool hasTriple = encCfg.tripleClick != A_NONE;
  // Окно между кликами. Меньшее из двух настроек: так одиночный/двойной
  // срабатывают быстро, а тройной успевает, если кликать в обычном темпе.
  const uint32_t clickWindow = encCfg.doubleMs < encCfg.tripleMs ? encCfg.doubleMs : encCfg.tripleMs;
  const uint32_t firstWindow = (hasDouble || hasTriple) ? clickWindow : 0;

  const auto fire = [&](uint8_t n, uint32_t t) {
    if (n == 1) execAction(encCfg.click, t);
    else if (n == 2 && hasDouble) execAction(encCfg.doubleClick, t);
    else if (n >= 3 && hasTriple) execAction(encCfg.tripleClick, t);
  };
  const auto dropChain = [&]() {
    clicks = 0;
    chainArmed = false;
    repeatPress = false;
    consumed = false;
  };

  // Отпущенная серия кликов дождалась окна — исполняем ровно одно действие.
  if (!pressed && chainArmed && (int32_t)(now - chainDeadline) >= 0) {
    if (clicks == 1) fire(1, now);
    else if (clicks == 2) fire(2, now);
    dropChain();
    menu = menuOpen;
  }

  // кнопка с антидребезгом (SW замыкается на землю: LOW = нажата)
  const bool r = digitalRead(ENC_SW) == LOW;
  if (r != raw) { raw = r; rawSince = now; }
  if (raw != pressed && now - rawSince >= ENC_DEBOUNCE_MS) {
    pressed = raw;
    if (pressed) {
      pressedAt = now;
      rotated = false;
      consumed = false;
      wakeBoard(now, "энкодер");

      if (menu) {
        // В меню короткое нажатие применяет пункт на отпускании, долгое — назад.
        repeatPress = false;
      } else if (promptActive(now)) {
        // Короткое нажатие по подсказке возвращает верхнюю сразу.
        consumed = true;
        restoreTopNow(now);
        clicks = 0;
        chainArmed = false;
      } else if (chainArmed && (int32_t)(now - chainDeadline) < 0) {
        // Продолжение серии: второй или третий клик.
        chainArmed = false;
        repeatPress = true;
        if (clicks == 1) {
          // Второе нажатие: отпустим быстро — двойной клик, задержим — click+hold.
          clicks = 2;
        } else {
          clicks = 3;
          fire(3, now);
          consumed = true;
          clicks = 0;
          repeatPress = false;
        }
      } else {
        // Свежее нажатие — единственное, которое может стать долгим.
        clicks = 1;
        chainArmed = false;
        repeatPress = false;
        if (!hasDouble && !hasTriple) {
          execAction(encCfg.click, now);
          consumed = true;
          clicks = 0;
        }
      }
    } else {
      // Отпускание: в меню применяем пункт, вне меню — закрываем клик.
      if (menu) {
        if (!consumed && !rotated) menuActivate(menuSel, now);
        dropChain();
      } else if (rotated || consumed) {
        dropChain();
      } else if (clicks == 1) {
        if (firstWindow > 0) {
          chainArmed = true;
          chainDeadline = now + firstWindow;
        } else {
          dropChain();
        }
      } else if (clicks == 2) {
        if (hasTriple) {
          chainArmed = true;
          chainDeadline = now + clickWindow;
        } else {
          fire(2, now);
          dropChain();
        }
      } else {
        dropChain();
      }
    }
  }

  // Удержание (на нажатии, не на отпускании). Долгое нажатие бывает только
  // у первого нажатия серии, поэтому двойной клик никогда не включает режим.
  if (pressed) {
    if (menu) {
      if (!consumed && !rotated && now - pressedAt >= encCfg.longMs) {
        consumed = true;
        menuBack(now);
      }
    } else if (!consumed && !rotated) {
      if (repeatPress) {
        if (clicks == 2 && now - pressedAt >= encCfg.clickHoldMs) {
          consumed = true;
          clicks = 0;
          execAction(encCfg.clickHold, now);
        }
      } else if (clicks == 1 && now - pressedAt >= encCfg.longMs) {
        consumed = true;
        clicks = 0;
        execAction(encCfg.longPress, now);
      }
    }
  }

  // вращение: считаем целые щелчки, дребезг между отсчётами сам сокращается
  int64_t c = enc.getCount();
  int d = (int)((c - lastCount) / ENC_STEPS);
  if (d != 0) {
    lastCount += (int64_t)d * ENC_STEPS;
    if (encCfg.invertRotation) d = -d;
    wakeBoard(now, "энкодер");
    if (menuOpen) {
      const int count = menuCount();
      if (count > 0) {
        menuSel = (menuSel + d) % count;
        if (menuSel < 0) menuSel += count;
        drawMenu();
      }
      return;
    }
    // Вне меню вращение отменяет отложенный клик и закрывает подсказку.
    dropChain();
    if (promptActive(now)) restoreTopValid = false;
    const int n = d < 0 ? -d : d;
    if (pressed) {
      rotated = true;
      if (encCfg.holdRotate == A_NEXT_PREV) {
        for (int i = 0; i < n && i < 5; i++) sendInput(d > 0 ? "next" : "prev");
      }
    } else if (encCfg.rotate == A_VOLUME) {
      static uint32_t lastClickMs = 0;
      const uint32_t per = encCfg.volumeAccel ? (now - lastClickMs) / n : 9999;
      lastClickMs = now;
      int mult = !encCfg.volumeAccel ? 1
               : per >= ENC_ACCEL_T1_MS ? 1
               : per >= ENC_ACCEL_T2_MS ? 2
               : per >= ENC_ACCEL_T3_MS ? 3 : 5;
      int delta = n * mult * encCfg.volumeStep;
      if (delta > ENC_VOL_MAX_JUMP) delta = ENC_VOL_MAX_JUMP;
      sendInput("vol_delta", d > 0 ? delta : -delta);
    } else if (encCfg.rotate == A_NEXT_PREV) {
      for (int i = 0; i < n && i < 5; i++) sendInput(d > 0 ? "next" : "prev");
    }
  }
}

// ---------------------------------------------------------------- LED-ленты
// Управление: webui/agent присылает lights.set. Режимы:
//   off, color, rainbow, chase, breathe, desk.
// Мощность считается по реальным цветам каждого кадра и режется под бюджет БП.
// Если включён desk, эта лента получает приоритет, вторая получает остаток.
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

static bool parseMode(const char* s, LightMode& m) {
  if (!s) return false;
  if (!strcmp(s, "off")) m = LightMode::Off;
  else if (!strcmp(s, "color")) m = LightMode::Color;
  else if (!strcmp(s, "rainbow")) m = LightMode::Rainbow;
  else if (!strcmp(s, "chase")) m = LightMode::Chase;
  else if (!strcmp(s, "breathe")) m = LightMode::Breathe;
  else if (!strcmp(s, "desk")) m = LightMode::Desk;
  else if (!strcmp(s, "ambilight")) m = LightMode::Ambilight;
  else return false;
  return true;
}

static bool parseColor(const char* s, uint8_t& r, uint8_t& g, uint8_t& b) {
  if (!s) return false;
  if (!strcmp(s, "red")) { r = 255; g = 0; b = 0; return true; }
  if (!strcmp(s, "green")) { r = 0; g = 255; b = 0; return true; }
  if (!strcmp(s, "blue")) { r = 0; g = 0; b = 255; return true; }
  if (!strcmp(s, "white")) { r = 255; g = 255; b = 255; return true; }
  if (*s == '#') s++;
  if (strlen(s) != 6) return false;
  unsigned int rr, gg, bb;
  if (sscanf(s, "%2x%2x%2x", &rr, &gg, &bb) != 3) return false;
  r = (uint8_t)rr; g = (uint8_t)gg; b = (uint8_t)bb;
  return true;
}

static bool isAnimated(LightMode m) {
  return m == LightMode::Rainbow || m == LightMode::Chase || m == LightMode::Breathe ||
         m == LightMode::Ambilight;
}

static uint8_t scale8(uint8_t v, uint8_t k) {
  return (uint16_t)v * k / 255;
}

// HSV (hue 0..65535, s=v=255) -> RGB без гаммы: яркость потом масштабирует сама лента.
static void hueToRgb(uint16_t hue, uint8_t &r, uint8_t &g, uint8_t &b) {
  const uint8_t h = hue >> 8;
  const uint8_t region = h / 43;           // 6 секторов по 43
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

// Заполнить кадр цветами и вернуть расчётный ток в мА (без ограничения).

// Гамма-таблица: sRGB 0..255 -> линейное 0..255. Пересчитываем только при смене gamma.
static void ambiBuildGamma() {
  if (ambiGammaLutX10 == ambiCfg.gammaX10) return;
  const float g = ambiCfg.gammaX10 / 10.0f;
  for (int i = 0; i < 256; i++)
    ambiGammaLut[i] = (uint8_t)(powf(i / 255.0f, g) * 255.0f + 0.5f);
  ambiGammaLutX10 = ambiCfg.gammaX10;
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

// Сгладить линейные значения к последнему кадру. Вызывается на каждом рендере,
// поэтому лента продолжает плавно гаснуть, даже если кадры перестали приходить.
static void ambiStep(uint32_t now) {
  if (!ambiLastMathMs) ambiLastMathMs = now;
  float dt = (float)(now - ambiLastMathMs);
  ambiLastMathMs = now;
  if (dt < 0) dt = 0;
  if (dt > 100) dt = 100;

  const bool stale = !ambiFrameSeen || (uint32_t)(now - ambiLastFrameMs) > AMBI_STALE_MS;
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
        const uint8_t f8 = (uint8_t)(40 + f * 215);  // не гаснет полностью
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

#ifndef LEDS_REMOTE
// Залить кадр в ленту с коэффициентом ограничения мощности.
static void showStrip(Adafruit_NeoPixel& strip, int count, const Rgb* px, float k) {
  if (k > 1) k = 1;
  if (k < 0) k = 0;
  for (int i = 0; i < count; i++) {
    strip.setPixelColor(i, strip.Color((uint8_t)(px[i].r * k), (uint8_t)(px[i].g * k),
                                       (uint8_t)(px[i].b * k)));
  }
  strip.show();
  // Второй кадр после паузы-сброса: чинит одиночный битый бит на длинной
  // линии (иначе один диод/хвост залипает случайным цветом).
  strip.show();
}
#endif

// Смешать показанный кадр с целевым. Возвращает true, пока переход не завершён.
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

// Отрисовать обе ленты. Анимации и переходы перерисовываются ~30 раз в секунду,
// статика — по изменению.
#ifndef LEDS_REMOTE
static void renderLights(uint32_t now) {
  LightCfg backEff = effectiveCfg(false), topEff = effectiveCfg(true);
  const bool animated = isAnimated(backEff.mode) || isAnimated(topEff.mode) || backFade || topFade;
  if (!lightsDirty && (!animated || now - lastLightMs < LIGHT_FRAME_MS)) return;
  lightsDirty = false;
  lastLightMs = now;

  static Rgb backPix[LED_BACK_COUNT];
  static Rgb topPix[LED_TOP_COUNT];
  fillStrip(LED_BACK_COUNT, backEff, now, backPix);
  fillStrip(LED_TOP_COUNT, topEff, now, topPix);

  // Переход запускается только при смене режима: так включение и выключение
  // плавные, а кадры ambilight не получают лишнего запаздывания.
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
    // Приоритет: desk (3) -> ambilight (2) -> остальные режимы (1).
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
#else
static void renderLights(uint32_t) {
  // Кадры рисует вторая плата. Флаг снимаем: иначе loop каждый тик считает,
  // что свет изменился, и заливает webui состоянием — отсюда рывки и мерцание.
  lightsDirty = false;
}
#endif

// Применить lights.set. Возвращает nullptr или текст ошибки.
// Меняет только запрошенное состояние `lights`; сцена (desk/all_off) — оверлей.
static const char* applyLights(JsonVariantConst d) {
  const char* strip = d["strip"] | "";
  const bool isTop = !strcmp(strip, "top") || !strcmp(strip, "white") || !strcmp(strip, "21");
  LightCfg* c = nullptr;
  if (!strcmp(strip, "back") || !strcmp(strip, "rainbow") || !strcmp(strip, "47")) c = &lights.back;
  else if (isTop) c = &lights.top;
  else return "strip: back (47, 49 диодов) или top (21, 43 диода)";

  const uint32_t now = millis();

  // Сначала проверяем всё, чтобы не поменять сцену при битом запросе.
  JsonVariantConst mv = d["mode"];
  const bool hasMode = !mv.isNull();
  LightMode m = c->mode;
  if (hasMode) {
    if (!mv.is<const char*>()) return "mode: строка";
    if (!parseMode(mv.as<const char*>(), m)) return "mode: off/color/rainbow/chase/breathe/desk/ambilight";
    if (m == LightMode::Ambilight && isTop) return "ambilight: только задняя лента";
    if (m == LightMode::Desk) {
      if (isTop) {  // desk — глобальная сцена
        enterDesk(now);
        return nullptr;
      }
      m = LightMode::Off;      // desk для задней устарел: считаем как выключение
    }
  }

  JsonVariantConst cv = d["color"];
  uint8_t nr = 0, ng = 0, nb = 0;
  const bool hasColor = !cv.isNull();
  if (hasColor) {
    if (!cv.is<const char*>()) return "color: red/green/blue/white или #rrggbb";
    if (!parseColor(cv.as<const char*>(), nr, ng, nb)) return "color: red/green/blue/white или #rrggbb";
  }

  JsonVariantConst bv = d["brightness"];
  int newBrightness = -1;
  if (!bv.isNull()) {
    if (!bv.is<int>()) return "brightness: 0..100";
    newBrightness = constrain((int)bv.as<int>(), 0, 100);
  }

  JsonVariantConst sv = d["speed"];
  int newSpeed = -1;
  if (!sv.isNull()) {
    if (!sv.is<int>()) return "speed: 0..100";
    newSpeed = constrain((int)sv.as<int>(), 0, 100);
  }

  if (!hasMode && !hasColor && newBrightness < 0 && newSpeed < 0) return nullptr;

  clearRestorePrompt();
  if (scene == Scene::AllOff) {
    scene = Scene::Normal;
  } else if (scene == Scene::Desk) {
    if (isTop) {
      // Меняем верхнюю — desk просто выключается, подсказка не нужна.
      deskTopValid = false;
      scene = Scene::Normal;
      // Если верхняя была выключена, а пользователь крутит цвет/яркость — включаем её.
      if (!hasMode && lights.top.mode == LightMode::Off) lights.top.mode = LightMode::Color;
    } else {
      // Меняем заднюю — верхняя гаснет, предлагаем вернуть.
      exitDesk(now, false);
    }
  }

  bool restoredAmbi = false;
  if (!isTop && hasMode) {
    if (m == LightMode::Ambilight) {
      if (lights.back.mode != LightMode::Ambilight) {
        ambiPrev = lights.back;
        ambiPrevValid = true;
      }
    } else if (lights.back.mode == LightMode::Ambilight) {
      // Выключение ambient возвращает заднюю к состоянию до него.
      if (m == LightMode::Off && ambiPrevValid) {
        lights.back = ambiPrev;
        restoredAmbi = true;
      }
      ambiPrevValid = false;
    }
  }

  if (hasMode && !restoredAmbi) c->mode = m;
  if (hasColor) { c->r = nr; c->g = ng; c->b = nb; }
  if (newBrightness >= 0) c->brightness = (uint8_t)newBrightness;
  if (newSpeed >= 0) c->speed = (uint8_t)newSpeed;

  commitLightChange(now);
  return nullptr;
}

#ifdef LEDS_REMOTE
// ---------------------------------------------------------------- LC/LT: вторая плата
// Формат LC: 'L''C', версия, тип, payload (docs/tz/protocol.md, 8.3).
static void sendLc(const uint8_t* buf, size_t len) {
  if (WiFi.status() != WL_CONNECTED) return;
  IPAddress dst = ledsIpValid ? ledsIp : IPAddress(255, 255, 255, 255);
  ledsUdp.beginPacket(dst, LED_CMD_PORT);
  ledsUdp.write(buf, len);
  ledsUdp.endPacket();
}

static void sendLcMode(bool top, const LightCfg& c) {
  const uint8_t b[11] = {'L', 'C', 1, 1, (uint8_t)(top ? 1 : 0), (uint8_t)c.mode,
                         c.r, c.g, c.b, c.brightness, c.speed};
  sendLc(b, sizeof b);
}

static void sendLcScene() {
  const uint8_t b[5] = {'L', 'C', 1, 2, (uint8_t)scene};
  sendLc(b, sizeof b);
}

static void sendLcAmbi() {
  uint8_t b[17];
  b[0] = 'L'; b[1] = 'C'; b[2] = 1; b[3] = 3;
  b[4] = ambiCfg.fps;
  b[5] = ambiCfg.smoothingMs & 0xFF; b[6] = ambiCfg.smoothingMs >> 8;
  b[7] = ambiCfg.gammaX10;
  b[8] = ambiCfg.brightness;
  b[9] = ambiCfg.blackOff ? 1 : 0;
  b[10] = ambiCfg.zones;
  b[11] = ambiCfg.reverse ? 1 : 0;
  b[12] = ambiCfg.maxWidth & 0xFF; b[13] = ambiCfg.maxWidth >> 8;
  b[14] = transitionMs & 0xFF; b[15] = transitionMs >> 8;
  b[16] = ambiCfg.colorInvert ? 1 : 0;
  sendLc(b, sizeof b);
}

static void sendLedsInfo() {
  if (!ledsIpValid) return;
  char ip[20];
  snprintf(ip, sizeof ip, "%s", ledsIp.toString().c_str());
  char buf[128];
  int n = snprintf(buf, sizeof buf,
                   "{\"t\":\"leds\",\"ip\":\"%s\",\"online\":%s}", ip,
                   ledsOnline ? "true" : "false");
  if (n <= 0) return;
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Agent) ws.sendTXT(i, buf, (size_t)n);
}

// Полная синхронизация: режимы, сцена, настройки ambi, ping.
// Шлём при каждом изменении и раз в 2 с как keepalive/догон после ребута.
// Сон кеши: плата-лент гасит выходы, не теряя запрошенное состояние.
static void sendLcSleep() {
  const uint8_t b[5] = {'L', 'C', 1, 5, (uint8_t)(sleeping ? 1 : 0)};
  sendLc(b, sizeof b);
}

static void ledsSyncAll() {
  sendLcMode(false, lights.back);
  sendLcMode(true, lights.top);
  sendLcScene();
  sendLcSleep();
  sendLcAmbi();
  const uint8_t ping[4] = {'L', 'C', 1, 4};
  sendLc(ping, sizeof ping);
  ledsLastSyncMs = millis();
}
#endif

// Зафиксировать быстрое действие из меню: перерисовать ленты и сохранить в NVS.
static void commitLightChange(uint32_t now) {
  lightsDirty = true;
  lightsSavePending = true;
  lightsSaveAt = millis();
  lastActivityMs = now;
  updateAmbiDemand();
#ifdef LEDS_REMOTE
  ledsSyncAll();
#endif
  if (sleeping) wakeBoard(now, "свет");
}

// ---------------------------------------------------------------- сцены
static bool promptActive(uint32_t now) {
  return restoreTopValid && (int32_t)(restorePromptUntil - now) > 0;
}

static void clearRestorePrompt() {
  restoreTopValid = false;
}

// Desk: верхняя белым на 100%, задняя гаснет. `lights` не трогаем — это оверлей.
static void enterDesk(uint32_t now) {
  if (scene == Scene::Desk) return;
  clearRestorePrompt();
  deskPrevScene = scene;
  deskTopValid = scene == Scene::Normal && lights.top.mode != LightMode::Off;
  if (deskTopValid) deskTopSnapshot = lights.top;
  scene = Scene::Desk;
  commitLightChange(now);
}

// Выйти из desk. restore=true — вернуть сцену и запрошенное состояние как было;
// false — оставить верхнюю выключенной и показать подсказку «Вернуть верхнюю?».
static void exitDesk(uint32_t now, bool restore) {
  if (scene != Scene::Desk) return;
  if (restore) {
    scene = deskPrevScene;
    deskPrevScene = Scene::Normal;
    deskTopValid = false;
    restoreTopValid = false;
  } else {
    if (deskTopValid) {
      restoreTopSnapshot = deskTopSnapshot;
      restoreTopValid = true;
      restorePromptUntil = now + 3000;
    }
    deskTopValid = false;
    deskPrevScene = Scene::Normal;
    lights.top.mode = LightMode::Off;
    scene = Scene::Normal;
  }
  commitLightChange(now);
}

static void restoreTopNow(uint32_t now) {
  if (!restoreTopValid) return;
  lights.top = restoreTopSnapshot;
  restoreTopValid = false;
  commitLightChange(now);
}

// Ambient — это режим задней ленты. Выключение возвращает заднюю к состоянию
// до включения, верхнюю не трогает.
static void setAmbient(bool on, uint32_t now) {
  if (on) {
    if (scene == Scene::Desk) {
      exitDesk(now, false);   // верхняя гаснет, появится подсказка
    } else {
      clearRestorePrompt();
      if (scene == Scene::AllOff) scene = Scene::Normal;
    }
    if (lights.back.mode == LightMode::Ambilight) {
      commitLightChange(now);
      return;
    }
    ambiPrev = lights.back;
    ambiPrevValid = true;
    lights.back.mode = LightMode::Ambilight;
  } else {
    if (lights.back.mode != LightMode::Ambilight) {
      commitLightChange(now);
      return;
    }
    if (ambiPrevValid) lights.back = ambiPrev;
    else lights.back.mode = LightMode::Off;
    ambiPrevValid = false;
  }
  commitLightChange(now);
}

static const char* applyScene(JsonVariantConst d, uint32_t now) {
  const char* name = d["name"] | "";
  const bool on = d["on"] | false;

  if (!strcmp(name, "desk")) {
    if (on) enterDesk(now);
    else exitDesk(now, true);
    return nullptr;
  }

  if (!strcmp(name, "ambient")) {
    setAmbient(on, now);
    return nullptr;
  }

  if (!strcmp(name, "all")) {
    if (on) {
      if (scene == Scene::AllOff) {
        scene = allOffPrevScene;
        commitLightChange(now);
      }
    } else if (scene != Scene::AllOff) {
      allOffPrevScene = scene;
      scene = Scene::AllOff;
      restoreTopValid = false;
      commitLightChange(now);
    }
    return nullptr;
  }

  if (!strcmp(name, "restore_top")) {
    restoreTopNow(now);
    return nullptr;
  }

  return "scene.name: desk/ambient/all/restore_top";
}

// «Весь свет»: оверлей all_off поверх запрошенного состояния.
static void toggleAllLights(uint32_t now) {
  if (scene == Scene::AllOff) {
    scene = allOffPrevScene;
  } else {
    allOffPrevScene = scene;
    scene = Scene::AllOff;
    restoreTopValid = false;
  }
  commitLightChange(now);
}

// Верхняя лента: белый на 100% или выключить.
static void toggleTopWhite(uint32_t now) {
  const bool wasDesk = scene == Scene::Desk;
  if (wasDesk) {
    // Действие меняет верхнюю — desk просто выключается, подсказка не нужна.
    deskTopValid = false;
    scene = Scene::Normal;
  } else if (scene == Scene::AllOff) {
    scene = Scene::Normal;
  }
  if (wasDesk || topWhiteFull()) {
    lights.top.mode = LightMode::Off;
  } else {
    lights.top.mode = LightMode::Color;
    lights.top.r = lights.top.g = lights.top.b = 255;
    lights.top.brightness = 100;
  }
  clearRestorePrompt();
  commitLightChange(now);
}

static bool loadLights() {
  if (!lightPrefs.begin("lights2", true)) return false;
  const uint8_t bm = lightPrefs.getUChar("bm", (uint8_t)LightMode::Rainbow);
  if (bm > (uint8_t)LightMode::Ambilight) {
    lightPrefs.end();
    return false;
  }
  lights.back.mode = (LightMode)bm;
  lights.back.r = lightPrefs.getUChar("br", 255);
  lights.back.g = lightPrefs.getUChar("bg", 255);
  lights.back.b = lightPrefs.getUChar("bb", 255);
  lights.back.brightness = lightPrefs.getUChar("bl", 60);
  lights.back.speed = lightPrefs.getUChar("bs", 50);

  const uint8_t tm = lightPrefs.getUChar("tm", (uint8_t)LightMode::Color);
  lights.top.mode = tm == (uint8_t)LightMode::Desk
                      ? LightMode::Off
                      : (LightMode)(tm < (uint8_t)LightMode::Desk ? tm : (uint8_t)LightMode::Color);
  lights.top.r = lightPrefs.getUChar("tr", 255);
  lights.top.g = lightPrefs.getUChar("tg", 255);
  lights.top.b = lightPrefs.getUChar("tb", 255);
  lights.top.brightness = lightPrefs.getUChar("tl", 100);
  lights.top.speed = lightPrefs.getUChar("ts", 50);
  lightPrefs.end();
  return true;
}

static void saveLights() {
  if (!lightPrefs.begin("lights2", false)) return;
  lightPrefs.putUChar("bm", (uint8_t)lights.back.mode);
  lightPrefs.putUChar("br", lights.back.r);
  lightPrefs.putUChar("bg", lights.back.g);
  lightPrefs.putUChar("bb", lights.back.b);
  lightPrefs.putUChar("bl", lights.back.brightness);
  lightPrefs.putUChar("bs", lights.back.speed);
  // Desk — сцена в RAM, без снимка после перезагрузки она не имеет смысла.
  lightPrefs.putUChar("tm", lights.top.mode == LightMode::Desk
                              ? (uint8_t)LightMode::Off : (uint8_t)lights.top.mode);
  lightPrefs.putUChar("tr", lights.top.r);
  lightPrefs.putUChar("tg", lights.top.g);
  lightPrefs.putUChar("tb", lights.top.b);
  lightPrefs.putUChar("tl", lights.top.brightness);
  lightPrefs.putUChar("ts", lights.top.speed);
  lightPrefs.end();
}

// ---------------------------------------------------------------- ambilight
static const char* sampleName(uint8_t s) {
  return s == 0 ? "stripes" : s == 2 ? "average" : "bottom";
}

static void sendToAgents(const char* payload, size_t length) {
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Agent) ws.sendTXT(i, payload, length);
}

// Нужен ли сейчас захват: режим включён, ПК онлайн, не в простое и плата не спит.
static bool ambiShouldRun() {
  return scene == Scene::Normal && lights.back.mode == LightMode::Ambilight &&
         !sleeping && pcOnline && !pcIdle;
}

static void sendAmbiConfig() {
  char out[24];
  jsonEsc(out, sizeof out, ambiCfg.output);
  char buf[320];
  int n = snprintf(buf, sizeof buf,
                   "{\"t\":\"ambi.config\",\"config\":{\"output\":\"%s\",\"sample\":\"%s\","
                   "\"bottom_pct\":%u,\"zones\":%u,\"reverse\":%s,\"fps\":%u,\"max_width\":%u}}",
                   out, sampleName(ambiCfg.sample), (unsigned)ambiCfg.bottomPct,
                   (unsigned)ambiCfg.zones, ambiCfg.reverse ? "true" : "false",
                   (unsigned)ambiCfg.fps, (unsigned)ambiCfg.maxWidth);
  if (n > 0) sendToAgents(buf, (size_t)n);
}

static void sendAmbiDemand() {
  char buf[160];
  int n = snprintf(buf, sizeof buf,
                   "{\"t\":\"ambi\",\"on\":%s,\"fps\":%u,\"left\":{\"zones\":%u},\"right\":{\"zones\":0}}",
                   ambiDemandActive ? "true" : "false", (unsigned)ambiCfg.fps,
                   (unsigned)ambiCfg.zones);
  if (n > 0) sendToAgents(buf, (size_t)n);
}

static void updateAmbiDemand() {
  const bool want = ambiShouldRun();
  if (ambiDemandKnown && want == ambiDemandActive) return;
  ambiDemandKnown = true;
  ambiDemandActive = want;
  sendAmbiDemand();
  if (!want) {
    // Захват остановлен: следующий рендер начнёт плавно гасить ленту.
    ambiLastFrameMs = millis() - AMBI_STALE_MS;
    ambiFrameSeen = true;
  }
}

static void loadAmbiConfig() {
  if (!uiPrefs.begin("ui", true)) return;
  ambiCfg.autoResume = uiPrefs.getBool("a_auto", true);
  ambiCfg.sample = uiPrefs.getUChar("a_sample", 1);
  if (ambiCfg.sample > 2) ambiCfg.sample = 1;
  ambiCfg.bottomPct = uiPrefs.getUChar("a_bpct", 35);
  if (ambiCfg.bottomPct < 5 || ambiCfg.bottomPct > 100) ambiCfg.bottomPct = 35;
  // zones — разрешение сэмплирования (1..64), а не число диодов:
  // плата-лент интерполирует зоны на свои 49 светодиодов.
  ambiCfg.zones = uiPrefs.getUChar("a_zones", LED_BACK_COUNT);
  if (ambiCfg.zones < 1 || ambiCfg.zones > 64) ambiCfg.zones = LED_BACK_COUNT;
  ambiCfg.reverse = uiPrefs.getBool("a_rev", true);
  ambiCfg.fps = uiPrefs.getUChar("a_fps", 30);
  if (ambiCfg.fps < 1 || ambiCfg.fps > 60) ambiCfg.fps = 30;
  ambiCfg.smoothingMs = uiPrefs.getUShort("a_smooth", 120);
  if (ambiCfg.smoothingMs > 1000) ambiCfg.smoothingMs = 120;
  ambiCfg.gammaX10 = uiPrefs.getUChar("a_gamma", 22);
  if (ambiCfg.gammaX10 < 10 || ambiCfg.gammaX10 > 30) ambiCfg.gammaX10 = 22;
  ambiCfg.brightness = uiPrefs.getUChar("a_bright", 80);
  if (ambiCfg.brightness > 100) ambiCfg.brightness = 80;
  ambiCfg.blackOff = uiPrefs.getBool("a_black", true);
  ambiCfg.maxWidth = uiPrefs.getUShort("a_maxw", 480);
  if (ambiCfg.maxWidth < 320 || ambiCfg.maxWidth > 1280) ambiCfg.maxWidth = 480;
  ambiCfg.preview = uiPrefs.getBool("a_prev", false);
  ambiCfg.colorInvert = uiPrefs.getBool("a_inv", false);
  String out = uiPrefs.getString("a_out", "auto");
  copyStr(ambiCfg.output, sizeof ambiCfg.output, out.c_str());
  uiPrefs.end();
  if (!ambiCfg.output[0]) copyStr(ambiCfg.output, sizeof ambiCfg.output, "auto");
}

static void saveAmbiConfig() {
  if (!uiPrefs.begin("ui", false)) return;
  uiPrefs.putBool("a_auto", ambiCfg.autoResume);
  uiPrefs.putUChar("a_sample", ambiCfg.sample);
  uiPrefs.putUChar("a_bpct", ambiCfg.bottomPct);
  uiPrefs.putUChar("a_zones", ambiCfg.zones);
  uiPrefs.putBool("a_rev", ambiCfg.reverse);
  uiPrefs.putUChar("a_fps", ambiCfg.fps);
  uiPrefs.putUShort("a_smooth", ambiCfg.smoothingMs);
  uiPrefs.putUChar("a_gamma", ambiCfg.gammaX10);
  uiPrefs.putUChar("a_bright", ambiCfg.brightness);
  uiPrefs.putBool("a_black", ambiCfg.blackOff);
  uiPrefs.putUShort("a_maxw", ambiCfg.maxWidth);
  uiPrefs.putBool("a_prev", ambiCfg.preview);
  uiPrefs.putBool("a_inv", ambiCfg.colorInvert);
  uiPrefs.putString("a_out", ambiCfg.output);
  uiPrefs.end();
}

// Разложить зоны кадра (слева направо) по физическим диодам.
// LED 0 — правый край ленты. reverse=true: LED i берёт зону N-1-i.
static void ambiMapZones(const uint8_t* zones, int n) {
  if (n <= 0) return;
  const bool inv = ambiCfg.colorInvert;
  uint8_t maxv = 0;
  for (int z = 0; z < n; z++) {
    const uint8_t* p = zones + z * 3;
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

static void sendAmbiPreview(const uint8_t* zones, int n, uint32_t now) {
  if (!ambiCfg.preview || !hasWebClient()) return;
  if (now - ambiLastPreviewMs < AMBI_PREVIEW_MS) return;
  ambiLastPreviewMs = now;
  static char buf[1024];
  size_t k = 0;
  if (n > 64) n = 64;
  k = snprintf(buf, sizeof buf, "{\"t\":\"ambi.preview\",\"zones\":[");
  for (int z = 0; z < n && k < sizeof buf - 32; z++) {
    const uint8_t* p = zones + z * 3;
    k += snprintf(buf + k, sizeof buf - k, "%s[%u,%u,%u]", z ? "," : "",
                  (unsigned)p[0], (unsigned)p[1], (unsigned)p[2]);
  }
  if (k < sizeof buf - 3) k += snprintf(buf + k, sizeof buf - k, "]}");
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++)
    if (roles[i] == Role::Web) ws.sendTXT(i, buf, k);
}

#ifndef LEDS_REMOTE
static void handleAmbiUdp(uint32_t now) {
  uint8_t buf[384];
  for (;;) {
    int avail = ambiUdp.parsePacket();
    if (avail <= 0) break;
    if (avail > (int)sizeof buf) {
      while (ambiUdp.available()) ambiUdp.read();
      continue;
    }
    int len = ambiUdp.read(buf, sizeof buf);
    if (len < 7 || buf[0] != 'I' || buf[1] != 'K' || buf[2] != 1) continue;
    const int nl = buf[5], nr = buf[6];
    if (nl < 1 || nl > 64 || nr < 0 || nr > 64) continue;
    if (len < 7 + 3 * (nl + nr)) continue;
    if (!ambiShouldRun()) continue;   // кадры вне ambilight выбрасываем

    ambiMapZones(buf + 7, nl);
    ambiLastFrameMs = now;
    ambiFrameSeen = true;
    sendAmbiPreview(buf + 7, nl, now);
  }
}
#else
// Телеметрия платы-лент: online, фактические мА, режимы, seq кадров.
static void handleLtUdp(uint32_t now) {
  for (;;) {
    int avail = ledsUdp.parsePacket();
    if (avail <= 0) break;
    uint8_t buf[32];
    if (avail > (int)sizeof buf) {
      while (ledsUdp.available()) ledsUdp.read();
      continue;
    }
    int len = ledsUdp.read(buf, sizeof buf);
    if (len < 12 || buf[0] != 'L' || buf[1] != 'T' || buf[2] != 1) continue;

    const IPAddress from = ledsUdp.remoteIP();
    if (!ledsIpValid || ledsIp != from) {
      ledsIp = from;
      ledsIpValid = true;
      ledsIpPending = true;   // сохраним в NVS из loop, не трогая хранилище в UDP-обработчике
      Serial.printf("плата-лент найдена: %s\n", ledsIp.toString().c_str());
    }
    const bool wasOffline = !ledsOnline;
    ledsOnline = true;
    ledsLastMs = now;

    const uint8_t flags = buf[3];
    ledsAmbiActive = flags & 1;
    ledsAmbiStale = flags & 2;
    ledsArmed = flags & 4;
    lastBackMa = (int)((uint16_t)buf[4] | ((uint16_t)buf[5] << 8));
    lastTopMa = (int)((uint16_t)buf[6] | ((uint16_t)buf[7] << 8));
    ledsBackMode = (LightMode)buf[8];
    ledsTopMode = (LightMode)buf[9];
    ledsLastSeq = (uint16_t)buf[10] | ((uint16_t)buf[11] << 8);
    lastLimited = lastBackMa + lastTopMa > (int)(POWER_BUDGET_MA * 0.98f);

    if (wasOffline) sendLedsInfo();
    if (now - ledsLastStateMs >= 1000) {
      ledsLastStateMs = now;
      broadcastState();
    }
  }
}
#endif

#ifndef LEDS_REMOTE
static void setupLedStrips() {
  stripBack.begin();
  stripBack.setBrightness(255);
  stripTop.begin();
  stripTop.setBrightness(255);

  // Стартовый светошоу: верхняя (21) белая на 100%, задняя (47) радуга 60%.
  // Дальше всё меняется из webui/агента и сохраняется в NVS.
  if (!loadLights()) {
    lights.top.mode = LightMode::Color;
    lights.top.r = lights.top.g = lights.top.b = 255;
    lights.top.brightness = 100;
    lights.top.speed = 50;
    lights.back.mode = LightMode::Rainbow;
    lights.back.brightness = 60;
    lights.back.speed = 50;
  }

  lightsDirty = true;
  renderLights(millis());

  Serial.printf("LED back 47: %d шт, top 21: %d шт, бюджет %d мА (%.1f Вт из %.0f Вт БП)\n",
                LED_BACK_COUNT, LED_TOP_COUNT, POWER_BUDGET_MA,
                POWER_BUDGET_MA / 1000.0f * PSU_VOLTS, PSU_WATTS);
  Serial.printf("LED старт: 21 белый 100%%, 47 радуга 60%%, расчётный ток %d мА\n",
                lastBackMa + lastTopMa);
}
#endif

// ---------------------------------------------------------------- UI: подсветка, сон, настройки
static void applyLcdBacklight() {
  int pct = sleeping ? 0 : lcdBrightness;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  ledcWrite(0, pct * 255 / 100);
}

static void loadUiConfig() {
  if (!uiPrefs.begin("ui", true)) return;
  sleepAfterS = (int)uiPrefs.getUInt("sleep", 600);
  lcdBrightness = (int)uiPrefs.getUChar("lcd", 100);
  transitionMs = (int)uiPrefs.getUShort("trans", 300);
  uiPrefs.getString("src", sourceId, sizeof sourceId);
#ifdef LEDS_REMOTE
  {
    String lip = uiPrefs.getString("l_ip", "");
    IPAddress tmp;
    if (lip.length() && tmp.fromString(lip)) {
      ledsIp = tmp;
      ledsIpValid = true;
    }
  }
#endif

  encCfg.rotate = uiPrefs.getUChar("e_rot", A_VOLUME);
  encCfg.holdRotate = uiPrefs.getUChar("e_hold", A_NEXT_PREV);
  encCfg.click = uiPrefs.getUChar("e_click", A_PLAY_PAUSE);
  encCfg.doubleClick = uiPrefs.getUChar("e_dbl", A_MENU);
  encCfg.tripleClick = uiPrefs.getUChar("e_tri", A_LIKE);
  encCfg.longPress = uiPrefs.getUChar("e_long", A_DESK);
  encCfg.clickHold = uiPrefs.getUChar("e_chold", A_AMBIENT);
  encCfg.doubleMs = uiPrefs.getUShort("e_dms", 320);
  encCfg.tripleMs = uiPrefs.getUShort("e_tms", 600);
  encCfg.longMs = uiPrefs.getUShort("e_lms", 700);
  encCfg.clickHoldMs = uiPrefs.getUShort("e_chms", 700);
  encCfg.clickHoldWindowMs = uiPrefs.getUShort("e_chw", 400);
  encCfg.volumeStep = uiPrefs.getUChar("e_vstep", 2);
  encCfg.volumeAccel = uiPrefs.getBool("e_accl", true);
  encCfg.invertRotation = uiPrefs.getBool("e_inv", false);
  uiPrefs.end();

  sourceId[sizeof sourceId - 1] = 0;
  if (sleepAfterS < 10) sleepAfterS = 10;
  if (sleepAfterS > 86400) sleepAfterS = 86400;
  if (lcdBrightness < 0) lcdBrightness = 0;
  if (lcdBrightness > 100) lcdBrightness = 100;
  if (transitionMs < 0) transitionMs = 0;
  if (transitionMs > 3000) transitionMs = 3000;

  if (encCfg.rotate >= A_COUNT) encCfg.rotate = A_VOLUME;
  if (encCfg.holdRotate >= A_COUNT) encCfg.holdRotate = A_NEXT_PREV;
  if (encCfg.click >= A_COUNT) encCfg.click = A_PLAY_PAUSE;
  if (encCfg.doubleClick >= A_COUNT) encCfg.doubleClick = A_MENU;
  if (encCfg.tripleClick >= A_COUNT) encCfg.tripleClick = A_LIKE;
  if (encCfg.longPress >= A_COUNT) encCfg.longPress = A_DESK;
  if (encCfg.clickHold >= A_COUNT) encCfg.clickHold = A_AMBIENT;
  if (encCfg.doubleMs < 150) encCfg.doubleMs = 150;
  if (encCfg.doubleMs > 600) encCfg.doubleMs = 600;
  if (encCfg.tripleMs < 300) encCfg.tripleMs = 300;
  if (encCfg.tripleMs > 1000) encCfg.tripleMs = 1000;
  if (encCfg.longMs < 300) encCfg.longMs = 300;
  if (encCfg.longMs > 1500) encCfg.longMs = 1500;
  if (encCfg.clickHoldMs < 300) encCfg.clickHoldMs = 300;
  if (encCfg.clickHoldMs > 1500) encCfg.clickHoldMs = 1500;
  if (encCfg.clickHoldWindowMs < 150) encCfg.clickHoldWindowMs = 150;
  if (encCfg.clickHoldWindowMs > 800) encCfg.clickHoldWindowMs = 800;
  if (encCfg.volumeStep < 1) encCfg.volumeStep = 1;
  if (encCfg.volumeStep > 10) encCfg.volumeStep = 10;
}

static void saveUiConfig() {
  if (!uiPrefs.begin("ui", false)) return;
  uiPrefs.putUInt("sleep", (uint32_t)sleepAfterS);
  uiPrefs.putUChar("lcd", (uint8_t)lcdBrightness);
  uiPrefs.putUShort("trans", (uint16_t)transitionMs);
  uiPrefs.putString("src", sourceId);
  uiPrefs.putUChar("e_rot", encCfg.rotate);
  uiPrefs.putUChar("e_hold", encCfg.holdRotate);
  uiPrefs.putUChar("e_click", encCfg.click);
  uiPrefs.putUChar("e_dbl", encCfg.doubleClick);
  uiPrefs.putUChar("e_tri", encCfg.tripleClick);
  uiPrefs.putUChar("e_long", encCfg.longPress);
  uiPrefs.putUChar("e_chold", encCfg.clickHold);
  uiPrefs.putUShort("e_dms", encCfg.doubleMs);
  uiPrefs.putUShort("e_tms", encCfg.tripleMs);
  uiPrefs.putUShort("e_lms", encCfg.longMs);
  uiPrefs.putUShort("e_chms", encCfg.clickHoldMs);
  uiPrefs.putUShort("e_chw", encCfg.clickHoldWindowMs);
  uiPrefs.putUChar("e_vstep", encCfg.volumeStep);
  uiPrefs.putBool("e_accl", encCfg.volumeAccel);
  uiPrefs.putBool("e_inv", encCfg.invertRotation);
  uiPrefs.end();
}

static const char* applyConfig(JsonVariantConst d) {
  const char* key = d["key"] | "";
  JsonVariantConst v = d["value"];
  if (!strcmp(key, "sleep_after_s")) {
    if (!v.is<int>()) return "sleep_after_s: целое число секунд";
    int s = v.as<int>();
    if (s < 10 || s > 86400) return "sleep_after_s: 10..86400";
    sleepAfterS = s;
    saveUiConfig();
    return nullptr;
  }
  if (!strcmp(key, "lcd_brightness")) {
    if (!v.is<int>()) return "lcd_brightness: 0..100";
    int b = v.as<int>();
    if (b < 0 || b > 100) return "lcd_brightness: 0..100";
    lcdBrightness = b;
    applyLcdBacklight();
    saveUiConfig();
    return nullptr;
  }
  if (!strcmp(key, "transition_ms")) {
    if (!v.is<int>()) return "transition_ms: 0..3000";
    int x = v.as<int>();
    if (x < 0 || x > 3000) return "transition_ms: 0..3000";
    transitionMs = x;
    saveUiConfig();
    return nullptr;
  }
  if (!strcmp(key, "enc.config")) {
    if (!v.is<JsonObjectConst>()) return "enc.config: нужен объект";
    JsonObjectConst c = v.as<JsonObjectConst>();

    struct Bind { const char* key; uint8_t* dst; };
    Bind binds[] = {
      {"rotate", &encCfg.rotate},
      {"hold_rotate", &encCfg.holdRotate},
      {"click", &encCfg.click},
      {"double_click", &encCfg.doubleClick},
      {"triple_click", &encCfg.tripleClick},
      {"long_press", &encCfg.longPress},
      {"click_hold", &encCfg.clickHold},
    };
    for (const Bind& b : binds) {
      JsonVariantConst j = c[b.key];
      if (j.isNull()) continue;
      if (!j.is<const char*>()) return "enc: действие задаётся строкой";
      uint8_t a;
      if (!parseAction(j.as<const char*>(), a)) return "enc: неизвестное действие";
      *b.dst = a;
    }

    struct Range { const char* key; uint16_t lo, hi; uint16_t* dst; };
    Range ranges[] = {
      {"double_ms", 150, 600, &encCfg.doubleMs},
      {"triple_ms", 300, 1000, &encCfg.tripleMs},
      {"long_ms", 300, 1500, &encCfg.longMs},
      {"click_hold_ms", 300, 1500, &encCfg.clickHoldMs},
      {"click_hold_window_ms", 150, 800, &encCfg.clickHoldWindowMs},
    };
    for (const Range& rg : ranges) {
      JsonVariantConst j = c[rg.key];
      if (j.isNull()) continue;
      if (!j.is<int>()) return "enc: тайминг задаётся числом";
      int x = j.as<int>();
      if (x < rg.lo || x > rg.hi) return "enc: тайминг вне диапазона";
      *rg.dst = (uint16_t)x;
    }

    JsonVariantConst vs = c["volume_step"];
    if (!vs.isNull()) {
      if (!vs.is<int>()) return "enc.volume_step: 1..10";
      int x = vs.as<int>();
      if (x < 1 || x > 10) return "enc.volume_step: 1..10";
      encCfg.volumeStep = x;
    }
    JsonVariantConst va = c["volume_accel"];
    if (!va.isNull()) {
      if (!va.is<bool>()) return "enc.volume_accel: bool";
      encCfg.volumeAccel = va.as<bool>();
    }
    JsonVariantConst ir = c["invert_rotation"];
    if (!ir.isNull()) {
      if (!ir.is<bool>()) return "enc.invert_rotation: bool";
      encCfg.invertRotation = ir.as<bool>();
    }

    saveUiConfig();
    return nullptr;
  }
  if (!strcmp(key, "ambi.config")) {
    if (!v.is<JsonObjectConst>()) return "ambi.config: нужен объект";
    JsonObjectConst c = v.as<JsonObjectConst>();

    JsonVariantConst en = c["enabled"];
    if (!en.isNull()) {
      if (!en.is<bool>()) return "ambi.enabled: bool";
      // enabled приходит в каждом config.set (webui шлёт полный объект),
      // поэтому реагируем только на реальную смену желаемого состояния.
      const bool want = en.as<bool>();
      const bool cur = lights.back.mode == LightMode::Ambilight;
      if (want != cur) setAmbient(want, millis());
    }
    JsonVariantConst au = c["auto"];
    if (!au.isNull()) {
      if (!au.is<bool>()) return "ambi.auto: bool";
      ambiCfg.autoResume = au.as<bool>();
    }
    JsonVariantConst out = c["output"];
    if (!out.isNull()) {
      if (!out.is<const char*>()) return "ambi.output: строка";
      const char* s = out.as<const char*>();
      if (strlen(s) >= sizeof ambiCfg.output) return "ambi.output: слишком длинно";
      copyStr(ambiCfg.output, sizeof ambiCfg.output, s);
    }
    JsonVariantConst sm = c["sample"];
    if (!sm.isNull()) {
      if (!sm.is<const char*>()) return "ambi.sample: stripes/bottom/average";
      const char* s = sm.as<const char*>();
      if (!strcmp(s, "stripes")) ambiCfg.sample = 0;
      else if (!strcmp(s, "bottom")) ambiCfg.sample = 1;
      else if (!strcmp(s, "average")) ambiCfg.sample = 2;
      else return "ambi.sample: stripes/bottom/average";
    }
    JsonVariantConst bp = c["bottom_pct"];
    if (!bp.isNull()) {
      if (!bp.is<int>()) return "ambi.bottom_pct: 5..100";
      int x = bp.as<int>();
      if (x < 5 || x > 100) return "ambi.bottom_pct: 5..100";
      ambiCfg.bottomPct = x;
    }
    JsonVariantConst zn = c["zones"];
    if (!zn.isNull()) {
      if (!zn.is<int>()) return "ambi.zones: 1..64";
      int x = zn.as<int>();
      if (x < 1 || x > 64) return "ambi.zones: 1..64";
      ambiCfg.zones = x;
    }
    JsonVariantConst rv = c["reverse"];
    if (!rv.isNull()) {
      if (!rv.is<bool>()) return "ambi.reverse: bool";
      ambiCfg.reverse = rv.as<bool>();
    }
    JsonVariantConst fp = c["fps"];
    if (!fp.isNull()) {
      if (!fp.is<int>()) return "ambi.fps: 1..60";
      int x = fp.as<int>();
      if (x < 1 || x > 60) return "ambi.fps: 1..60";
      ambiCfg.fps = x;
    }
    JsonVariantConst sl = c["smoothing_ms"];
    if (!sl.isNull()) {
      if (!sl.is<int>()) return "ambi.smoothing_ms: 0..1000";
      int x = sl.as<int>();
      if (x < 0 || x > 1000) return "ambi.smoothing_ms: 0..1000";
      ambiCfg.smoothingMs = x;
    }
    JsonVariantConst gm = c["gamma"];
    if (!gm.isNull()) {
      if (!gm.is<float>()) return "ambi.gamma: 1.0..3.0";
      float x = gm.as<float>();
      if (x < 1.0f || x > 3.0f) return "ambi.gamma: 1.0..3.0";
      ambiCfg.gammaX10 = (uint8_t)(x * 10.0f + 0.5f);
      ambiGammaLutX10 = 0;
    }
    JsonVariantConst br = c["brightness"];
    if (!br.isNull()) {
      if (!br.is<int>()) return "ambi.brightness: 0..100";
      int x = br.as<int>();
      if (x < 0 || x > 100) return "ambi.brightness: 0..100";
      ambiCfg.brightness = x;
    }
    JsonVariantConst bl = c["black_off"];
    if (!bl.isNull()) {
      if (!bl.is<bool>()) return "ambi.black_off: bool";
      ambiCfg.blackOff = bl.as<bool>();
    }
    JsonVariantConst mw = c["max_width"];
    if (!mw.isNull()) {
      if (!mw.is<int>()) return "ambi.max_width: 320..1280";
      int x = mw.as<int>();
      if (x < 320 || x > 1280) return "ambi.max_width: 320..1280";
      ambiCfg.maxWidth = x;
    }
    JsonVariantConst pv = c["preview"];
    if (!pv.isNull()) {
      if (!pv.is<bool>()) return "ambi.preview: bool";
      ambiCfg.preview = pv.as<bool>();
    }
    JsonVariantConst iv = c["color_invert"];
    if (!iv.isNull()) {
      if (!iv.is<bool>()) return "ambi.color_invert: bool";
      ambiCfg.colorInvert = iv.as<bool>();
    }

    saveAmbiConfig();
    sendAmbiConfig();
    updateAmbiDemand();
    lightsDirty = true;
    return nullptr;
  }
  return "config: поддержаны sleep_after_s, lcd_brightness, transition_ms, enc.config и ambi.config";
}

static void wakeBoard(uint32_t now, const char* why) {
  lastActivityMs = now;
  if (!sleeping) return;
  sleeping = false;
  applyLcdBacklight();
  redrawAll();
  lightsDirty = true;
  updateAmbiDemand();
#ifdef LEDS_REMOTE
  ledsSyncAll();
#endif
  broadcastState();
  Serial.printf("проснулся: %s\n", why);
}

static void updateSleep(uint32_t now) {
  if (sleeping || menuOpen || pcOnline || sleepAfterS <= 0) return;
  if ((uint32_t)(now - lastActivityMs) < (uint32_t)sleepAfterS * 1000UL) return;
  sleeping = true;
  applyLcdBacklight();
  lightsDirty = true;
  updateAmbiDemand();
#ifdef LEDS_REMOTE
  ledsSyncAll();
#endif
  broadcastState();
  Serial.printf("сон: нет ПК и действий %d с, гаснут ленты и экран (desk остаётся)\n", sleepAfterS);
}

// ---------------------------------------------------------------- setup / loop
static void startServices() {
  if (servicesUp) return;
  servicesUp = true;
  esp_wifi_set_ps(WIFI_PS_NONE);  // повторно после подключения: ядро могло сбросить режим
  if (MDNS.begin("inakenti")) MDNS.addService("ws", "tcp", 80);
  ws.begin();
  ws.onEvent(onWsEvent);
  ws.enableHeartbeat(15000, 5000, 2);
#ifdef LEDS_REMOTE
  ledsUdp.begin(LED_TELEM_PORT);
  Serial.printf("плата-лент: LC %u, LT %u\n", (unsigned)LED_CMD_PORT, (unsigned)LED_TELEM_PORT);
#else
  ambiUdp.begin(AMBI_UDP_PORT);
  Serial.printf("ambilight: UDP %u\n", (unsigned)AMBI_UDP_PORT);
#endif
  Serial.printf("готово: ws://%s/ws  (и ws://inakenti.local/ws, если в системе работает mDNS)\n",
                WiFi.localIP().toString().c_str());
}

void setup() {
  setCpuFrequencyMhz(CPU_MHZ);
  Serial.begin(115200);
  delay(1000);
  Serial.println("=== inakenti " FW_VERSION " ===");
  Serial.printf("FW=%s PC_TIMEOUT_MS=%u CPU=%uMHz SPI=%uHz\n", FW_VERSION, (unsigned)PC_TIMEOUT_MS,
                (unsigned)CPU_MHZ, (unsigned)TFT_SPI_HZ);

  loadUiConfig();
  loadAmbiConfig();
  lastActivityMs = millis();
  ledcSetup(0, 5000, 8);
  ledcAttachPin(TFT_BLK, 0);
  ledcWrite(0, 0);  // подсветку включаем после инициализации панели

  SPI.begin(TFT_SCK, -1, TFT_MOSI, -1);
  tft.init(240, 320, SPI_MODE0);
  tft.setSPISpeed(TFT_SPI_HZ);
  tft.invertDisplay(TFT_INVERT);
  tft.setRotation(1);
  drawStatic();
  applyLcdBacklight();
  setupEncoder();
#ifndef LEDS_REMOTE
  setupLedStrips();  // 21: белый 100%, 47: радуга (яркость ограничена бюджетом БП)
#endif
  ambiBuildGamma();

  WiFi.persistent(false);
  WiFi.setHostname("inakenti");
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // = WIFI_PS_NONE
  WiFi.setAutoReconnect(true);
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);  // канал 20 МГц: меньше пик и потребление
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setTxPower(WIFI_TX_POWER);
  Serial.printf("Wi-Fi: подключаюсь к %s\n", WIFI_SSID);
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    startServices();
    ws.loop();                       // lastAgentMs может обновиться здесь
  }
  uint32_t now = millis();           // now берём ПОСЛЕ ws.loop()
  if (pcOnline && (int32_t)(now - lastAgentMs) > PC_TIMEOUT_MS) {
    pcOnline = false;
    pcIdle = false;
    ambiCaptureOk = false;
    ambiFrameSeen = false;
    Serial.printf("ПК ОФФЛАЙН (нет сообщений), dt=%ld\n", (long)(int32_t)(now - lastAgentMs));
    updateAmbiDemand();
    broadcastState();
  }
  updateSleep(now);
#ifdef LEDS_REMOTE
  handleLtUdp(now);
  // Работа с лентой — на второй плате. Кеша не считает и не рендерит кадры,
  // а только ждёт телеметрию и раз в 2 с досылает состояние. Никакого NVS
  // и никаких лишних broadcast в горячем цикле — экран не должен мерцать.
  if (ledsOnline && (uint32_t)(now - ledsLastMs) > LED_TIMEOUT_MS) {
    ledsOnline = false;
    ledsAmbiActive = false;
    ledsAmbiStale = false;
    lastBackMa = lastTopMa = 0;
    lastLimited = false;
    sendLedsInfo();
    broadcastState();
    Serial.println("плата-лент оффлайн (нет LT)");
  }
  if (ledsIpPending) {
    ledsIpPending = false;
    // Разово сохраняем найденный адрес. Только тут, не в каждом пакете LT.
    if (!prefsBusy) {
      prefsBusy = true;
      if (uiPrefs.begin("ui", false)) {
        uiPrefs.putString("l_ip", ledsIp.toString());
        uiPrefs.end();
      }
      prefsBusy = false;
    }
  }
  if ((uint32_t)(now - ledsLastSyncMs) >= 2000) ledsSyncAll();
#else
  handleAmbiUdp(now);
#endif
  updateAmbiDemand();

  // тихое восстановление регистров дисплея после возможных просадок питания
  static uint32_t lastRefresh = 0;
  if (now - lastRefresh >= PANEL_REFRESH_MS) {
    lastRefresh = now;
    refreshPanel();
  }

  // самолечение картинки: по кругу перерисовываем один из четырёх блоков экрана
  static uint32_t lastHeal = 0;
  static uint8_t healStage = 0;
  if (HEAL_MS > 0 && now - lastHeal >= HEAL_MS) {
    lastHeal = now;
    switch (healStage++ & 3) {
      case 0: healLabels = true; break;
      case 1: healStatus = true; break;
      case 2: healPlayer = true; break;
      default: healMetrics = true; break;
    }
  }

  pollEncoder(now);
  const bool lightsChanged = lightsDirty;
  renderLights(now);
  if (lightsChanged && hasWebClient()) broadcastState();

  // настройки света пишем в NVS не сразу, а через 2 с после последнего изменения
  if (lightsSavePending && now - lightsSaveAt >= 2000) {
    lightsSavePending = false;
    saveLights();
  }

  // раз в секунду обновляем webui: статус ПК и реальный расчётный ток
  static uint32_t lastStateMs = 0;
  if (now - lastStateMs >= 1000) {
    lastStateMs = now;
    if (hasWebClient()) broadcastState();
  }

  static uint32_t lastUi = 0;
  if (!menuOpen && !sleeping && now - lastUi >= 30) {
    lastUi = now;
    static uint32_t lastSlow = 0;
    drawPlayer(now);
    if (now - lastSlow >= 250) {  // статус и метрики меняются медленно
      lastSlow = now;
      if (healLabels) {
        healLabels = false;
        drawLabels();
      }
      drawStatus(now);
      drawMetrics();
    }
  }

  delay(1);  // отдаём время idle-задаче: CPU уходит в WFI, нагрев заметно падает
}
