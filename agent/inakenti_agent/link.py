"""Соединение с платой: WebSocket-клиент с автопереподключением."""
from __future__ import annotations

import asyncio
import json
import logging
from typing import Awaitable, Callable

from websockets.asyncio.client import connect
from websockets.exceptions import WebSocketException

log = logging.getLogger("link")
PROTO = 1


class Link:
    def __init__(self, url: str,
                 on_message: Callable[[dict], Awaitable[None]],
                 on_connect: Callable[[], Awaitable[None]]):
        self.url = url
        self.on_message = on_message
        self.on_connect = on_connect
        self.ws = None

    @property
    def connected(self) -> bool:
        return self.ws is not None

    async def send(self, msg: dict) -> bool:
        ws = self.ws
        if ws is None:
            return False
        try:
            await ws.send(json.dumps(msg, ensure_ascii=False, separators=(",", ":")))
            return True
        except WebSocketException:
            return False

    async def run(self):
        backoff = 1.0
        warned = False
        while True:
            try:
                async with connect(self.url, open_timeout=5, ping_interval=10,
                                   ping_timeout=10, max_size=2 ** 20) as ws:
                    await ws.send(json.dumps({"t": "hello", "role": "agent",
                                              "proto": PROTO, "name": "desktop"}))
                    first = json.loads(await asyncio.wait_for(ws.recv(), 5))
                    if first.get("t") != "hello":
                        raise WebSocketException(f"ожидался hello, пришло {first}")
                    self.ws = ws
                    backoff, warned = 1.0, False
                    log.info("подключено к плате %s (fw %s)", self.url, first.get("fw"))
                    await self.on_connect()
                    async for raw in ws:
                        try:
                            msg = json.loads(raw)
                        except ValueError:
                            continue
                        if isinstance(msg, dict):
                            await self.on_message(msg)
            except (OSError, WebSocketException, asyncio.TimeoutError, ValueError) as e:
                if not warned:
                    log.warning("нет связи с платой (%s: %s), буду пробовать снова", type(e).__name__, e)
                    warned = True
            finally:
                if self.ws is not None:
                    log.info("связь с платой потеряна")
                self.ws = None
            await asyncio.sleep(backoff)
            backoff = min(backoff * 2, 10.0)
