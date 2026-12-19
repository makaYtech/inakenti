"""Ambilight: захват экрана, сэмплирование зон и отправка UDP-кадров на плату."""
from __future__ import annotations

import asyncio
import colorsys
import logging
import socket
import time
from typing import Awaitable, Callable

from .capture import (CaptureError, GrimCapture, ScreenCapture, choose_output,
                      find_screencap, niri_outputs, sample_zones)
from .config import Config

log = logging.getLogger("ambi")
PROTO = 1
# Плата-лент перерисовывает ленту раз в LIGHT_FRAME_MS (33 мс), поэтому
# кадры чаще ~30/с всё равно не попадут на ленту — только сожгут CPU и сеть.
# Касается и реального захвата, и тестового источника --ambi fake.
MAX_RENDER_FPS = 30

DEFAULTS = {
    "output": "auto",
    "sample": "bottom",
    "bottom_pct": 35,
    "zones": 49,
    "reverse": True,
    "fps": 30,
    "max_width": 480,
}


def build_frame(seq: int, left: list[tuple[int, int, int]], right: list[tuple[int, int, int]]) -> bytes:
    head = b"IK" + bytes([PROTO]) + (seq & 0xFFFF).to_bytes(2, "little") + bytes([len(left), len(right)])
    return head + bytes(c for rgb in (*left, *right) for c in rgb)


class Ambi:
    def __init__(self, cfg: Config, on_status: Callable[[dict], Awaitable[None]] | None = None):
        self.cfg = cfg
        self.on_status = on_status
        self.config = dict(DEFAULTS)
        self._task: asyncio.Task | None = None
        self._on = False
        self._zones = int(DEFAULTS["zones"])
        self._status: tuple[bool, str, str | None] | None = None
        self._lock = asyncio.Lock()
        # Куда слать IK: плата-лент, если известна, иначе кеша (одна плата).
        self.target = cfg.leds_ip or cfg.host
        self._target_from_cache = False
        # Сквозной счётчик кадров: перезапуск задачи (смена настроек, ошибка
        # захвата) не должен сбрасывать seq в 0 — иначе плата-лент считает
        # новые кадры старыми и на 2 с гасит ленту.
        self._seq = 0

    # ------------------------------------------------------------ управление
    async def apply(self, msg: dict):
        on = bool(msg.get("on"))
        self._zones = max(1, min(64, int(msg.get("left", {}).get("zones") or self.config["zones"])))
        self._on = on
        await self._restart()

    async def set_config(self, raw) -> None:
        if not isinstance(raw, dict):
            return
        old = dict(self.config)
        if isinstance(raw.get("output"), str) and raw["output"].strip():
            self.config["output"] = raw["output"].strip()[:31]
        if raw.get("sample") in ("stripes", "bottom", "average"):
            self.config["sample"] = raw["sample"]
        for key, lo, hi in (("bottom_pct", 5, 100), ("zones", 1, 64),
                            ("fps", 1, 60), ("max_width", 320, 1280)):
            try:
                v = int(raw[key])
            except (KeyError, TypeError, ValueError):
                continue
            self.config[key] = max(lo, min(hi, v))
        if isinstance(raw.get("reverse"), bool):
            self.config["reverse"] = raw["reverse"]

        capture_changed = any(old[k] != self.config[k] for k in
                              ("output", "sample", "bottom_pct", "max_width"))
        if self._on and capture_changed:
            log.info("настройки захвата изменились, перезапускаю backend")
            await self._restart()
        elif self._on and old["fps"] != self.config["fps"]:
            # Период пересчитывается в цикле, перезапуск не нужен, но проще
            # применить сразу и не спорить с текущим sleep.
            await self._restart()

    async def set_target(self, host: str | None) -> None:
        """Кеша нашла плату-лент и прислала её адрес.

        Явный --leds-ip / INAKENTI_LED_IP имеет приоритет: автоопределение
        не должно перебивать настройку пользователя.
        """
        host = (host or "").strip()
        if not host or self.cfg.leds_ip or host == self.target:
            return
        log.info("плата-лент: %s, кадры ambilight пойдут напрямую", host)
        self.target = host
        self._target_from_cache = True
        if self._on:
            await self._restart()

    async def probe(self) -> None:
        """Короткая проверка backend без запуска постоянного захвата."""
        if self._on:
            await self._set_status(True, self._backend_hint(), None)
            return
        try:
            outs = await niri_outputs()
            out, _ = choose_output(outs, self.config["output"])
            if not out:
                raise CaptureError("output_not_found", "нет включённых выходов")
            if self.cfg.ambi == "fake":
                await self._set_status(True, "fake", None)
                return
            cap = await self._make_capture(out)
            try:
                await cap.grab()
            finally:
                await cap.close()
            await self._set_status(True, cap.backend, None)
        except CaptureError as e:
            await self._set_status(False, None, e.code)
        except Exception as e:
            log.warning("проверка ambilight: %s: %s", type(e).__name__, e)
            await self._set_status(False, None, "capture_unavailable")

    async def stop(self):
        self._on = False
        await self._restart()

    async def _restart(self):
        async with self._lock:
            task = self._task
            self._task = None
            if task:
                task.cancel()
                try:
                    await task
                except asyncio.CancelledError:
                    pass
            if not self._on:
                return
            if self.cfg.ambi == "off":
                log.info("плата просит ambilight, но он выключен флагом --ambi off")
                return
            self._task = asyncio.create_task(self._run(self._zones))

    def _backend_hint(self) -> str:
        if self.cfg.ambi == "fake":
            return "fake"
        want = (self.cfg.capture or "auto").lower()
        if want != "grim" and find_screencap():
            return "screencap"
        return "grim"

    def _capture_fps(self) -> int:
        return max(1, min(int(self.config["fps"]), MAX_RENDER_FPS))

    async def _make_capture(self, out):
        """Выбрать backend: screencap (быстрый) или grim (запасной)."""
        want = (self.cfg.capture or "auto").lower()
        if want != "grim":
            exe = find_screencap()
            if exe:
                cap = ScreenCapture(out, self.config["max_width"], self.config["sample"],
                                    self.config["bottom_pct"], self._capture_fps(), exe)
                try:
                    await cap.grab()          # убеждаемся, что backend реально отдаёт кадр
                    return cap
                except CaptureError as e:
                    log.warning("ambilight: screencap не пошёл (%s), беру grim",
                                e.detail or e.code)
                    await cap.close()
            elif want == "screencap":
                log.warning("ambilight: screencap не собран (agent/native/build.sh), беру grim")
        return GrimCapture(out, self.config["max_width"], self.config["sample"],
                           self.config["bottom_pct"])

    async def _set_status(self, ok: bool, backend: str | None, error: str | None):
        key = (ok, backend or "", error or "")
        if key == self._status:
            return
        self._status = key
        if self.on_status:
            try:
                await self.on_status({"t": "ambi.status", "ok": ok,
                                      "backend": backend, "error": error})
            except Exception:
                log.debug("не удалось отправить ambi.status", exc_info=True)

    # ------------------------------------------------------------ циклы
    async def _run(self, zones: int):
        if self.cfg.ambi == "fake":
            await self._run_fake(zones)
        else:
            await self._run_real(zones)

    async def _udp_socket(self) -> tuple[socket.socket, tuple]:
        loop = asyncio.get_running_loop()
        infos = await loop.getaddrinfo(self.target, self.cfg.udp_port,
                                       family=socket.AF_INET, type=socket.SOCK_DGRAM)
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setblocking(False)
        return sock, infos[0][4]

    # ------------------------------------------------------------ настоящий захват
    async def _run_real(self, zones: int):
        sock = None
        cap = None
        try:
            sock, addr = await self._udp_socket()
        except OSError as e:
            log.warning("ambilight: не смог открыть UDP: %s", e)
            await self._set_status(False, None, "capture_unavailable")
            return

        warned = False
        try:
            while True:
                try:
                    outs = await niri_outputs()
                    out, substituted = choose_output(outs, self.config["output"])
                    if not out:
                        raise CaptureError("output_not_found", "нет включённых выходов")
                    if substituted and not warned:
                        log.warning("ambilight: захватываю %s (%dx%d), а не %s",
                                    out.name, out.w, out.h, self.config["output"])
                        warned = True
                    cap = await self._make_capture(out)
                    log.info("ambilight: %s, выход %s (%dx%d), %s, %d зон",
                             cap.backend, out.name, out.w, out.h, self.config["sample"], zones)
                    await self._set_status(True, cap.backend, None)

                    try:
                        while True:
                            target = 1.0 / self._capture_fps()
                            t0 = time.monotonic()
                            frame = await cap.grab()
                            cols = sample_zones(frame, zones, self.config["sample"],
                                                self.config["bottom_pct"])
                            try:
                                sock.sendto(build_frame(self._seq, cols, []), addr)
                            except (BlockingIOError, OSError):
                                pass
                            self._seq = (self._seq + 1) & 0xFFFF
                            delay = target - (time.monotonic() - t0)
                            if delay > 0:
                                await asyncio.sleep(delay)
                    finally:
                        await cap.close()
                        cap = None
                except asyncio.CancelledError:
                    raise
                except CaptureError as e:
                    log.warning("ambilight: %s (%s), повтор через 2 с", e.code, e.detail or "")
                    await self._set_status(False, None, e.code)
                    await asyncio.sleep(2)
                except OSError as e:
                    log.warning("ambilight: сеть/захват упали: %s, повтор через 2 с", e)
                    await self._set_status(False, None, "capture_unavailable")
                    await asyncio.sleep(2)
                except Exception as e:
                    log.warning("ambilight: %s: %s, повтор через 2 с", type(e).__name__, e)
                    await self._set_status(False, None, "capture_unavailable")
                    await asyncio.sleep(2)
        finally:
            if cap is not None:
                await cap.close()
            if sock is not None:
                sock.close()

    # ------------------------------------------------------------ фейковый источник
    async def _run_fake(self, zones: int):
        sock = None
        try:
            sock, addr = await self._udp_socket()
            await self._set_status(True, "fake", None)
            t0 = time.monotonic()
            total = max(zones, 1)
            while True:
                t = time.monotonic() - t0
                cols = [tuple(int(255 * x) for x in colorsys.hsv_to_rgb((t * 0.15 + i / total) % 1, 1, 1))
                        for i in range(total)]
                try:
                    sock.sendto(build_frame(self._seq, cols, []), addr)
                except (BlockingIOError, OSError):
                    pass
                self._seq = (self._seq + 1) & 0xFFFF
                await asyncio.sleep(1.0 / self._capture_fps())
        finally:
            if sock:
                sock.close()
