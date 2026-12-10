"""Запуск внешних программ без блокировки event loop."""
from __future__ import annotations

import asyncio
from typing import AsyncIterator


async def run_cmd(*args: str, timeout: float = 2.0) -> tuple[int, str]:
    """Выполнить команду. Возвращает (код, stdout). 127 = нет программы, 124 = таймаут."""
    try:
        p = await asyncio.create_subprocess_exec(
            *args, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL)
    except FileNotFoundError:
        return 127, ""
    try:
        out, _ = await asyncio.wait_for(p.communicate(), timeout)
    except asyncio.TimeoutError:
        p.kill()
        await p.wait()
        return 124, ""
    return p.returncode or 0, out.decode("utf-8", "replace").strip()


async def stream_lines(*args: str) -> AsyncIterator[str]:
    """Построчно читать stdout долгоживущей программы. FileNotFoundError, если её нет.
    При отмене или выходе процесс гарантированно завершается."""
    p = await asyncio.create_subprocess_exec(
        *args, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL)
    try:
        assert p.stdout is not None
        while True:
            line = await p.stdout.readline()
            if not line:
                return
            yield line.decode("utf-8", "replace").rstrip("\r\n")
    finally:
        if p.returncode is None:
            try:
                p.terminate()
                await asyncio.wait_for(p.wait(), 1.0)
            except (ProcessLookupError, asyncio.TimeoutError):
                try:
                    p.kill()
                except ProcessLookupError:
                    pass
