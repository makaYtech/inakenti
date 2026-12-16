"""Агент: связывает плеер, громкость, метрики, лайки, idle и ambilight с платой."""
from __future__ import annotations

import asyncio
import logging
import signal

from . import idle as idle_mod
from .ambi import Ambi
from .audio import Audio
from .config import Config
from .link import Link
from .metrics import Sampler
from .player import Player
from .proc import run_cmd
from .spotify import Likes

log = logging.getLogger("agent")

SOURCE_LABELS = {
    "spotify": "Spotify",
    "spotifast": "Spotifast",
    "TelegramDesktop": "Telegram",
}


def source_label(name: str) -> str:
    """Человеческое имя MPRIS-плеера для экрана платы."""
    if name in SOURCE_LABELS:
        return SOURCE_LABELS[name]
    if name.startswith("firefox.instance_"):
        return "Firefox " + name.split("instance_", 1)[1].replace("_", ".")
    if name.startswith("chromium.instance_"):
        return "Chromium " + name.split("instance_", 1)[1].replace("_", ".")
    if name.startswith("firefox"):
        return "Firefox"
    if name.startswith("chromium"):
        return "Chromium"
    return name


class Agent:
    def __init__(self, cfg: Config):
        self.cfg = cfg
        self.link = Link(cfg.device, self.on_message, self.on_connect)
        self.player = Player(cfg.player, self.on_track)
        self.audio = Audio(self.on_volume)
        self.sampler = Sampler(cfg.disk_path)
        self.likes = Likes(cfg) if cfg.use_spotify else None
        self.ambi = Ambi(cfg, self.on_ambi_status)
        self.last: dict = {}
        self.cur_tid: str | None = None
        self._like_task: asyncio.Task | None = None
        self._source_list: list[dict] = []
        self._sources_key = None

    # ---- отправка на плату (последнее значение запоминаем для переподключения) ----
    async def push(self, key: str, msg: dict):
        self.last[key] = msg
        await self.link.send(msg)

    async def on_connect(self):
        await self.refresh_sources(force=True)
        for key in ("track", "volume", "idle", "metrics", "ambi.status"):
            if key in self.last:
                await self.link.send(self.last[key])

    # ---- события от источников ----
    async def on_track(self, snap: dict):
        tid = snap.pop("track_id", None)
        changed = tid != self.cur_tid
        self.cur_tid = tid
        liked = self.likes.cache.get(tid) if (self.likes and tid) else None
        log.info("трек: %s - %s [%s]%s", snap["artist"], snap["title"], snap["status"],
                 "" if liked is None else (" ♥" if liked else ""))
        await self.push("track", {"t": "track", **snap, "liked": liked})
        if self.likes and tid and changed and tid not in self.likes.cache:
            if self._like_task:
                self._like_task.cancel()
            self._like_task = asyncio.create_task(self._fetch_like(tid))

    async def _fetch_like(self, tid: str):
        liked = await self.likes.get(tid)
        if liked is not None and self.cur_tid == tid and "track" in self.last:
            await self.push("track", {**self.last["track"], "liked": liked})

    async def on_volume(self, pct: int, muted: bool):
        log.info("громкость: %d%%%s", pct, " (mute)" if muted else "")
        await self.push("volume", {"t": "volume", "pct": pct, "muted": muted})

    async def on_ambi_status(self, msg: dict):
        if msg.get("ok"):
            log.info("ambilight: захват идёт (%s)", msg.get("backend"))
        else:
            log.warning("ambilight: захват не работает (%s)", msg.get("error"))
        await self.push("ambi.status", msg)

    async def on_idle(self, is_idle: bool):
        log.info("простой ПК: %s", "да" if is_idle else "нет")
        await self.push("idle", {"t": "idle", "idle": is_idle})

    # ---- источники музыки (MPRIS) ----
    async def refresh_sources(self, force: bool = False):
        """Спросить playerctl список плееров и, если он изменился, отправить на плату."""
        rc, out = await run_cmd("playerctl", "-l")
        names = [line.strip() for line in out.splitlines() if line.strip()] if rc == 0 else []
        if names and self.player.name not in names:
            preferred = next((n for n in ("spotify", "spotifast") if n in names), names[0])
            self.player.select(preferred)
        self._source_list = [{"id": n, "label": source_label(n)} for n in names]
        msg = {"t": "sources", "active": self.player.name, "list": self._source_list}
        key = (tuple((s["id"], s["label"]) for s in self._source_list), self.player.name)
        if force or key != self._sources_key:
            self._sources_key = key
            if names:
                log.info("источники: %s", ", ".join(s["label"] for s in self._source_list))
            await self.push("sources", msg)

    async def sources_loop(self):
        while True:
            await self.refresh_sources()
            await asyncio.sleep(2)

    async def on_source(self, player: str | None):
        if not isinstance(player, str) or not player:
            return
        known = {s["id"] for s in self._source_list}
        if known and player not in known:
            log.warning("плата просит неизвестный источник: %s", player)
            return
        log.info("источник с платы: %s", player)
        self.player.select(player)
        await self.refresh_sources(force=True)
        await self.player.refresh(force=True)

    # ---- команды от платы ----
    async def on_message(self, msg: dict):
        t = msg.get("t")
        if t == "input":
            await self.on_input(msg.get("action"), msg.get("delta"))
        elif t == "ambi":
            await self.ambi.apply(msg)
        elif t == "ambi.config":
            await self.ambi.set_config(msg.get("config"))
        elif t == "ambi.test":
            await self.ambi.probe()
        elif t == "metrics.config":
            await self.on_metrics_config(msg)
        elif t == "leds":
            # Кеша нашла плату-лент: шлём IK напрямую, минуя её.
            await self.ambi.set_target(msg.get("ip"))
        elif t == "source.set":
            await self.on_source(msg.get("player"))
        elif t == "error":
            log.warning("плата сообщает об ошибке: %s", msg)

    async def on_metrics_config(self, msg: dict):
        try:
            ms = int(msg.get("interval_ms"))
        except (TypeError, ValueError):
            return
        ms = max(500, min(10000, ms))
        self.cfg.metrics_interval = ms / 1000.0
        log.info("метрики: интервал %d мс", ms)

    async def on_input(self, action: str | None, delta):
        log.info("с платы: %s %s", action, "" if delta is None else delta)
        if action == "play_pause":
            await self.player.control("play-pause")
        elif action == "next":
            await self.player.control("next")
        elif action == "prev":
            await self.player.control("previous")
        elif action == "vol_delta" and isinstance(delta, int) and delta:
            await self.audio.change(delta)
        elif action == "like":
            await self.like_current()

    async def like_current(self):
        if not self.likes or not self.cur_tid:
            log.warning("лайк невозможен: нет Spotify или нет трека")
            return
        tid = self.cur_tid
        new = await self.likes.toggle(tid)
        if new is None:
            return
        log.info("лайк: %s", "поставлен" if new else "снят")
        if self.cur_tid == tid and "track" in self.last:
            await self.push("track", {**self.last["track"], "liked": new})

    # ---- циклы ----
    async def metrics_loop(self):
        while True:
            m = {"t": "metrics", **self.sampler.sample()}
            await self.push("metrics", m)            # это же и «признак жизни» для платы
            await asyncio.sleep(max(0.1, self.cfg.metrics_interval))

    async def supervise(self, name: str, fn):
        while True:
            try:
                await fn()
                return
            except asyncio.CancelledError:
                raise
            except Exception:
                log.exception("задача %s упала, перезапуск через 2 с", name)
                await asyncio.sleep(2)

    async def run(self):
        stop = asyncio.Event()
        loop = asyncio.get_running_loop()
        for sig in (signal.SIGINT, signal.SIGTERM):
            loop.add_signal_handler(sig, stop.set)
        jobs = {"link": self.link.run, "player": self.player.run,
                "audio": self.audio.run, "metrics": self.metrics_loop,
                "sources": self.sources_loop}
        if self.cfg.use_idle:
            jobs["idle"] = lambda: idle_mod.run(self.cfg.idle_timeout, self.on_idle)
        tasks = [asyncio.create_task(self.supervise(n, f)) for n, f in jobs.items()]
        log.info("агент запущен, плата: %s", self.cfg.device)
        await stop.wait()
        log.info("останавливаюсь")
        await self.link.send({"t": "bye"})           # плата сразу узнаёт, что ПК выключается
        await self.ambi.stop()
        for t in tasks:
            t.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
