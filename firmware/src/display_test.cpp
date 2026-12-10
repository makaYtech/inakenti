// Тест экрана ST7789 240x320 по SPI. Это не прошивка проекта.
// Провода: SCL->GPIO1, SDA->GPIO2, RES->GPIO42, DC->GPIO41, CS->GPIO40,
// VCC->3V3, BLK->3V3, GND->GND (подсветку можно увести на GPIO39, см. platformio.ini).
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <Arduino.h>
#include <SPI.h>

// Пины задаются в platformio.ini (-DTFT_SCK=... и т.д.); значения по умолчанию ниже.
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

#ifndef TFT_INVERT
#define TFT_INVERT 0
#endif

Adafruit_ST7789 tft = Adafruit_ST7789(&SPI, TFT_CS, TFT_DC, TFT_RST);

static const uint16_t RED = ST77XX_RED, GREEN = ST77XX_GREEN, BLUE = ST77XX_BLUE;

void testCard() {
  const int w = tft.width(), h = tft.height();
  tft.fillScreen(ST77XX_BLACK);
  // рамка по самому краю: видно, если картинку обрезает или сдвигает
  tft.drawRect(0, 0, w, h, ST77XX_WHITE);
  tft.drawRect(1, 1, w - 2, h - 2, RED);
  // углы подписаны, по ним видно поворот и зеркалирование
  tft.setTextSize(2);
  tft.setTextColor(ST77XX_YELLOW);
  tft.setCursor(6, 6);
  tft.print("TL");
  tft.setCursor(w - 30, 6);
  tft.print("TR");
  tft.setCursor(6, h - 22);
  tft.print("BL");
  tft.setCursor(w - 30, h - 22);
  tft.print("BR");
  // заголовок и размеры шрифта
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(3);
  tft.setCursor(w / 2 - 63, 40);
  tft.print("inakenti");
  tft.setTextSize(1);
  tft.setCursor(20, 80);
  tft.printf("%dx%d  ABCDEFGHIJKLMNOPQRSTUVWXYZ", w, h);
  tft.setCursor(20, 92);
  tft.print("abcdefghijklmnopqrstuvwxyz 0123456789");
  // цветные полосы: порядок должен быть красный, зелёный, синий, белый
  const uint16_t bars[4] = {RED, GREEN, BLUE, ST77XX_WHITE};
  for (int i = 0; i < 4; i++) tft.fillRect(20 + i * ((w - 40) / 4), 110, (w - 40) / 4, 30, bars[i]);
  // градиент серого: ступеньки должны быть плавными
  for (int x = 0; x < w - 40; x++) {
    uint8_t g = map(x, 0, w - 41, 0, 255);
    tft.drawFastVLine(20 + x, 150, 20, tft.color565(g, g, g));
  }
  // линия бежит по кругу: видно, что экран обновляется, а не завис
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("=== inakenti display test ===");
#ifdef TFT_BLK_GPIO
  pinMode(TFT_BLK_GPIO, OUTPUT);
  digitalWrite(TFT_BLK_GPIO, HIGH);
  Serial.printf("подсветка: GPIO%d = HIGH\n", TFT_BLK_GPIO);
#endif
  SPI.begin(TFT_SCK, -1, TFT_MOSI, -1);  // sck, miso, mosi, ss: CS ведёт библиотека сама
  tft.init(240, 320, SPI_MODE0);
  tft.setSPISpeed(40000000);
  tft.invertDisplay(TFT_INVERT);
  tft.setRotation(1);  // горизонтально, 320x240
  Serial.printf("экран инициализирован: %dx%d\n", tft.width(), tft.height());

  // заливки: чем чище и ровнее цвет по всему экрану, тем лучше
  const uint16_t fills[] = {RED, GREEN, BLUE, ST77XX_WHITE, ST77XX_BLACK};
  const char* names[] = {"красный", "зелёный", "синий", "белый", "чёрный"};
  for (int i = 0; i < 5; i++) {
    tft.fillScreen(fills[i]);
    Serial.printf("заливка: %s\n", names[i]);
    delay(1200);
  }
  testCard();
  Serial.println("тест-карта выведена, внизу бежит счётчик");
}

void loop() {
  static uint32_t last = 0;
  if (millis() - last >= 250) {
    last = millis();
    const int w = tft.width(), h = tft.height();
    tft.fillRect(20, 185, w - 40, 24, ST77XX_BLACK);
    tft.setTextSize(2);
    tft.setTextColor(ST77XX_CYAN);
    tft.setCursor(20, 188);
    tft.printf("uptime %lu.%lus", millis() / 1000, (millis() / 100) % 10);
    // бегунок по нижнему краю
    static int pos = 0;
    tft.fillRect(20, h - 50, w - 40, 6, ST77XX_BLACK);
    tft.fillRect(20 + pos, h - 50, 20, 6, ST77XX_GREEN);
    pos = (pos + 14) % (w - 60);
  }
}
