#!/usr/bin/env python3
"""Следит за webui и выкладывает изменения на homelab.

Запуск:
    ./deploy/homelab/watch-webui.py             # следить
    ./deploy/homelab/watch-webui.py --once      # проверить и выложить один раз
    ./deploy/homelab/watch-webui.py --once --force

Это не git-hook: файлы проверяются и уезжают на сервер после сохранения.
Лог: ~/.local/state/inakenti-webui-deploy.log
"""
from __future__ import annotations

import argparse
import fcntl
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FILES = [
    ROOT / "webui" / "index.html",
    ROOT / "webui" / "app.js",
    ROOT / "webui" / "style.css",
]
SYNC = ROOT / "deploy" / "homelab" / "sync-webui.sh"

STATE_DIR = Path(os.environ.get("XDG_STATE_HOME", Path.home() / ".local" / "state"))
LOG_PATH = STATE_DIR / "inakenti-webui-deploy.log"
LOCK_PATH = STATE_DIR / "inakenti-webui-deploy.lock"


def log(message: str) -> None:
    line = f"{time.strftime('%Y-%m-%d %H:%M:%S')} {message}"
    print(line, flush=True)
    try:
        STATE_DIR.mkdir(parents=True, exist_ok=True)
        with LOG_PATH.open("a", encoding="utf-8") as fh:
            fh.write(line + "\n")
    except OSError:
        pass


def snapshot() -> tuple[tuple[str, int, int], ...]:
    out = []
    for path in FILES:
        try:
            st = path.stat()
        except OSError:
            out.append((path.name, -1, -1))
            continue
        out.append((path.name, st.st_mtime_ns, st.st_size))
    return tuple(out)


def sync(force: bool) -> bool:
    cmd = [str(SYNC)]
    if force:
        cmd.append("--force")
    log("выкладка: старт")
    try:
        proc = subprocess.run(
            cmd,
            cwd=ROOT,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
    except OSError as exc:
        log(f"выкладка: не удалось запустить {SYNC}: {exc}")
        return False
    for line in proc.stdout.splitlines():
        log(f"  {line}")
    if proc.returncode == 0:
        log("выкладка: ок")
        return True
    log(f"выкладка: ошибка, код {proc.returncode}")
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description="webui -> homelab")
    parser.add_argument("--once", action="store_true", help="один прогон и выход")
    parser.add_argument("--force", action="store_true", help="выложить даже без изменений")
    parser.add_argument(
        "--debounce",
        type=float,
        default=1.5,
        help="сколько секунд тишины ждать после сохранения (по умолчанию 1.5)",
    )
    args = parser.parse_args()

    STATE_DIR.mkdir(parents=True, exist_ok=True)
    lock_fh = LOCK_PATH.open("w", encoding="utf-8")
    try:
        fcntl.flock(lock_fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        log("наблюдатель уже запущен, второй экземпляр не нужен")
        return 0

    if args.once:
        return 0 if sync(args.force) else 1

    log("наблюдатель запущен")
    last_ok = sync(force=False)
    last_attempt = time.monotonic()
    last = snapshot()
    pending_since: float | None = None

    try:
        while True:
            time.sleep(0.5)
            current = snapshot()
            now = time.monotonic()

            if current != last:
                last = current
                pending_since = now
                continue

            if pending_since is not None and now - pending_since >= args.debounce:
                pending_since = None
                last_ok = sync(force=False)
                last_attempt = now
                last = snapshot()
            elif not last_ok and now - last_attempt >= 60.0:
                # Сервер был недоступен — раз в минуту пробуем снова.
                last_ok = sync(force=False)
                last_attempt = now
                last = snapshot()
    except KeyboardInterrupt:
        log("наблюдатель остановлен")
        return 0


if __name__ == "__main__":
    sys.exit(main())
