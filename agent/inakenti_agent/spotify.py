"""Лайки через Spotify API. Названия берутся из MPRIS, API нужен только для лайков."""
from __future__ import annotations

import asyncio
import logging
import sys

from .config import Config

log = logging.getLogger("spotify")


def _auth_manager(cfg: Config, session):
    from spotipy.oauth2 import SpotifyOAuth
    return SpotifyOAuth(client_id=cfg.spotify_id, client_secret=cfg.spotify_secret,
                        redirect_uri=cfg.spotify_redirect, scope=cfg.spotify_scope,
                        cache_path=cfg.spotify_cache, open_browser=False,
                        requests_session=session)


def _session(cfg: Config):
    import requests
    s = requests.Session()
    if cfg.spotify_proxy:
        s.proxies = {"http": cfg.spotify_proxy, "https": cfg.spotify_proxy}
    return s


def login(cfg: Config) -> int:
    """Интерактивная авторизация (один раз). Токен кладётся в кеш."""
    if not (cfg.spotify_id and cfg.spotify_secret and cfg.spotify_redirect):
        print("В .env нужны SPOTIFY_CLIENT_ID, SPOTIFY_CLIENT_SECRET, SPOTIFY_REDIRECT_URI")
        return 1
    try:
        import spotipy
    except ImportError:
        print("pip install spotipy")
        return 1
    session = _session(cfg)
    am = _auth_manager(cfg, session)
    am.get_access_token(as_dict=False)         # спросит адрес редиректа, если нужно
    sp = spotipy.Spotify(auth_manager=am, requests_session=session, requests_timeout=5)
    print("Готово, вошли как:", sp.current_user().get("display_name"))
    return 0


class Likes:
    """Ленивый клиент: создаётся при первом обращении, ошибки не роняют агента."""

    def __init__(self, cfg: Config, client=None):
        self.cfg = cfg
        self._sp = client
        self.disabled = False
        self.cache: dict[str, bool] = {}

    def _ensure(self):
        if self._sp is not None or self.disabled:
            return self._sp
        cfg = self.cfg
        if not (cfg.spotify_id and cfg.spotify_secret and cfg.spotify_redirect):
            log.warning("Spotify не настроен (.env), лайки отключены")
            self.disabled = True
            return None
        try:
            import spotipy
        except ImportError:
            log.warning("spotipy не установлен, лайки отключены")
            self.disabled = True
            return None
        session = _session(cfg)
        am = _auth_manager(cfg, session)
        if not am.get_cached_token():
            log.warning("нет токена Spotify: запусти `python -m inakenti_agent spotify-login`")
            self.disabled = True
            return None
        self._sp = spotipy.Spotify(auth_manager=am, requests_session=session,
                                   requests_timeout=5, retries=1)
        return self._sp

    def _contains(self, tid: str) -> bool | None:
        sp = self._ensure()
        if sp is None:
            return None
        try:
            return bool(sp.current_user_saved_tracks_contains(tracks=[tid])[0])
        except Exception as e:                       # сеть, токен, лимиты
            log.warning("не удалось проверить лайк: %s", e)
            return None

    def _toggle(self, tid: str) -> bool | None:
        sp = self._ensure()
        if sp is None:
            return None
        try:
            liked = bool(sp.current_user_saved_tracks_contains(tracks=[tid])[0])
            if liked:
                sp.current_user_saved_tracks_delete([tid])
            else:
                sp.current_user_saved_tracks_add([tid])
            return not liked
        except Exception as e:
            log.warning("не удалось поставить лайк: %s", e)
            return None

    async def get(self, tid: str) -> bool | None:
        if tid in self.cache:
            return self.cache[tid]
        v = await asyncio.to_thread(self._contains, tid)
        if v is not None:
            self._remember(tid, v)
        return v

    async def toggle(self, tid: str) -> bool | None:
        v = await asyncio.to_thread(self._toggle, tid)
        if v is not None:
            self._remember(tid, v)
        return v

    def _remember(self, tid: str, v: bool):
        if len(self.cache) > 200:
            self.cache.pop(next(iter(self.cache)))
        self.cache[tid] = v
