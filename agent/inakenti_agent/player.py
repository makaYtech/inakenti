"""Плеер через playerctl (MPRIS). Русские названия приходят из MPRIS как есть, в UTF-8."""
from __future__ import annotations

import asyncio
import logging
import time
from typing import Awaitable, Callable

from .proc import run_cmd, stream_lines

log = logging.getLogger("player")

SEP = "\x1f"
FMT = SEP.join(["{{artist}}", "{{title}}", "{{album}}", "{{mpris:length}}", "{{mpris:trackid}}"])
TRACK_PREFIX = "/com/spotify/track/"


def parse_meta(line: str) -> dict:
    """Разобрать строку FMT. Пустые или битые поля дают пустые значения."""
    parts = line.split(SEP)
    parts += [""] * (5 - len(parts))
    artist, title, album, length, trackid = parts[:5]
    try:
        len_ms = int(length) // 1000          # mpris:length в микросекундах
    except ValueError:
        len_ms = 0
    tid = trackid[len(TRACK_PREFIX):] if trackid.startswith(TRACK_PREFIX) else None
    return {"artist": artist, "title": title, "album": album, "len_ms": len_ms, "track_id": tid}


class Player:
    def __init__(self, name: str, on_track: Callable[[dict], Awaitable[None]]):
        self.name = name
        self.on_track = on_track
        self._kick = asyncio.Event()
        self._last_key = None

    def kick(self):
        """Попросить пересчитать состояние как можно скорее (после нашей команды)."""
        self._kick.set()

    def select(self, name: str):
        """Переключить MPRIS-плеер. Цикл run сам перезапустит наблюдателей."""
        if not name or name == self.name:
            return
        log.info("источник: %s -> %s", self.name, name)
        self.name = name
        self._last_key = None
        self._kick.set()

    async def control(self, action: str):
        rc, _ = await run_cmd("playerctl", "-p", self.name, action)
        if rc == 127:
            log.error("playerctl не найден")
        self.kick()

    async def _watch(self, name: str, *args: str):
        """Следить за событиями одного playerctl; любая строка = «что-то изменилось»."""
        warned = False
        while self.name == name:
            try:
                async for _ in stream_lines("playerctl", "-p", name, "--follow", *args):
                    self._kick.set()
                warned = False
            except FileNotFoundError:
                log.error("playerctl не найден, плеер отключён")
                return
            if self.name != name:
                return
            if not warned:
                log.info("playerctl --follow завершился (плеер не запущен?), перезапуск через 3 с")
                warned = True
            await asyncio.sleep(3)

    async def refresh(self, force: bool = False):
        name = self.name
        rc, out = await run_cmd("playerctl", "-p", name, "metadata", "--format", FMT)
        if name != self.name:
            return
        if rc != 0 or not out:
            snap = {"artist": "", "title": "", "album": "", "len_ms": 0, "track_id": None,
                    "status": "stopped", "pos_ms": 0}
        else:
            snap = parse_meta(out)
            _, st = await run_cmd("playerctl", "-p", name, "status")
            snap["status"] = {"Playing": "playing", "Paused": "paused"}.get(st, "stopped")
            pos = 0
            if snap["status"] != "stopped":
                _, p = await run_cmd("playerctl", "-p", name, "position")
                try:
                    pos = int(float(p) * 1000)
                except ValueError:
                    pos = 0
            snap["pos_ms"] = pos
        if name != self.name:
            return
        key = (name, snap["status"], snap["artist"], snap["title"], snap["album"],
               snap["len_ms"], snap["track_id"])
        if force or key != self._last_key:
            self._last_key = key
            await self.on_track(snap)

    async def run(self):
        # Внешний цикл перезапускает наблюдателей при смене источника.
        while True:
            name = self.name
            watchers = [asyncio.create_task(self._watch(name, "metadata", "--format", FMT)),
                        asyncio.create_task(self._watch(name, "status"))]
            try:
                await self.refresh(force=True)
                last_periodic = time.monotonic()
                while self.name == name:
                    try:
                        await asyncio.wait_for(self._kick.wait(), 10)
                    except asyncio.TimeoutError:
                        pass
                    await asyncio.sleep(0.1)       # склеить пачку событий
                    self._kick.clear()
                    if self.name != name:
                        break
                    periodic = time.monotonic() - last_periodic >= 10
                    if periodic:
                        last_periodic = time.monotonic()
                    await self.refresh(force=periodic)   # раз в 10 с поправляем позицию
            finally:
                for w in watchers:
                    w.cancel()
                await asyncio.gather(*watchers, return_exceptions=True)
