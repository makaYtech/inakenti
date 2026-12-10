"""Метрики системы напрямую из /proc и /sys. Без внешних программ и без root."""
from __future__ import annotations

import os
import time
from glob import glob
from pathlib import Path


def _read(path: str) -> str | None:
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def _num(path: str) -> float | None:
    v = _read(path)
    try:
        return float(v) if v is not None else None
    except ValueError:
        return None


def _r(x: float | None, nd: int = 1):
    return None if x is None else round(x, nd)


def find_cpu_temp() -> str | None:
    for hw in sorted(glob("/sys/class/hwmon/hwmon*")):
        if _read(hw + "/name") in ("coretemp", "k10temp", "zenpower"):
            for lab in sorted(glob(hw + "/temp*_label")):
                if _read(lab) in ("Package id 0", "Tctl", "Tdie"):
                    return lab.replace("_label", "_input")
            if os.path.exists(hw + "/temp1_input"):
                return hw + "/temp1_input"
    return None


def find_gpu() -> dict | None:
    """AMD GPU: hwmon с именем amdgpu и каталог device рядом (там gpu_busy_percent)."""
    for namef in sorted(glob("/sys/class/drm/card*/device/hwmon/hwmon*/name")):
        if _read(namef) == "amdgpu":
            hw = os.path.dirname(namef)
            dev = os.path.dirname(os.path.dirname(hw))
            temp = hw + "/temp1_input"
            for lab in sorted(glob(hw + "/temp*_label")):
                if _read(lab) == "edge":
                    temp = lab.replace("_label", "_input")
                    break
            power = hw + "/power1_average"
            if not os.path.exists(power):
                power = hw + "/power1_input"
            return {"temp": temp, "power": power, "dev": dev}
    return None


def parse_psi(text: str | None) -> float | None:
    """Строка 'some avg10=0.00 ...' в число."""
    if not text:
        return None
    for line in text.splitlines():
        if line.startswith("some"):
            for tok in line.split():
                if tok.startswith("avg10="):
                    try:
                        return float(tok[6:])
                    except ValueError:
                        return None
    return None


def parse_meminfo(text: str) -> dict:
    out = {}
    for line in text.splitlines():
        k, _, v = line.partition(":")
        parts = v.split()
        if parts and parts[0].isdigit():
            out[k] = int(parts[0])            # kB
    return out


class Sampler:
    def __init__(self, disk_path: str = "/"):
        self.disk_path = disk_path
        self.cpu_temp = find_cpu_temp()
        self.gpu = find_gpu()
        self._cpu_prev = self._cpu_read()
        self._swap_prev = (time.monotonic(), *self._swap_read())
        self._page_mb = os.sysconf("SC_PAGE_SIZE") / 1048576

    @staticmethod
    def _cpu_read() -> tuple[int, int] | None:
        line = (_read("/proc/stat") or "").splitlines()[:1]
        if not line:
            return None
        f = [int(x) for x in line[0].split()[1:9]]
        return sum(f), f[3] + f[4]            # всего, простой (idle + iowait)

    @staticmethod
    def _swap_read() -> tuple[int, int]:
        pin = pout = 0
        for line in (_read("/proc/vmstat") or "").splitlines():
            if line.startswith("pswpin "):
                pin = int(line.split()[1])
            elif line.startswith("pswpout "):
                pout = int(line.split()[1])
        return pin, pout

    def sample(self) -> dict:
        m: dict = {}
        # CPU
        cpu: dict = {}
        cur = self._cpu_read()
        if cur and self._cpu_prev:
            dt, di = cur[0] - self._cpu_prev[0], cur[1] - self._cpu_prev[1]
            if dt > 0:
                cpu["pct"] = _r(100.0 * (1 - di / dt))
        self._cpu_prev = cur
        if self.cpu_temp:
            t = _num(self.cpu_temp)
            if t is not None:
                cpu["temp"] = _r(t / 1000)
        if cpu:
            m["cpu"] = cpu
        # GPU
        if self.gpu:
            g: dict = {}
            busy = _num(self.gpu["dev"] + "/gpu_busy_percent")
            temp = _num(self.gpu["temp"])
            power = _num(self.gpu["power"])
            vu = _num(self.gpu["dev"] + "/mem_info_vram_used")
            vt = _num(self.gpu["dev"] + "/mem_info_vram_total")
            if busy is not None:
                g["pct"] = _r(busy)
            if temp is not None:
                g["temp"] = _r(temp / 1000)
            if power is not None:
                g["power_w"] = _r(power / 1e6)
            if vu is not None and vt:
                g["vram_pct"] = _r(100.0 * vu / vt)
            if g:
                m["gpu"] = g
        # RAM и swap
        mi = parse_meminfo(_read("/proc/meminfo") or "")
        if mi.get("MemTotal"):
            tot, av = mi["MemTotal"], mi.get("MemAvailable", mi.get("MemFree", 0))
            m["ram"] = {"pct": _r(100.0 * (tot - av) / tot),
                        "used_mb": (tot - av) // 1024, "total_mb": tot // 1024}
        st = mi.get("SwapTotal", 0)
        now = time.monotonic()
        pin, pout = self._swap_read()
        t0, pin0, pout0 = self._swap_prev
        dt = max(now - t0, 1e-3)
        self._swap_prev = (now, pin, pout)
        swap = {"pct": 0.0, "used_mb": 0, "total_mb": 0,
                "in_mb_s": _r(max(pin - pin0, 0) * self._page_mb / dt),
                "out_mb_s": _r(max(pout - pout0, 0) * self._page_mb / dt)}
        if st:
            used = st - mi.get("SwapFree", 0)
            swap.update(pct=_r(100.0 * used / st), used_mb=used // 1024, total_mb=st // 1024)
        m["swap"] = swap
        # диск (как в df: занято / (занято + доступно))
        try:
            s = os.statvfs(self.disk_path)
            used = (s.f_blocks - s.f_bfree) * s.f_frsize
            avail = s.f_bavail * s.f_frsize
            m["disk"] = {"pct": _r(100.0 * used / (used + avail)), "path": self.disk_path}
        except OSError:
            pass
        # PSI
        psi = {k: parse_psi(_read(f"/proc/pressure/{f}"))
               for k, f in (("mem", "memory"), ("io", "io"), ("cpu", "cpu"))}
        psi = {k: v for k, v in psi.items() if v is not None}
        if psi:
            m["psi"] = psi
        return m
