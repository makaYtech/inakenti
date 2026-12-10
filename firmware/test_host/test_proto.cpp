// Проверка proto.h и util.h на компьютере. Запуск: ./run.sh [файл.jsonl с настоящими сообщениями агента]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fstream>
#include <string>

#include "proto.h"
#include "util.h"

using namespace inak;
static int fails = 0;
#define CHECK(cond)                                                  \
  do {                                                               \
    if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); fails++; } \
  } while (0)

static bool parse(const char* json, JsonDocument& doc) { return !deserializeJson(doc, json); }

int main(int argc, char** argv) {
  JsonDocument doc;

  // --- track: русский, все поля
  CHECK(parse(R"({"t":"track","artist":"Кино","title":"Группа крови","album":"Группа крови","len_ms":283000,"pos_ms":12500,"status":"playing","liked":true})", doc));
  CHECK(msgType(doc["t"]) == Msg::Track);
  Track t;
  applyTrack(doc, t, 1000);
  CHECK(!strcmp(t.artist, "Кино") && !strcmp(t.title, "Группа крови"));
  CHECK(t.len_ms == 283000 && t.pos_ms == 12500 && t.status == Status::Playing && t.liked == 1 && t.rx_ms == 1000 && t.valid);

  // liked: null и отсутствие поля это «неизвестно»
  CHECK(parse(R"({"t":"track","title":"x","status":"paused","liked":null})", doc));
  applyTrack(doc, t, 0);
  CHECK(t.liked == -1 && t.status == Status::Paused && t.artist[0] == 0 && t.len_ms == 0);
  CHECK(parse(R"({"t":"track","status":"stopped","liked":false})", doc));
  applyTrack(doc, t, 0);
  CHECK(t.liked == 0 && t.status == Status::Stopped);
  CHECK(parse(R"({"t":"track","status":"weird"})", doc));
  applyTrack(doc, t, 0);
  CHECK(t.status == Status::Stopped);

  // длинное название обрезается по границе символа и остаётся корректным UTF-8
  std::string longTitle = "{\"t\":\"track\",\"title\":\"";
  for (int i = 0; i < 100; i++) longTitle += "Я";  // 200 байт
  longTitle += "\"}";
  CHECK(parse(longTitle.c_str(), doc));
  applyTrack(doc, t, 0);
  size_t n = strlen(t.title);
  CHECK(n < sizeof t.title && n % 2 == 0 && n > 100);  // кириллица по 2 байта, нечётной длины быть не может
  bool okUtf8 = true;
  for (size_t i = 0; i < n; i += 2) okUtf8 &= ((unsigned char)t.title[i] & 0xE0) == 0xC0 && ((unsigned char)t.title[i + 1] & 0xC0) == 0x80;
  CHECK(okUtf8);

  // --- volume
  CHECK(parse(R"({"t":"volume","pct":44,"muted":false})", doc));
  Volume v;
  applyVolume(doc, v);
  CHECK(v.valid && v.pct == 44 && !v.muted);
  CHECK(parse(R"({"t":"volume","pct":30,"muted":true})", doc));
  applyVolume(doc, v);
  CHECK(v.muted);
  CHECK(parse(R"({"t":"volume"})", doc));
  applyVolume(doc, v);
  CHECK(!v.valid);

  // --- metrics: целые, дробные, отсутствующие группы
  CHECK(parse(R"({"t":"metrics","cpu":{"pct":12.5,"temp":41},"ram":{"pct":63.0,"used_mb":9800,"total_mb":15600},"swap":{"pct":0.0,"used_mb":0,"total_mb":0,"in_mb_s":0.0,"out_mb_s":1.5},"disk":{"pct":87.0,"path":"/"},"psi":{"mem":0.0,"io":1.09,"cpu":0.35}})", doc));
  Metrics m;
  applyMetrics(doc, m);
  CHECK(m.valid && m.cpu_pct == 12.5f && m.cpu_temp == 41.0f);
  CHECK(m.ram_used_mb == 9800.0f && m.ram_total_mb == 15600.0f && m.swap_out == 1.5f);
  CHECK(isnan(m.gpu_pct) && isnan(m.gpu_temp));  // GPU отсутствует: NaN, не ноль
  CHECK(m.disk_pct == 87.0f && m.psi_io == 1.09f);

  // --- типы сообщений
  CHECK(msgType("hello") == Msg::Hello && msgType("bye") == Msg::Bye && msgType("idle") == Msg::Idle);
  CHECK(msgType("lights.set") == Msg::Unsupported && msgType("config.set") == Msg::Unsupported);
  CHECK(msgType("sim.input") == Msg::Unsupported && msgType("state.get") == Msg::StateGet);
  CHECK(msgType("что-то") == Msg::Unknown && msgType(nullptr) == Msg::Unknown);

  // --- мусор не должен падать
  CHECK(!parse("{не json", doc));
  CHECK(!parse("", doc));

  // --- util
  char buf[32];
  fmtTime(buf, sizeof buf, 83000);   CHECK(!strcmp(buf, "1:23"));
  fmtTime(buf, sizeof buf, 3723000); CHECK(!strcmp(buf, "1:02:03"));
  fmtTime(buf, sizeof buf, 0);       CHECK(!strcmp(buf, "0:00"));
  fmtMB(buf, sizeof buf, 9800);      CHECK(!strcmp(buf, "9.6G"));
  fmtMB(buf, sizeof buf, 512);       CHECK(!strcmp(buf, "512M"));
  fmtMB(buf, sizeof buf, NAN);       CHECK(!strcmp(buf, "--"));
  CHECK(pctColor(10) == C_GREEN && pctColor(60) == C_YELLOW && pctColor(85) == C_RED && pctColor(NAN) == C_DIM);
  CHECK(barPx(50, 200) == 100 && barPx(150, 200) == 200 && barPx(-5, 200) == 0 && barPx(NAN, 200) == 0);

  // --- настоящие сообщения агента (если передан файл)
  if (argc > 1) {
    std::ifstream f(argv[1]);
    std::string line;
    int cnt = 0, tracks = 0, metricsN = 0, vols = 0;
    while (std::getline(f, line)) {
      if (!parse(line.c_str(), doc)) { printf("FAIL: не разобралась строка агента: %s\n", line.c_str()); fails++; continue; }
      cnt++;
      Msg mt = msgType(doc["t"]);
      if (mt == Msg::Track) { Track x; applyTrack(doc, x, 0); tracks++; CHECK(x.valid && x.title[0]); }
      else if (mt == Msg::Metrics) { Metrics x; applyMetrics(doc, x); metricsN++; CHECK(!isnan(x.ram_pct) && !isnan(x.disk_pct) && !isnan(x.cpu_pct)); }
      else if (mt == Msg::Volume) { Volume x; applyVolume(doc, x); vols++; CHECK(x.valid); }
      else CHECK(mt != Msg::Unknown);
    }
    printf("сообщений агента разобрано: %d (track %d, metrics %d, volume %d)\n", cnt, tracks, metricsN, vols);
    CHECK(tracks > 0 && metricsN > 0 && vols > 0);
  }

  printf(fails ? "ПРОВАЛЕНО: %d\n" : "Все проверки прошли.\n", fails);
  return fails ? 1 : 0;
}
