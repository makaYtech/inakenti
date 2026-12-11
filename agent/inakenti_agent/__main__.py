from __future__ import annotations

import argparse
import asyncio
import json
import logging
import os
import sys

from . import __version__
from .config import Config, load_env


def main() -> int:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("-v", "--verbose", action="store_true")
    ap = argparse.ArgumentParser(prog="inakenti_agent")
    sub = ap.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("run", parents=[common], help="запустить агента (команда по умолчанию)")
    r.add_argument("--device", help="адрес платы, по умолчанию ws://inakenti.local/ws или $INAKENTI_DEVICE")
    r.add_argument("--udp-port", type=int, default=4210)
    r.add_argument("--leds-ip", help="адрес платы-лент для ambilight; пусто — кеша или автоопределение")
    r.add_argument("--player", default="spotify", help="стартовый MPRIS-плеер")
    r.add_argument("--metrics-interval", type=float, default=1.0)
    r.add_argument("--idle-timeout", type=int, default=600, help="секунд простоя до idle")
    r.add_argument("--disk", default="/", help="какой раздел показывать")
    r.add_argument("--no-idle", action="store_true", help="не запускать swayidle")
    r.add_argument("--no-spotify", action="store_true", help="без лайков")
    r.add_argument("--ambi", choices=("auto", "grim", "fake", "off"), default="auto",
                   help="источник кадров ambilight: auto/grim — захват экрана, fake — радуга, off — выключено")
    r.add_argument("--capture", choices=("auto", "screencap", "grim"),
                   default=os.environ.get("INAKENTI_CAPTURE", "auto"),
                   help="backend захвата: auto — screencap (если собран), иначе grim")

    sub.add_parser("probe", parents=[common], help="разово показать, что агент видит в системе (без платы)")
    sub.add_parser("spotify-login", parents=[common], help="один раз авторизоваться в Spotify")

    argv = sys.argv[1:]
    if not argv or argv[0] not in ("run", "probe", "spotify-login", "-h", "--help"):
        argv = ["run"] + argv                  # `python -m inakenti_agent --device ...` = run
    args = ap.parse_args(argv)
    cmd = args.cmd
    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)-7s %(name)s: %(message)s", datefmt="%H:%M:%S")
    env = load_env()
    logging.getLogger("agent").debug("env: %s", env)

    cfg = Config(verbose=args.verbose)
    if cmd == "run":
        cfg.device = args.device or os.environ.get("INAKENTI_DEVICE") or cfg.device
        cfg.leds_ip = args.leds_ip or os.environ.get("INAKENTI_LED_IP") or ""
        cfg.udp_port, cfg.player = args.udp_port, args.player
        cfg.metrics_interval, cfg.idle_timeout = args.metrics_interval, args.idle_timeout
        cfg.disk_path, cfg.use_idle = args.disk, not args.no_idle
        cfg.use_spotify, cfg.ambi = not args.no_spotify, args.ambi
        cfg.capture = args.capture
        from .app import Agent
        print(f"inakenti agent {__version__}, плата: {cfg.device}")
        asyncio.run(Agent(cfg).run())
        return 0
    if cmd == "spotify-login":
        from .spotify import login
        return login(cfg)
    if cmd == "probe":
        return asyncio.run(probe(cfg))
    return 1


async def probe(cfg: Config) -> int:
    from .audio import Audio
    from .metrics import Sampler
    from .player import Player

    s = Sampler(cfg.disk_path)
    print("cpu temp датчик:", s.cpu_temp)
    print("gpu датчики:    ", s.gpu)
    await asyncio.sleep(1.0)                     # чтобы CPU% и swap/с считались по дельте
    print("\nметрики:")
    print(json.dumps(s.sample(), ensure_ascii=False, indent=2))

    got = {}

    async def on_track(snap):
        got.update(snap)

    await Player(cfg.player, on_track).refresh(force=True)
    print("\nплеер:")
    print(json.dumps(got, ensure_ascii=False, indent=2))

    async def noop(*a):
        pass

    print("\nгромкость:", await Audio(noop).read())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
