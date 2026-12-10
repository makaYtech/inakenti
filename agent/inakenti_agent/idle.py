"""Простой пользователя через swayidle (протокол ext-idle-notify, работает в niri)."""
from __future__ import annotations

import logging
from typing import Awaitable, Callable

from .proc import stream_lines

log = logging.getLogger("idle")


async def run(timeout_s: int, on_idle: Callable[[bool], Awaitable[None]]):
    try:
        async for line in stream_lines("swayidle", "-w", "timeout", str(timeout_s),
                                       "echo IDLE", "resume", "echo ACTIVE"):
            if line == "IDLE":
                await on_idle(True)
            elif line == "ACTIVE":
                await on_idle(False)
        log.warning("swayidle завершился, отслеживание простоя остановлено")
    except FileNotFoundError:
        log.warning("swayidle не найден, отслеживание простоя отключено (--no-idle уберёт это сообщение)")
