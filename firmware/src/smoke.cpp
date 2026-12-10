// Smoke test для первого включения платы: проверяет серийный порт, флеш, PSRAM,
// встроенный светодиод и Wi-Fi радио. Это не прошивка проекта.
#include <Arduino.h>
#include <WiFi.h>

void setup() {
  Serial.begin(115200);
  delay(1500);  // дать монитору порта подключиться
  Serial.println();
  Serial.println("=== inakenti smoke test ===");
  Serial.printf("chip: %s rev %d, %d core(s), %d MHz\n", ESP.getChipModel(),
                ESP.getChipRevision(), ESP.getChipCores(), ESP.getCpuFreqMHz());
  Serial.printf("flash: %u MB\n", (unsigned)(ESP.getFlashChipSize() / (1024 * 1024)));
  Serial.printf("psram: %u MB, free %u KB\n", (unsigned)(ESP.getPsramSize() / (1024 * 1024)),
                (unsigned)(ESP.getFreePsram() / 1024));
  Serial.printf("MAC: %s\n", WiFi.macAddress().c_str());

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  int n = WiFi.scanNetworks();
  Serial.printf("wifi: найдено сетей %d\n", n);
  for (int i = 0; i < n && i < 5; i++) {
    Serial.printf("  %s  (%d dBm)\n", WiFi.SSID(i).c_str(), WiFi.RSSI(i));
  }
}

void loop() {
#ifdef RGB_BUILTIN
  static uint8_t step = 0;
  const uint8_t c[3][3] = {{16, 0, 0}, {0, 16, 0}, {0, 0, 16}};
  neopixelWrite(RGB_BUILTIN, c[step][0], c[step][1], c[step][2]);
  step = (step + 1) % 3;
#endif
  Serial.println("alive");
  delay(1000);
}
