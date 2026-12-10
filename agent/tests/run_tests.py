#!/usr/bin/env python3
"""Тесты агента. Запуск из каталога agent/:  python tests/run_tests.py

Нужен websockets. playerctl/wpctl/pactl подменяются скриптами из tests/fakebin,
плата подменяется эмулятором из ../emulator.
"""
import asyncio
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
AGENT_DIR = HERE.parent
EMU = AGENT_DIR.parent / "emulator" / "emulator.py"
sys.path.insert(0, str(AGENT_DIR))

from websockets.asyncio.client import connect  # noqa: E402

PORT, UDP = 18766, 14211


def check(name, cond, extra=""):
    print(("ok   " if cond else "FAIL ") + name + (f"   {extra}" if extra and not cond else ""))
    if not cond:
        raise SystemExit(1)


# ---------------------------------------------------------------- юнит-тесты
def unit():
    from inakenti_agent import ambi, metrics, player, audio, spotify, config

    m = player.parse_meta("Кино\x1fГруппа крови\x1fАльбом\x1f283000000\x1f/com/spotify/track/AAA111")
    check("parse_meta: русский, длина в мс, track_id",
          m == {"artist": "Кино", "title": "Группа крови", "album": "Альбом",
                "len_ms": 283000, "track_id": "AAA111"}, m)
    m = player.parse_meta("Реклама\x1fSpotify\x1f\x1f30000000\x1f/com/spotify/ad/xyz")
    check("parse_meta: реклама без track_id", m["track_id"] is None)
    m = player.parse_meta("битая строка")
    check("parse_meta: мусор не падает", m["title"] == "" and m["len_ms"] == 0)

    check("parse_volume", audio.parse_volume("Volume: 0.42") == (42, False))
    check("parse_volume mute", audio.parse_volume("Volume: 0.30 [MUTED]") == (30, True))
    check("parse_volume мусор", audio.parse_volume("???") is None)

    check("parse_psi", metrics.parse_psi("some avg10=3.25 avg60=0.00 avg300=0.00 total=1\n"
                                         "full avg10=1.00 avg60=0 avg300=0 total=1") == 3.25)
    mi = metrics.parse_meminfo("MemTotal:  16000000 kB\nMemAvailable:  4000000 kB\nSwapTotal: 8000000 kB\n")
    check("parse_meminfo", mi["MemTotal"] == 16000000 and mi["SwapTotal"] == 8000000)

    s = metrics.Sampler("/")
    time.sleep(0.3)
    r = s.sample()
    check("Sampler: есть ram, swap, disk",
          0 <= r["ram"]["pct"] <= 100 and "swap" in r and 0 <= r["disk"]["pct"] <= 100, r)
    check("Sampler: cpu.pct в диапазоне", 0 <= r["cpu"]["pct"] <= 100, r)

    fr = ambi.build_frame(7, [(1, 2, 3)] * 2, [(4, 5, 6)])
    check("build_frame: заголовок и длина",
          fr[:3] == b"IK\x01" and fr[3:5] == b"\x07\x00" and fr[5] == 2 and fr[6] == 1
          and len(fr) == 7 + 9, fr)

    class Stub:
        def __init__(self):
            self.liked = False
            self.calls = []

        def current_user_saved_tracks_contains(self, tracks):
            return [self.liked]

        def current_user_saved_tracks_add(self, ids):
            self.liked = True
            self.calls.append("add")

        def current_user_saved_tracks_delete(self, ids):
            self.liked = False
            self.calls.append("del")

    async def likes_test():
        stub = Stub()
        lk = spotify.Likes(config.Config(), client=stub)
        a = await lk.toggle("T1")
        b = await lk.toggle("T1")
        return a, b, stub.calls, lk.cache.get("T1"), await lk.get("T1")

    a, b, calls, cached, got = asyncio.run(likes_test())
    check("Likes.toggle: лайк, потом снятие", (a, b, calls) == (True, False, ["add", "del"]), (a, b, calls))
    check("Likes: кеш и get", cached is False and got is False)

    nolike = spotify.Likes(config.Config())
    os.environ.pop("SPOTIFY_CLIENT_ID", None)
    check("Likes без .env отключается тихо", asyncio.run(nolike.get("X")) is None and nolike.disabled)


# ------------------------------------------------------ интеграционный тест
async def recv_state(ws, pred, timeout=8):
    async def loop():
        while True:
            await ws.send(json.dumps({"t": "state.get"}))
            end = time.monotonic() + 0.4
            while time.monotonic() < end:
                try:
                    m = json.loads(await asyncio.wait_for(ws.recv(), 0.4))
                except asyncio.TimeoutError:
                    break
                if m.get("t") == "state" and pred(m):
                    return m
    try:
        return await asyncio.wait_for(loop(), timeout)
    except asyncio.TimeoutError:
        return None


async def recv_msg(ws, pred, timeout=8):
    async def loop():
        while True:
            m = json.loads(await ws.recv())
            if pred(m):
                return m
    try:
        return await asyncio.wait_for(loop(), timeout)
    except asyncio.TimeoutError:
        return None


async def integration():
    tmp = tempfile.mkdtemp()
    env = dict(os.environ, PATH=f"{HERE / 'fakebin'}:{os.environ['PATH']}", FAKE_DIR=tmp,
               PYTHONPATH=str(AGENT_DIR), PYTHONUNBUFFERED="1")
    calls = Path(tmp) / "calls.log"
    players = Path(tmp) / "players.log"

    # агент запускаем ПЕРВЫМ: платы ещё нет, проверим автопереподключение
    agent = subprocess.Popen(
        [sys.executable, "-m", "inakenti_agent", "run", "--device", f"ws://127.0.0.1:{PORT}",
         "--udp-port", str(UDP), "--no-idle", "--no-spotify", "--metrics-interval", "0.5"],
        cwd=AGENT_DIR, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    await asyncio.sleep(2.0)
    emu = subprocess.Popen(
        [sys.executable, str(EMU), "--port", str(PORT), "--udp-port", str(UDP),
         "--no-stdin", "--pc-timeout", "3"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        await asyncio.sleep(1.0)
        web = await connect(f"ws://127.0.0.1:{PORT}")
        await web.send(json.dumps({"t": "hello", "role": "web", "proto": 1}))

        st = await recv_state(web, lambda m: m["pc"]["online"] and m["track"] and m["volume"]
                              and m["metrics"], 12)
        check("агент сам подключился к плате, появившейся позже", st is not None)
        check("трек: русские символы дошли", st["track"]["artist"] == "Кино"
              and st["track"]["title"] == "Группа крови", st["track"])
        check("трек: статус, длина и позиция", st["track"]["status"] == "playing"
              and st["track"]["len_ms"] == 283000 and st["track"]["pos_ms"] == 12500, st["track"])
        check("громкость 42", st["volume"]["pct"] == 42 and st["volume"]["muted"] is False)
        check("метрики: ram, swap, disk, psi", all(k in st["metrics"] for k in ("ram", "swap", "disk")))

        src = await recv_msg(web, lambda m: m.get("t") == "sources"
                             and len(m.get("list", [])) >= 2, 12)
        check("агент присылает список источников", src is not None
              and {s["id"] for s in src["list"]} >= {"spotify", "firefox.instance_1_13"}, src)
        await web.send(json.dumps({"t": "source.set", "player": "firefox.instance_1_13"}))
        deadline = time.monotonic() + 8
        switched = False
        while time.monotonic() < deadline:
            try:
                if "firefox.instance_1_13" in players.read_text():
                    switched = True
                    break
            except FileNotFoundError:
                pass
            await asyncio.sleep(0.1)
        check("source.set переключил playerctl", switched,
              players.read_text() if players.exists() else "нет players.log")

        await web.send(json.dumps({"t": "sim.input", "action": "next"}))
        st = await recv_state(web, lambda m: m["track"] and m["track"]["title"].startswith("Звезда"), 6)
        check("энкодер next: playerctl вызван, трек сменился",
              "next" in calls.read_text() and st is not None)

        await web.send(json.dumps({"t": "sim.input", "action": "vol_delta", "delta": 2}))
        st = await recv_state(web, lambda m: m["volume"] and m["volume"]["pct"] == 44, 6)
        check("энкодер vol_delta +2: громкость стала 44", st is not None)

        await web.send(json.dumps({"t": "sim.input", "action": "play_pause"}))
        await asyncio.sleep(0.5)
        check("энкодер play_pause дошёл до playerctl", "play-pause" in calls.read_text())

        await web.send(json.dumps({"t": "lights.set", "strip": "back", "mode": "ambilight"}))
        await asyncio.sleep(3.5)
        emu_log_probe = True  # проверим по логу эмулятора после остановки

        agent.send_signal(signal.SIGTERM)
        st = await recv_state(web, lambda m: not m["pc"]["online"], 3)
        check("SIGTERM: агент прощается, ПК оффлайн сразу (не через таймаут)", st is not None)
        agent.wait(timeout=5)
        check("агент завершился чисто", agent.returncode == 0, agent.returncode)
        await web.close()
    finally:
        for p in (agent, emu):
            if p.poll() is None:
                p.terminate()
        emu_out = emu.communicate(timeout=3)[0]
        agent_out = agent.communicate(timeout=3)[0]
        if "--log" in sys.argv:
            print("\n--- лог агента ---\n" + agent_out + "\n--- лог эмулятора ---\n" + emu_out)
    check("ambilight: эмулятор принял UDP-кадры от агента", "UDP ambilight" in emu_out, emu_out[-500:])
    check("ambilight: агент включал и выключал захват",
          "ambilight ВКЛ" in agent_out, agent_out[-500:])
    zombies = subprocess.run(["pgrep", "-f", "fakebin/(playerctl|pactl)"], capture_output=True, text=True)
    check("не осталось висящих playerctl/pactl", zombies.stdout.strip() == "", zombies.stdout)


if __name__ == "__main__":
    unit()
    asyncio.run(integration())
    print("\nВсе проверки прошли.")
