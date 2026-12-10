// Разбор сообщений протокола (docs/protocol.md). Без зависимости от Arduino: нужен только ArduinoJson.
#pragma once
#include <ArduinoJson.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace inak {

enum class Status : uint8_t { Stopped, Playing, Paused };

struct Track {
  char artist[96] = "";
  char title[128] = "";
  char album[96] = "";
  uint32_t len_ms = 0;
  uint32_t pos_ms = 0;
  Status status = Status::Stopped;
  int8_t liked = -1;   // -1 неизвестно, 0 нет, 1 да
  uint32_t rx_ms = 0;  // когда пришла позиция (millis платы)
  bool valid = false;
};

struct Volume {
  int pct = -1;
  bool muted = false;
  bool valid = false;
};

struct Metrics {
  float cpu_pct = NAN, cpu_temp = NAN;
  float gpu_pct = NAN, gpu_temp = NAN, gpu_w = NAN, gpu_vram = NAN;
  float ram_pct = NAN, ram_used_mb = NAN, ram_total_mb = NAN;
  float swap_pct = NAN, swap_used_mb = NAN, swap_total_mb = NAN, swap_in = NAN, swap_out = NAN;
  float disk_pct = NAN;
  float psi_mem = NAN, psi_io = NAN, psi_cpu = NAN;
  bool valid = false;
};

enum class Msg : uint8_t { Unknown, Hello, Track, Volume, Metrics, Idle, Bye, StateGet, LightsSet, SceneSet, ConfigSet, Sources, SourceSet, AmbiStatus, AmbiPreviewSet, Unsupported };

// Копия строки UTF-8 с обрезкой по границе символа (не рубит русскую букву пополам)
inline void copyStr(char* dst, size_t cap, const char* src) {
  if (!src) src = "";
  size_t n = strlen(src);
  if (n >= cap) {
    n = cap - 1;
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src, n);
  dst[n] = 0;
}

inline float num(JsonVariantConst v) { return v.is<float>() ? v.as<float>() : NAN; }

inline Msg msgType(const char* t) {
  if (!t) return Msg::Unknown;
  if (!strcmp(t, "hello")) return Msg::Hello;
  if (!strcmp(t, "track")) return Msg::Track;
  if (!strcmp(t, "volume")) return Msg::Volume;
  if (!strcmp(t, "metrics")) return Msg::Metrics;
  if (!strcmp(t, "idle")) return Msg::Idle;
  if (!strcmp(t, "bye")) return Msg::Bye;
  if (!strcmp(t, "state.get")) return Msg::StateGet;
  if (!strcmp(t, "lights.set")) return Msg::LightsSet;
  if (!strcmp(t, "scene.set")) return Msg::SceneSet;
  if (!strcmp(t, "config.set")) return Msg::ConfigSet;
  if (!strcmp(t, "sources")) return Msg::Sources;
  if (!strcmp(t, "source.set")) return Msg::SourceSet;
  if (!strcmp(t, "ambi.status")) return Msg::AmbiStatus;
  if (!strcmp(t, "ambi.preview.set")) return Msg::AmbiPreviewSet;
  if (!strncmp(t, "sim.", 4)) return Msg::Unsupported;
  return Msg::Unknown;
}

inline void applyTrack(JsonVariantConst d, Track& t, uint32_t now_ms) {
  copyStr(t.artist, sizeof t.artist, d["artist"] | "");
  copyStr(t.title, sizeof t.title, d["title"] | "");
  copyStr(t.album, sizeof t.album, d["album"] | "");
  t.len_ms = d["len_ms"] | 0u;
  t.pos_ms = d["pos_ms"] | 0u;
  const char* st = d["status"] | "stopped";
  t.status = !strcmp(st, "playing") ? Status::Playing : !strcmp(st, "paused") ? Status::Paused : Status::Stopped;
  JsonVariantConst l = d["liked"];
  t.liked = l.is<bool>() ? (l.as<bool>() ? 1 : 0) : -1;
  t.rx_ms = now_ms;
  t.valid = true;
}

inline void applyVolume(JsonVariantConst d, Volume& v) {
  v.pct = d["pct"] | -1;
  v.muted = d["muted"] | false;
  v.valid = v.pct >= 0;
}

inline void applyMetrics(JsonVariantConst d, Metrics& m) {
  m.cpu_pct = num(d["cpu"]["pct"]);
  m.cpu_temp = num(d["cpu"]["temp"]);
  m.gpu_pct = num(d["gpu"]["pct"]);
  m.gpu_temp = num(d["gpu"]["temp"]);
  m.gpu_w = num(d["gpu"]["power_w"]);
  m.gpu_vram = num(d["gpu"]["vram_pct"]);
  m.ram_pct = num(d["ram"]["pct"]);
  m.ram_used_mb = num(d["ram"]["used_mb"]);
  m.ram_total_mb = num(d["ram"]["total_mb"]);
  m.swap_pct = num(d["swap"]["pct"]);
  m.swap_used_mb = num(d["swap"]["used_mb"]);
  m.swap_total_mb = num(d["swap"]["total_mb"]);
  m.swap_in = num(d["swap"]["in_mb_s"]);
  m.swap_out = num(d["swap"]["out_mb_s"]);
  m.disk_pct = num(d["disk"]["pct"]);
  m.psi_mem = num(d["psi"]["mem"]);
  m.psi_io = num(d["psi"]["io"]);
  m.psi_cpu = num(d["psi"]["cpu"]);
  m.valid = true;
}

}  // namespace inak
