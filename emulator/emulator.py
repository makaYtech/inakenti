#!/usr/bin/env python3
"""
Эмулятор платы inakenti (ESP32-S3).

Говорит по протоколу из docs/protocol.md и повторяет логику, которую потом
должна реализовать прошивка: сон, offline-таймаут ПК, приоритет DESK, лимит тока.
Нужен, чтобы писать и проверять ПК-агента и веб-интерфейс без железа.

Запуск:   python emulator.py
Команды вводятся прямо в терминале, список: help
"""
from __future__ import annotations

import argparse
import asyncio
import json
import sys
import time

from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

PROTO = 1

# --- модель ленты --------------------------------------------------------
LEDS = {"back": 50, "top": 43}                               # диодов на ленте
LED_MA_PER_CHANNEL = 20                                      # мА на полный канал
LED_IDLE_MA = 1                                              # мА на включённый диод
AMBI_MA = 30                                                 # средний ток на диод в ambilight
LIMIT_MA = 4000                                              # рабочий лимит БП 5 А с запасом
FW_MODES = ("off", "color", "rainbow", "chase", "breathe", "desk")
# ambilight пока есть только в эмуляторе: на железе это будущий режим.
MODES = {"back": FW_MODES + ("ambilight",), "top": FW_MODES}
CONFIG_KEYS = {
    "sleep_after_s": int,      # сон при отсутствии ПК и действий
    "lcd_brightness": int,     # 0..100
    "back.offset": int,        # калибровка: диодов до левого монитора
    "back.left_len": int,      # диодов под левым монитором
    "back.gap": int,           # диодов между мониторами
    "back.right_len": int,     # диодов под правым монитором
    "back.reverse": bool,      # направление ленты
}


def dumps(obj) -> str:
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":"))


def parse_color(value):
    """Имя цвета или #rrggbb -> (r, g, b); None если цвет неверный."""
    named = {"red": (255, 0, 0), "green": (0, 255, 0),
             "blue": (0, 0, 255), "white": (255, 255, 255)}
    if value in named:
        return named[value]
    if isinstance(value, str) and len(value) == 7 and value[0] == "#":
        try:
            return tuple(int(value[i:i + 2], 16) for i in (1, 3, 5))
        except ValueError:
            return None
    return None


def err(for_t, msg: str) -> str:
    return dumps({"t": "error", "for": for_t, "msg": msg})


class Device:
    def __init__(self, sleep_after: float, pc_timeout: float, verbose: bool):
        self.clients: dict = {}                  # ws -> role
        self.verbose = verbose
        self.pc_timeout = pc_timeout
        self.config = {"sleep_after_s": int(sleep_after), "lcd_brightness": 80,
                       "back.offset": 1, "back.left_len": 22, "back.gap": 4,
                       "back.right_len": 22, "back.reverse": False}
        self.lights = {
            "back": {"mode": "rainbow", "color": "white", "brightness": 60, "speed": 50},
            "top": {"mode": "color", "color": "white", "brightness": 100, "speed": 50},
        }
        self.track = None
        self.volume = None
        self.metrics = None
        self.sources: list[dict] = []
        self.source = ""
        self.pc_seen = False
        self.pc_online = False
        self.pc_idle = False
        self.last_pc = 0.0
        self.last_activity = time.monotonic()
        self.sleeping = False
        self._ambi_active = False
        self.udp_frames = 0
        self.udp_dropped = 0
        self.udp_seq = None

    # ---------- производные величины ----------
    def effective(self) -> dict:
        """Что реально горит с учётом idle ПК, offline ПК и сна."""
        out = {}
        for s, l in self.lights.items():
            mode = l["mode"]
            if mode == "ambilight" and (self.pc_idle or not self.pc_online):
                mode = "off"
            if self.sleeping and mode != "desk":
                mode = "off"
            out[s] = {**l, "mode": mode}
        return out

    def power(self, eff: dict) -> dict:
        need = {s: self.strip_need(s, l) for s, l in eff.items()}
        if eff["top"]["mode"] == "desk" and eff["back"]["mode"] != "desk":
            top = min(need["top"], LIMIT_MA)
            back = min(need["back"], LIMIT_MA - top)
        elif eff["back"]["mode"] == "desk" and eff["top"]["mode"] != "desk":
            back = min(need["back"], LIMIT_MA)
            top = min(need["top"], LIMIT_MA - back)
        else:
            total = need["top"] + need["back"]
            k = 1.0 if total <= LIMIT_MA else LIMIT_MA / total
            top, back = int(need["top"] * k), int(need["back"] * k)
        return {"top_ma": top, "back_ma": back, "total_ma": top + back,
                "budget_ma": LIMIT_MA,
                "limited": top < need["top"] or back < need["back"]}

    @staticmethod
    def strip_need(strip: str, l: dict) -> int:
        """Оценка тока ленты по режиму и цвету, как fillStrip() в прошивке."""
        n = LEDS[strip]
        mode = l["mode"]
        if mode == "off":
            return 0
        level = 1.0 if mode == "desk" else l.get("brightness", 50) / 100.0
        if mode == "desk":
            return n * (LED_IDLE_MA + 3 * LED_MA_PER_CHANNEL)
        if mode == "ambilight":
            return int(n * (LED_IDLE_MA + AMBI_MA * level))
        r, g, b = parse_color(l.get("color", "white")) or (255, 255, 255)
        channels = (r + g + b) / 255.0
        if mode == "rainbow":
            channels = 1.5                 # среднее по полному кругу оттенков
        elif mode == "chase":
            tail = n // 8 + 2
            level *= tail / n * 0.5        # хвост и его затухание
        elif mode == "breathe":
            level *= 0.58                  # среднее 40..255
        return int(n * (LED_IDLE_MA + channels * LED_MA_PER_CHANNEL * level))

    def ambi_active(self, eff=None) -> bool:
        eff = eff or self.effective()
        return eff["back"]["mode"] == "ambilight"

    def snapshot(self) -> dict:
        eff = self.effective()
        return {
            "t": "state",
            "pc": {"online": self.pc_online, "idle": self.pc_idle},
            "sleeping": self.sleeping,
            "lcd_on": not self.sleeping,
            "lights": self.lights,
            "effective": eff,
            "power": self.power(eff),
            "config": self.config,
            "track": self.track,
            "volume": self.volume,
            "metrics": self.metrics,
            "source": self.source,
        }

    def sources_msg(self) -> str:
        return dumps({"t": "sources", "active": self.source, "list": self.sources})

    # ---------- события ----------
    def log(self, text: str):
        print(f"[{time.strftime('%H:%M:%S')}] {text}", flush=True)

    async def send_to(self, role: str, text: str):
        for ws, r in list(self.clients.items()):
            if r == role:
                try:
                    await ws.send(text)
                except Exception:
                    pass

    async def broadcast_state(self):
        text = dumps(self.snapshot())
        for ws in list(self.clients):
            try:
                await ws.send(text)
            except Exception:
                pass

    def activity(self):
        self.last_activity = time.monotonic()
        self.sleeping = False

    def touch_pc(self):
        self.pc_seen = True
        self.last_pc = time.monotonic()
        if not self.pc_online:
            self.pc_online = True
            self.activity()
            self.log("ПК онлайн")

    async def refresh(self):
        """Разослать state и известить агента, если изменилась потребность в ambilight."""
        await self.broadcast_state()
        active = self.ambi_active()
        if active != self._ambi_active:
            self._ambi_active = active
            await self.send_to("agent", dumps({
                "t": "ambi", "on": active, "fps": 30,
                "left": {"zones": self.config["back.left_len"]},
                "right": {"zones": self.config["back.right_len"]}}))
            self.log(f"AMBI -> агенту: {'ВКЛ' if active else 'выкл'}")

    async def tick(self):
        while True:
            await asyncio.sleep(0.25)
            now = time.monotonic()
            changed = False
            if self.pc_online and (now - self.last_pc) >= self.pc_timeout:
                self.pc_online = False
                self.log("ПК ОФФЛАЙН (нет сообщений)")
                changed = True
            if (not self.pc_online and not self.sleeping and
                    now - self.last_activity > self.config["sleep_after_s"]):
                self.sleeping = True
                self.log("СОН: всё погашено, кроме DESK; подсветка экрана выкл")
                changed = True
            if changed:
                await self.refresh()

    # ---------- сообщения клиентов ----------
    async def handle(self, ws, role: str, msg: dict):
        t = msg.get("t")
        if role == "agent":
            was_online = self.pc_online
            self.touch_pc()
            if not was_online:
                await self.refresh()
        if t == "bye" and role == "agent":
            self.pc_seen = False
            self.pc_online = False
            self.log("агент попрощался: ПК оффлайн")
            await self.refresh()
        elif t == "track" and role == "agent":
            self.track = msg
            self.log(f"TRACK {msg.get('artist')} - {msg.get('title')} "
                     f"[{msg.get('status')}] like={msg.get('liked')}")
            await self.send_to("web", dumps(msg))
        elif t == "volume" and role == "agent":
            self.volume = msg
            self.log(f"VOLUME {msg.get('pct')}%{' (mute)' if msg.get('muted') else ''}")
            await self.send_to("web", dumps(msg))
        elif t == "metrics" and role == "agent":
            self.metrics = msg
            if self.verbose:
                self.log(f"METRICS {dumps(msg)}")
            await self.send_to("web", dumps(msg))
        elif t == "idle" and role == "agent":
            self.pc_idle = bool(msg.get("idle"))
            self.log(f"ПК {'простаивает' if self.pc_idle else 'активен'}")
            await self.refresh()
        elif t == "sources" and role == "agent":
            self.sources = list(msg.get("list") or [])
            self.source = msg.get("active") or self.source
            self.log(f"ИСТОЧНИКИ {[s.get('label') for s in self.sources]}, активен {self.source}")
            await self.send_to("web", self.sources_msg())
            await self.refresh()
        elif t == "source.set":
            player = msg.get("player")
            known = {s.get("id") for s in self.sources if isinstance(s, dict)}
            if not isinstance(player, str) or not player:
                await ws.send(err(t, "player: строка"))
            elif player not in known:
                await ws.send(err(t, "нет такого источника, дождись списка от агента"))
            else:
                self.source = player
                self.activity()
                self.log(f"ИСТОЧНИК -> {player}")
                if role != "agent":
                    await self.send_to("agent", dumps({"t": "source.set", "player": player}))
                await self.send_to("web", self.sources_msg())
                await self.refresh()
        elif t == "lights.set":
            problem = self.apply_lights(msg)
            if problem:
                await ws.send(err(t, problem))
            else:
                self.activity()
                await self.refresh()
        elif t == "config.set":
            key, val = msg.get("key"), msg.get("value")
            typ = CONFIG_KEYS.get(key)
            bad_bool = typ is int and isinstance(val, bool)
            problem = None
            if typ is None or not isinstance(val, typ) or bad_bool:
                problem = f"неизвестный ключ или неверный тип: {key}"
            elif key == "sleep_after_s" and not 10 <= val <= 86400:
                problem = "sleep_after_s: 10..86400"
            elif key == "lcd_brightness" and not 0 <= val <= 100:
                problem = "lcd_brightness: 0..100"
            if problem:
                await ws.send(err(t, problem))
            else:
                self.config[key] = val
                self.activity()
                self.log(f"CONFIG {key} = {val}")
                await self.refresh()
        elif t == "state.get":
            await ws.send(dumps(self.snapshot()))
            if role == "web":
                await ws.send(self.sources_msg())
        elif t == "sim.input":                     # только эмулятор: имитация энкодера для тестов
            await self.local_input(msg.get("action", ""), msg.get("delta"))
        else:
            await ws.send(err(t, "неизвестный тип сообщения или неверная роль"))

    def apply_lights(self, msg: dict):
        strip = msg.get("strip")
        if strip not in self.lights:
            return "strip должен быть back или top"
        cur = dict(self.lights[strip])
        if "mode" in msg:
            if msg["mode"] not in MODES[strip]:
                return f"для {strip} допустимы режимы {MODES[strip]}"
            cur["mode"] = msg["mode"]
        if "color" in msg:
            if parse_color(msg["color"]) is None:
                return "цвет: red/green/blue/white или #rrggbb"
            cur["color"] = msg["color"]
        for key in ("brightness", "speed"):
            if key in msg:
                v = msg[key]
                if not isinstance(v, int) or isinstance(v, bool) or not 0 <= v <= 100:
                    return f"{key}: целое 0..100"
                cur[key] = v
        self.lights[strip] = cur
        self.log(f"LIGHTS {strip}: {cur}")
        return None

    async def local_input(self, action: str, delta=None):
        """Действие с энкодера (в эмуляторе вводится с клавиатуры)."""
        self.activity()
        m = {"t": "input", "action": action}
        if delta is not None:
            m["delta"] = delta
        await self.send_to("agent", dumps(m))
        self.log(f"ENCODER {m}")
        await self.refresh()

    # ---------- UDP ambilight ----------
    def on_frame(self, data: bytes):
        # заголовок 7 байт: 'I' 'K' ver seq_lo seq_hi n_left n_right, дальше RGB
        if len(data) < 7 or data[:2] != b"IK" or data[2] != PROTO:
            self.udp_dropped += 1
            return
        seq = int.from_bytes(data[3:5], "little")
        nl, nr = data[5], data[6]
        if len(data) != 7 + 3 * (nl + nr) or not self.ambi_active():
            self.udp_dropped += 1
            return
        self.udp_frames += 1
        self.udp_seq = seq

    async def udp_report(self):
        last = 0
        while True:
            await asyncio.sleep(2)
            if self.udp_frames != last:
                self.log(f"UDP ambilight: {(self.udp_frames - last) / 2:.0f} кадр/с, "
                         f"seq={self.udp_seq}, отброшено всего {self.udp_dropped}")
                last = self.udp_frames


class UdpProto(asyncio.DatagramProtocol):
    def __init__(self, dev: Device):
        self.dev = dev

    def datagram_received(self, data, addr):
        self.dev.on_frame(data)


HELP = """\
Команды эмулятора (имитируют энкодер и веб):
  n / p / space / l      next / prev / play_pause / like
  + / -                  громкость +2 / -2 (вращение энкодера)
  back <off|color|rainbow|chase|breathe|desk|ambilight> [цвет] [яркость]
  top  <off|color|rainbow|chase|breathe|desk>          [цвет] [яркость]
  desk                   переключить DESK на верхней ленте
  status                 состояние и расчёт тока
  help, quit
"""


async def stdin_loop(dev: Device, stop: asyncio.Event):
    loop = asyncio.get_running_loop()
    print(HELP)
    while not stop.is_set():
        line = await loop.run_in_executor(None, sys.stdin.readline)
        if not line:
            return
        parts = line.split()
        if not parts:
            continue
        c = parts[0]
        if c in ("quit", "exit", "q"):
            stop.set()
        elif c == "help":
            print(HELP)
        elif c == "n":
            await dev.local_input("next")
        elif c == "p":
            await dev.local_input("prev")
        elif c == "space":
            await dev.local_input("play_pause")
        elif c == "l":
            await dev.local_input("like")
        elif c in ("+", "-"):
            await dev.local_input("vol_delta", 2 if c == "+" else -2)
        elif c in ("back", "top") and len(parts) >= 2:
            msg = {"strip": c, "mode": parts[1]}
            for a in parts[2:]:
                if a.isdigit():
                    msg["brightness"] = int(a)
                else:
                    msg["color"] = a
            problem = dev.apply_lights(msg)
            if problem:
                print("ошибка:", problem)
            else:
                dev.activity()
                await dev.refresh()
        elif c == "desk":
            new = "off" if dev.lights["top"]["mode"] == "desk" else "desk"
            dev.apply_lights({"strip": "top", "mode": new})
            dev.activity()
            await dev.refresh()
        elif c == "status":
            print(json.dumps(dev.snapshot(), ensure_ascii=False, indent=2))
        else:
            print("не понял, help")


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--udp-port", type=int, default=4210)
    ap.add_argument("--sleep-after", type=float, default=600, help="сек до сна (по умолч. 600)")
    ap.add_argument("--pc-timeout", type=float, default=5, help="сек тишины до 'ПК оффлайн'")
    ap.add_argument("--no-stdin", action="store_true")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    dev = Device(args.sleep_after, args.pc_timeout, args.verbose)
    stop = asyncio.Event()

    async def handler(ws):
        role = None
        try:
            async for raw in ws:
                try:
                    msg = json.loads(raw)
                    if not isinstance(msg, dict):
                        raise ValueError
                except ValueError:
                    await ws.send(err(None, "ожидался JSON-объект"))
                    continue
                if role is None:
                    ok = (msg.get("t") == "hello" and msg.get("proto") == PROTO
                          and msg.get("role") in ("agent", "web"))
                    if not ok:
                        await ws.send(err("hello", f"нужен hello с proto={PROTO}, role agent|web"))
                        await ws.close(1002)
                        return
                    role = msg["role"]
                    dev.clients[ws] = role
                    dev.log(f"клиент подключён: {role}")
                    await ws.send(dumps({"t": "hello", "role": "device",
                                         "proto": PROTO, "fw": "emulator"}))
                    if role == "agent":
                        dev.touch_pc()
                    await ws.send(dumps(dev.snapshot()))
                    if role == "web":
                        await ws.send(dev.sources_msg())
                    if role == "agent":
                        await dev.refresh()
                    continue
                await dev.handle(ws, role, msg)
        except ConnectionClosed:
            pass                                   # клиент ушёл без прощания, это нормально
        finally:
            if dev.clients.pop(ws, None) is not None:
                dev.log(f"клиент отключён: {role}")

    loop = asyncio.get_running_loop()
    await loop.create_datagram_endpoint(lambda: UdpProto(dev),
                                        local_addr=(args.host, args.udp_port))
    tasks = [asyncio.create_task(dev.tick()), asyncio.create_task(dev.udp_report())]
    if not args.no_stdin:
        tasks.append(asyncio.create_task(stdin_loop(dev, stop)))
    async with serve(handler, args.host, args.port):
        dev.log(f"эмулятор слушает ws://{args.host}:{args.port}  udp:{args.udp_port}")
        if args.no_stdin:
            await asyncio.Event().wait()
        else:
            await stop.wait()
    for t in tasks:
        t.cancel()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
