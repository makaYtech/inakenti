"""Настройки: аргументы командной строки, .env, переменные окружения."""
from __future__ import annotations

import os
from dataclasses import dataclass, field
from pathlib import Path
from urllib.parse import urlparse


def _env_candidates() -> list[Path]:
    here = Path(__file__).resolve()
    return [
        Path(os.environ["INAKENTI_ENV"]) if os.environ.get("INAKENTI_ENV") else Path("/nonexistent"),
        Path.cwd() / ".env",
        here.parents[1] / ".env",            # agent/.env
        here.parents[2] / ".env",            # корень репозитория
        Path.home() / ".config" / "inakenti" / ".env",
    ]


def load_env() -> Path | None:
    """Прочитать первый найденный .env. Уже заданные переменные окружения не перетираются."""
    for p in _env_candidates():
        if p.is_file():
            for line in p.read_text(encoding="utf-8").splitlines():
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, _, v = line.partition("=")
                v = v.strip().strip("'\"")
                os.environ.setdefault(k.strip(), v)
            return p
    return None


@dataclass
class Config:
    device: str = "ws://inakenti.local/ws"
    udp_port: int = 4210
    # Адрес платы-лент для IK-кадров. Пусто — шлём на кешу (одна плата).
    # Кеша сама присылает найденный адрес сообщением {"t":"leds"}.
    leds_ip: str = ""
    player: str = "spotify"
    metrics_interval: float = 1.0
    idle_timeout: int = 600
    disk_path: str = "/"
    use_idle: bool = True
    use_spotify: bool = True
    ambi: str = "auto"                       # auto | grim | fake | off
    # Чем снимать экран: auto — screencap, если собран, иначе grim.
    capture: str = "auto"                    # auto | screencap | grim
    verbose: bool = False
    spotify_scope: str = "user-library-read user-library-modify"
    spotify_cache: str = field(default_factory=lambda: os.path.expanduser("~/spotify_cache"))

    @property
    def host(self) -> str:
        return urlparse(self.device).hostname or "localhost"

    @property
    def spotify_id(self) -> str | None:
        return os.environ.get("SPOTIFY_CLIENT_ID")

    @property
    def spotify_secret(self) -> str | None:
        return os.environ.get("SPOTIFY_CLIENT_SECRET")

    @property
    def spotify_redirect(self) -> str | None:
        return os.environ.get("SPOTIFY_REDIRECT_URI")

    @property
    def spotify_proxy(self) -> str | None:
        return os.environ.get("SPOTIFY_PROXY")
