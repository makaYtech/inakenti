#!/usr/bin/env python3
"""Самотест: поднимает эмулятор и проверяет поведение по протоколу. Запуск: python selftest.py"""
import asyncio
import json
import socket
import subprocess
import sys
from pathlib import Path

from websockets.asyncio.client import connect

PORT, UDP = 18765, 14210
URI = f"ws://127.0.0.1:{PORT}"


async def recv_until(ws, pred, timeout=3):
    async def loop():
        while True:
            m = json.loads(await ws.recv())
            if pred(m):
                return m
    return await asyncio.wait_for(loop(), timeout)


async def hello(role):
    ws = await connect(URI)
    await ws.send(json.dumps({"t": "hello", "role": role, "proto": 1}))
    h = json.loads(await ws.recv())
    assert h["t"] == "hello" and h["role"] == "device", h
    st = await recv_until(ws, lambda m: m["t"] == "state")
    return ws, st


def check(name, cond, extra=""):
    print(("ok   " if cond else "FAIL ") + name + (f"   {extra}" if extra and not cond else ""))
    if not cond:
        raise SystemExit(1)


async def run():
    # плохая версия протокола отклоняется
    bad = await connect(URI)
    await bad.send(json.dumps({"t": "hello", "role": "agent", "proto": 99}))
    check("неверный proto отклоняется", json.loads(await bad.recv())["t"] == "error")

    agent, st = await hello("agent")
    web, _ = await hello("web")
    check("рукопожатие и первый state", st["pc"]["online"] is True)

    # трек доезжает до web
    await agent.send(json.dumps({"t": "track", "artist": "Кино", "title": "Группа крови",
                                 "status": "playing", "liked": False}))
    m = await recv_until(web, lambda m: m["t"] == "track")
    check("русский трек доезжает до web", m["title"] == "Группа крови")

    # источники: список от агента, выбор с web уходит агенту
    await agent.send(json.dumps({
        "t": "sources", "active": "spotify",
        "list": [{"id": "spotify", "label": "Spotify"},
                 {"id": "firefox.instance_1_13", "label": "Firefox 1.13"}]}))
    s = await recv_until(web, lambda m: m["t"] == "sources" and len(m.get("list", [])) == 2)
    check("sources доезжают до web", s["active"] == "spotify", s)
    await web.send(json.dumps({"t": "source.set", "player": "firefox.instance_1_13"}))
    s = await recv_until(agent, lambda m: m["t"] == "source.set"
                         and m["player"] == "firefox.instance_1_13")
    check("source.set от web идёт агенту", s["player"] == "firefox.instance_1_13", s)

    # DESK: верхняя в белый макс, задняя урезается лимитом
    await web.send(json.dumps({"t": "lights.set", "strip": "back", "mode": "color",
                               "color": "white", "brightness": 100}))
    await web.send(json.dumps({"t": "lights.set", "strip": "top", "mode": "desk"}))
    st = await recv_until(web, lambda m: m["t"] == "state" and
                          m["lights"]["top"]["mode"] == "desk")
    p = st["power"]
    check(f"DESK: top={p['top_ma']} мА, back={p['back_ma']} мА, в лимите 4000",
          p["top_ma"] == 43 * 61 and p["top_ma"] + p["back_ma"] <= 4000 and p["limited"])

    # неверные значения
    await web.send(json.dumps({"t": "lights.set", "strip": "top", "mode": "ambilight"}))
    e = await recv_until(web, lambda m: m["t"] == "error")
    check("top не умеет ambilight", e["for"] == "lights.set")

    # ambilight: агенту приходит ambi on, UDP принимается
    await web.send(json.dumps({"t": "lights.set", "strip": "top", "mode": "off"}))
    await web.send(json.dumps({"t": "lights.set", "strip": "back", "mode": "ambilight"}))
    a = await recv_until(agent, lambda m: m["t"] == "ambi")
    check("агенту пришёл ambi on с числом зон", a["on"] and a["left"]["zones"] == 22)

    # idle ПК гасит ambilight
    await agent.send(json.dumps({"t": "idle", "idle": True}))
    a = await recv_until(agent, lambda m: m["t"] == "ambi")
    check("idle ПК -> ambi off", a["on"] is False)
    await agent.send(json.dumps({"t": "idle", "idle": False}))
    a = await recv_until(agent, lambda m: m["t"] == "ambi")
    check("активность -> ambi on", a["on"] is True)

    # энкодер -> агенту
    # (в эмуляторе вводится с клавиатуры; здесь проверим только UDP)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for seq in range(5):
        frame = b"IK\x01" + seq.to_bytes(2, "little") + bytes([24, 24]) + bytes(3 * 48)
        s.sendto(frame, ("127.0.0.1", UDP))
    await asyncio.sleep(0.3)

    # DESK на месте, ambilight включён; агент прощается -> ПК оффлайн, ambilight гаснет
    await web.send(json.dumps({"t": "lights.set", "strip": "top", "mode": "desk"}))
    await agent.send(json.dumps({"t": "bye"}))
    st = await recv_until(web, lambda m: m["t"] == "state" and not m["pc"]["online"])
    check("bye -> ПК оффлайн, ambilight погас",
          st["effective"]["back"]["mode"] == "off" and st["effective"]["top"]["mode"] == "desk")

    # сон: через --sleep-after всё гаснет, кроме DESK
    await web.send(json.dumps({"t": "lights.set", "strip": "back", "mode": "color"}))
    st = await recv_until(web, lambda m: m["t"] == "state" and m["sleeping"], timeout=6)
    check("сон: задняя выкл, DESK горит, экран выкл",
          st["effective"]["back"]["mode"] == "off"
          and st["effective"]["top"]["mode"] == "desk" and st["lcd_on"] is False)

    # любое действие будит
    await web.send(json.dumps({"t": "lights.set", "strip": "back", "mode": "color"}))
    st = await recv_until(web, lambda m: m["t"] == "state" and not m["sleeping"])
    check("действие будит плату", st["effective"]["back"]["mode"] == "color")

    # конфиг
    await web.send(json.dumps({"t": "config.set", "key": "back.gap", "value": 6}))
    st = await recv_until(web, lambda m: m["t"] == "state" and m["config"]["back.gap"] == 6)
    check("config.set применяется", True)

    # offline по таймауту: новый агент молчит
    agent2, _ = await hello("agent")
    await recv_until(web, lambda m: m["t"] == "state" and m["pc"]["online"])
    st = await recv_until(web, lambda m: m["t"] == "state" and not m["pc"]["online"], timeout=5)
    check("тишина дольше pc-timeout -> ПК оффлайн", True)


def main():
    here = Path(__file__).parent
    proc = subprocess.Popen(
        [sys.executable, str(here / "emulator.py"), "--port", str(PORT), "--udp-port", str(UDP),
         "--sleep-after", "2", "--pc-timeout", "1.5", "--no-stdin"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        import time
        time.sleep(1.0)
        asyncio.run(run())
        print("\nВсе проверки прошли.")
    finally:
        proc.terminate()
        out = proc.communicate(timeout=3)[0]
        if "--log" in sys.argv:
            print("\n--- лог эмулятора ---\n" + out)


if __name__ == "__main__":
    main()
