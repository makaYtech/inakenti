#!/usr/bin/env python3
"""Печатает настоящие сообщения, которые отправляет агент (его же код), по одному JSON на строку."""
import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "agent"))
from inakenti_agent import audio, metrics, player  # noqa: E402


def out(m):
    print(json.dumps(m, ensure_ascii=False, separators=(",", ":")))


meta = player.parse_meta("Кино\x1fЗвезда по имени Солнце\x1fЗвезда по имени Солнце\x1f225000000\x1f/com/spotify/track/BBB222")
meta.pop("track_id")
out({"t": "track", **meta, "status": "playing", "pos_ms": 12500, "liked": None})
out({"t": "track", **meta, "status": "paused", "pos_ms": 99000, "liked": True})
v = audio.parse_volume("Volume: 0.42 [MUTED]")
out({"t": "volume", "pct": v[0], "muted": v[1]})
s = metrics.Sampler("/")
time.sleep(0.3)
out({"t": "metrics", **s.sample()})
out({"t": "idle", "idle": True})
out({"t": "bye"})
