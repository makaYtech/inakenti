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
  float cpu_pct = NAN, cpu_temp = NAN, cpu_freq_mhz = NAN;
  int cpu_cores = -1, cpu_turbo = -1, cpu_non_turbo = -1;
  float gpu_pct = NAN, gpu_temp = NAN, gpu_w = NAN;
  float gpu_vram_pct = NAN, gpu_vram_used_mb = NAN, gpu_vram_total_mb = NAN;
  float ram_pct = NAN, ram_used_mb = NAN, ram_total_mb = NAN, ram_free_mb = NAN;
  float swap_pct = NAN, swap_used_mb = NAN, swap_total_mb = NAN, swap_in = NAN, swap_out = NAN;
  float disk_pct = NAN, disk_used_gb = NAN, disk_total_gb = NAN;
  float disk_read_mb_s = NAN, disk_write_mb_s = NAN, disk_busy_pct = NAN;
  float zram_used_mb = NAN, zram_total_mb = NAN, zram_pct = NAN, zram_ratio = NAN;
  char net_iface[16] = "";
  bool net_up = false, net_valid = false;
  int net_speed_mbps = -1;
  float net_rx_bps = NAN, net_tx_bps = NAN;
  uint64_t net_rx_total = 0, net_tx_total = 0, net_rx_session = 0, net_tx_session = 0;
  bool valid = false;
};

enum class Msg : uint8_t { Unknown, Hello, Track, Volume, Metrics, Idle, Bye, StateGet, LightsSet, SceneSet, ConfigSet, Sources, SourceSet, AmbiStatus, AmbiPreviewSet, NetHistoryGet, Unsupported };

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

inline int inum(JsonVariantConst v, int fallback = -1) {
  return v.is<int>() ? v.as<int>() : fallback;
}

inline uint64_t unum(JsonVariantConst v) {
  if (v.isNull()) return 0;
  return v.as<uint64_t>();
}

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
  if (!strcmp(t, "net.history.get")) return Msg::NetHistoryGet;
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
  JsonVariantConst cpu = d["cpu"];
  m.cpu_pct = num(cpu["pct"]);
  m.cpu_temp = num(cpu["temp"]);
  m.cpu_freq_mhz = num(cpu["freq_mhz"]);
  m.cpu_cores = inum(cpu["cores"]);
  m.cpu_turbo = inum(cpu["turbo_cores"]);
  m.cpu_non_turbo = inum(cpu["non_turbo_cores"]);

  JsonVariantConst gpu = d["gpu"];
  m.gpu_pct = num(gpu["pct"]);
  m.gpu_temp = num(gpu["temp"]);
  m.gpu_w = num(gpu["power_w"]);
  m.gpu_vram_pct = num(gpu["vram_pct"]);
  m.gpu_vram_used_mb = num(gpu["vram_used_mb"]);
  m.gpu_vram_total_mb = num(gpu["vram_total_mb"]);

  JsonVariantConst ram = d["ram"];
  m.ram_pct = num(ram["pct"]);
  m.ram_used_mb = num(ram["used_mb"]);
  m.ram_total_mb = num(ram["total_mb"]);
  m.ram_free_mb = num(ram["free_mb"]);

  JsonVariantConst swap = d["swap"];
  m.swap_pct = num(swap["pct"]);
  m.swap_used_mb = num(swap["used_mb"]);
  m.swap_total_mb = num(swap["total_mb"]);
  m.swap_in = num(swap["in_mb_s"]);
  m.swap_out = num(swap["out_mb_s"]);

  JsonVariantConst disk = d["disk"];
  m.disk_pct = num(disk["pct"]);
  m.disk_used_gb = num(disk["used_gb"]);
  m.disk_total_gb = num(disk["total_gb"]);
  m.disk_read_mb_s = num(disk["read_mb_s"]);
  m.disk_write_mb_s = num(disk["write_mb_s"]);
  m.disk_busy_pct = num(disk["busy_pct"]);

  JsonVariantConst zram = d["zram"];
  m.zram_used_mb = num(zram["used_mb"]);
  m.zram_total_mb = num(zram["total_mb"]);
  m.zram_pct = num(zram["pct"]);
  m.zram_ratio = num(zram["compr_ratio"]);

  JsonVariantConst net = d["net"];
  m.net_valid = !net.isNull();
  m.net_up = net["up"] | false;
  m.net_speed_mbps = inum(net["speed_mbps"]);
  m.net_rx_bps = num(net["rx_bps"]);
  m.net_tx_bps = num(net["tx_bps"]);
  m.net_rx_total = unum(net["rx_total"]);
  m.net_tx_total = unum(net["tx_total"]);
  m.net_rx_session = unum(net["rx_session"]);
  m.net_tx_session = unum(net["tx_session"]);
  copyStr(m.net_iface, sizeof m.net_iface, net["iface"] | "");

  m.valid = true;
}

}  // namespace inak
