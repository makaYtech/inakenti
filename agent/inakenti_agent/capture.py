"""Захват экрана для ambilight.

Первый backend — grim: один снимок на кадр. Он медленнее wf-recorder, зато
работает на niri без дополнительных зависимостей. Кадр сразу уменьшается
через `grim -s`, поэтому в Python попадает уже небольшое PPM-изображение.
"""
from __future__ import annotations

import asyncio
import logging
import os
import re
import shutil
import struct
from dataclasses import dataclass
from pathlib import Path

log = logging.getLogger("capture")

# sRGB -> linear и обратно. Считаем в линейном свете, чтобы тёмные участки
# не перевешивали светлые при усреднении зоны.
_LIN = [((i / 255.0) ** 2.2) * 65535.0 for i in range(256)]


class CaptureError(Exception):
    def __init__(self, code: str, detail: str = ""):
        super().__init__(detail or code)
        self.code = code
        self.detail = detail


@dataclass
class Output:
    name: str
    x: int
    y: int
    w: int
    h: int

    @property
    def area(self) -> int:
        return self.w * self.h


@dataclass
class Frame:
    width: int
    height: int
    data: bytes


def parse_ppm(data: bytes) -> Frame:
    """Разобрать P6 PPM из stdout grim."""
    if not data.startswith(b"P6"):
        raise CaptureError("backend_crashed", "grim вернул не PPM")
    pos = 2
    vals: list[int] = []
    n = len(data)
    while len(vals) < 3:
        while pos < n and data[pos] in b" \t\r\n":
            pos += 1
        if pos < n and data[pos] == 0x23:  # комментарий
            while pos < n and data[pos] not in b"\r\n":
                pos += 1
            continue
        start = pos
        while pos < n and data[pos] not in b" \t\r\n":
            pos += 1
        if start == pos:
            break
        try:
            vals.append(int(data[start:pos]))
        except ValueError:
            raise CaptureError("backend_crashed", "битый заголовок PPM")
    if len(vals) != 3:
        raise CaptureError("backend_crashed", "неполный заголовок PPM")
    w, h, maxv = vals
    if w <= 0 or h <= 0 or maxv != 255:
        raise CaptureError("backend_crashed", "неподдерживаемый PPM")
    # После maxval по спецификации P6 идёт РОВНО один пробельный байт.
    # Нельзя пропускать все подряд: первый пиксель может начинаться с
    # 0x09/0x0a/0x0d/0x20, и тогда съедаются байты картинки — отсюда
    # «кадр короче заголовка» и сдвиг цветов.
    if pos >= n or data[pos] not in b" \t\r\n":
        raise CaptureError("backend_crashed", "битый заголовок PPM")
    if data[pos] == 0x0D and pos + 1 < n and data[pos + 1] == 0x0A:
        pos += 2
    else:
        pos += 1
    need = w * h * 3
    if len(data) - pos < need:
        raise CaptureError("backend_crashed", "кадр короче заголовка")
    return Frame(w, h, data[pos:pos + need])


async def niri_outputs() -> list[Output]:
    """Список включённых выходов через `niri msg outputs`."""
    exe = shutil.which("niri")
    if not exe:
        raise CaptureError("capture_unavailable", "niri не найден")
    proc = await asyncio.create_subprocess_exec(
        exe, "msg", "outputs",
        stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
    )
    out, err = await proc.communicate()
    if proc.returncode != 0:
        raise CaptureError("capture_unavailable", err.decode("utf-8", "replace")[:200])

    text = out.decode("utf-8", "replace")
    result: list[Output] = []
    for block in re.split(r"(?=Output \"[^\"]+\" \()", text):
        m = re.search(r'Output "[^"]+" \(([^)]+)\)', block)
        if not m:
            continue
        name = m.group(1).strip()
        mp = re.search(r"Logical position: (\d+), (\d+)", block)
        ms = re.search(r"Logical size: (\d+)x(\d+)", block)
        if not mp or not ms:
            continue
        result.append(Output(name, int(mp.group(1)), int(mp.group(2)),
                             int(ms.group(1)), int(ms.group(2))))
    return result


def choose_output(outputs: list[Output], preferred: str) -> tuple[Output | None, bool]:
    """Выбрать выход. Возвращает (выход, был_ли_подменён)."""
    if not outputs:
        return None, False
    want = (preferred or "auto").strip()
    if want and want.lower() != "auto":
        for o in outputs:
            if o.name == want:
                return o, False
        log.warning("выход %s не найден, беру самый большой", want)

    # auto: основной монитор — самый большой по площади. HDMI в приоритете
    # не отдаём, даже если он случайно оказался первым в списке.
    best = max(outputs, key=lambda o: (o.area, not o.name.startswith("HDMI")))
    return best, want.lower() != "auto"


def _average_rect(frame: Frame, x0: int, y0: int, x1: int, y1: int,
                  step_x: int, step_y: int) -> tuple[int, int, int]:
    w, h, data = frame.width, frame.height, frame.data
    x0 = max(0, min(w, x0)); x1 = max(x0 + 1, min(w, x1))
    y0 = max(0, min(h, y0)); y1 = max(y0 + 1, min(h, y1))
    sr = sg = sb = 0.0
    n = 0
    for y in range(y0, y1, step_y):
        row = y * w * 3
        for x in range(x0, x1, step_x):
            i = row + x * 3
            sr += _LIN[data[i]]
            sg += _LIN[data[i + 1]]
            sb += _LIN[data[i + 2]]
            n += 1
    if not n:
        return 0, 0, 0

    def back(v: float) -> int:
        return max(0, min(255, int((max(0.0, v / n / 65535.0) ** (1.0 / 2.2)) * 255.0 + 0.5)))

    return back(sr), back(sg), back(sb)


def sample_zones(frame: Frame, zones: int, sample: str, bottom_pct: int) -> list[tuple[int, int, int]]:
    """Порезать кадр на зоны слева направо."""
    zones = max(1, min(int(zones), 64))
    if sample == "average":
        c = _average_rect(frame, 0, 0, frame.width, frame.height,
                          max(1, frame.width // 48), max(1, frame.height // 27))
        return [c] * zones

    y0 = 0
    y1 = frame.height
    if sample == "bottom":
        keep = max(1, int(round(frame.height * max(5, min(100, bottom_pct)) / 100.0)))
        y0 = max(0, frame.height - keep)

    step_y = max(1, (y1 - y0) // 36)
    out: list[tuple[int, int, int]] = []
    for z in range(zones):
        x0 = z * frame.width // zones
        x1 = (z + 1) * frame.width // zones
        if x1 <= x0:
            x1 = x0 + 1
        step_x = max(1, (x1 - x0) // 8)
        out.append(_average_rect(frame, x0, y0, x1, y1, step_x, step_y))
    return out


class GrimCapture:
    backend = "grim"

    def __init__(self, output: Output, max_width: int, sample: str, bottom_pct: int):
        self.output = output
        self.max_width = max(320, min(1280, int(max_width)))
        self.sample = sample
        self.bottom_pct = bottom_pct

    async def grab(self) -> Frame:
        if not shutil.which("grim"):
            raise CaptureError("capture_unavailable", "grim не установлен")
        scale = min(1.0, self.max_width / max(1, self.output.w))
        args = ["grim", "-s", f"{scale:.4f}", "-t", "ppm"]
        if self.sample == "bottom":
            keep = max(1, int(round(self.output.h * max(5, min(100, self.bottom_pct)) / 100.0)))
            top = self.output.y + self.output.h - keep
            args += ["-g", f"{self.output.x},{top} {self.output.w}x{keep}"]
        else:
            args += ["-o", self.output.name]
        args.append("-")

        proc = await asyncio.create_subprocess_exec(
            *args, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        )
        try:
            out, err = await asyncio.wait_for(proc.communicate(), timeout=3.0)
        except asyncio.TimeoutError:
            proc.kill()
            await proc.wait()
            raise CaptureError("backend_crashed", "grim не ответил за 3 с")
        if proc.returncode != 0:
            detail = err.decode("utf-8", "replace").strip()[:200]
            code = "permission_denied" if "permission" in detail.lower() else "backend_crashed"
            raise CaptureError(code, detail)
        return parse_ppm(out)

    async def close(self):
        """У grim на каждый кадр свой процесс — закрывать нечего."""


# ---------------------------------------------------------------- screencap
# Постоянный клиент wlr-screencopy (agent/native/screencap.c). Один процесс
# на весь захват: кадр уже уменьшен в C и отдаётся заголовком + RGB.
#
# Почему это лучше grim: grim запускается и подключается к Wayland на каждый
# кадр, сам масштабирует полноразмерный кадр и отдаёт PPM. Здесь процесс живёт
# всё время, масштабирование — один проход по shm-буферу, а в pipe едет только
# маленький RGB-кадр. На 2560x1440 это ~75 fps против ~5 у grim при меньшем
# расходе CPU.
_SCREENCAP_MAGIC = b"SC"


def find_screencap() -> str | None:
    """Путь к собранному helper'у или None."""
    env = os.environ.get("INAKENTI_SCREENCAP")
    if env:
        return env if os.access(env, os.X_OK) else None
    local = Path(__file__).resolve().parents[1] / "bin" / "screencap"
    if local.is_file() and os.access(local, os.X_OK):
        return str(local)
    return shutil.which("screencap")


class ScreenCapture:
    backend = "screencap"

    def __init__(self, output: Output, max_width: int, sample: str, bottom_pct: int,
                 fps: int, exe: str):
        self.output = output
        self.max_width = max(320, min(1280, int(max_width)))
        self.sample = sample
        self.bottom_pct = bottom_pct
        self.fps = max(1, min(240, int(fps)))
        self.exe = exe
        self._proc: asyncio.subprocess.Process | None = None
        self._err_task: asyncio.Task | None = None

    async def _start(self):
        self._proc = await asyncio.create_subprocess_exec(
            self.exe, "-o", self.output.name, "-w", str(self.max_width),
            "-r", str(self.fps),
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        )
        self._err_task = asyncio.create_task(self._drain_stderr())

    async def _drain_stderr(self):
        proc = self._proc
        if not proc or not proc.stderr:
            return
        try:
            while True:
                line = await proc.stderr.readline()
                if not line:
                    return
                text = line.decode("utf-8", "replace").strip()
                if text:
                    log.debug("screencap: %s", text)
        except (asyncio.CancelledError, Exception):
            return

    async def grab(self) -> Frame:
        if self._proc is None or self._proc.returncode is not None:
            await self.close()
            try:
                await self._start()
            except OSError as e:
                raise CaptureError("capture_unavailable", f"screencap: {e}") from e
        try:
            head = await self._proc.stdout.readexactly(6)
            if head[:2] != _SCREENCAP_MAGIC:
                raise CaptureError("backend_crashed", "screencap: битый заголовок")
            w, h = struct.unpack("<HH", head[2:])
            if w <= 0 or h <= 0:
                raise CaptureError("backend_crashed", "screencap: пустой кадр")
            data = await self._proc.stdout.readexactly(w * h * 3)
        except asyncio.IncompleteReadError as e:
            raise CaptureError("backend_crashed", "screencap завершился") from e
        except (BrokenPipeError, ConnectionResetError) as e:
            raise CaptureError("backend_crashed", f"screencap: {e}") from e
        return Frame(w, h, data)

    async def close(self):
        proc, self._proc = self._proc, None
        task, self._err_task = self._err_task, None
        if proc and proc.returncode is None:
            try:
                proc.terminate()
            except ProcessLookupError:
                pass
            try:
                await asyncio.wait_for(proc.wait(), 1.0)
            except asyncio.TimeoutError:
                try:
                    proc.kill()
                except ProcessLookupError:
                    pass
                await proc.wait()
        if task:
            task.cancel()
            try:
                await task
            except (asyncio.CancelledError, Exception):
                pass
