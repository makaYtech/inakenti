// Мелкие чистые функции без зависимости от Arduino (проверяются на компьютере, см. test_host).
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

namespace inak {

// Цвета RGB565
constexpr uint16_t C_BG = 0x0000, C_FG = 0xFFFF, C_DIM = 0x7BEF, C_BAR_BG = 0x2104;
constexpr uint16_t C_GREEN = 0x07E0, C_YELLOW = 0xFFE0, C_RED = 0xF800, C_CYAN = 0x07FF;

// Цвет по загрузке: зелёный до 60%, жёлтый до 85%, дальше красный. Нет данных: серый.
inline uint16_t pctColor(float p) {
  if (isnan(p)) return C_DIM;
  if (p >= 85) return C_RED;
  if (p >= 60) return C_YELLOW;
  return C_GREEN;
}

// Ширина заполненной части полосы в пикселях
inline int barPx(float p, int w) {
  if (isnan(p)) return 0;
  if (p < 0) p = 0;
  if (p > 100) p = 100;
  return (int)(p * w / 100.0f + 0.5f);
}

// "m:ss" или "h:mm:ss"
inline void fmtTime(char* out, size_t cap, uint32_t ms) {
  uint32_t s = ms / 1000;
  if (s >= 3600)
    snprintf(out, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)((s / 60) % 60), (unsigned)(s % 60));
  else
    snprintf(out, cap, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

// Мегабайты в "9.8G" или "512M"
inline void fmtMB(char* out, size_t cap, float mb) {
  if (isnan(mb)) snprintf(out, cap, "--");
  else if (mb >= 1024) snprintf(out, cap, "%.1fG", mb / 1024.0f);
  else snprintf(out, cap, "%.0fM", mb);
}

}  // namespace inak
