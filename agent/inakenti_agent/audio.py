"""Громкость системы через PipeWire (wpctl); события через pactl subscribe."""
from __future__ import annotations

import asyncio
import logging
import re
from typing import Awaitable, Callable

from .proc import run_cmd, stream_lines

log = logging.getLogger("audio")
SINK = "@DEFAULT_AUDIO_SINK@"
_VOL = re.compile(r"Volume:\s*([0-9.]+)")


def parse_volume(out: str) -> tuple[int, bool] | None:
    m = _VOL.search(out)
    if not m:
        return None
    return round(float(m.group(1)) * 100), "[MUTED]" in out


class Audio:
    def __init__(self, on_volume: Callable[[int, bool], Awaitable[None]]):
        self.on_volume = on_volume
        self.last: tuple[int, bool] | None = None
        self._kick = asyncio.Event()

    async def read(self) -> tuple[int, bool] | None:
        rc, out = await run_cmd("wpctl", "get-volume", SINK)
        return parse_volume(out) if rc == 0 else None

    async def change(self, delta: int):
        n = abs(int(delta))
        sign = "+" if delta > 0 else "-"
        rc, _ = await run_cmd("wpctl", "set-volume", "-l", "1.0", SINK, f"{n}%{sign}")
        if rc == 127:       # нет wpctl, пробуем pulse-совместимый pactl
            rc, _ = await run_cmd("pactl", "set-sink-volume", "@DEFAULT_SINK@", f"{sign}{n}%")
        if rc not in (0,):
            log.warning("не удалось изменить громкость (код %s)", rc)
        self._kick.set()

    async def refresh(self):
        v = await self.read()
        if v is not None and v != self.last:
            self.last = v
            await self.on_volume(*v)

    async def _watch(self):
        try:
            async for line in stream_lines("pactl", "subscribe"):
                if " on sink #" in line or " on server" in line:
                    self._kick.set()
        except FileNotFoundError:
            log.info("pactl нет, громкость опрашивается раз в 2 с")

    async def run(self):
        w = asyncio.create_task(self._watch())
        try:
            await self.refresh()
            while True:
                try:
                    await asyncio.wait_for(self._kick.wait(), 2)   # 2 с это запасной опрос
                except asyncio.TimeoutError:
                    pass
                await asyncio.sleep(0.05)
                self._kick.clear()
                await self.refresh()
        finally:
            w.cancel()
            await asyncio.gather(w, return_exceptions=True)           # дождаться завершения pactl
