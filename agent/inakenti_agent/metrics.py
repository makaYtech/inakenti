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


def parse_meminfo(text: str) -> dict:
    out = {}
    for line in text.splitlines():
        k, _, v = line.partition(":")
        parts = v.split()
        if parts and parts[0].isdigit():
            out[k] = int(parts[0])            # kB
    return out


def _cpu_cores() -> list[str]:
    out = []
    for p in glob("/sys/devices/system/cpu/cpu[0-9]*"):
        name = os.path.basename(p)
        if name[3:].isdigit():
            out.append(p)
    return sorted(out, key=lambda p: int(os.path.basename(p)[3:]))


def _cpu_freqs(cores: list[str]) -> tuple[float | None, int | None]:
    """Средняя текущая частота (MHz) и число ядер в турбо (если определяется)."""
    cur = []
    for c in cores:
        f = _num(c + "/cpufreq/scaling_cur_freq")
        if f is not None:
            cur.append(f)
    freq_mhz = _r(sum(cur) / len(cur) / 1000.0) if cur else None

    if not cores or len(cur) != len(cores):
        return freq_mhz, None
    turbo = 0
    for c, f in zip(cores, cur):
        base = _num(c + "/cpufreq/base_frequency")
        if base is None:
            base = _num(c + "/base_frequency")
        if not base:
            return freq_mhz, None
        if f > base:
            turbo += 1
    return freq_mhz, turbo


def _root_block_name(path: str) -> str | None:
    try:
        st = os.stat(path)
    except OSError:
        return None
    maj, minor = os.major(st.st_dev), os.minor(st.st_dev)
    link = f"/sys/dev/block/{maj}:{minor}"
    try:
        return os.path.basename(os.path.realpath(link))
    except OSError:
        return None


def parse_diskstats(text: str | None) -> dict[str, tuple[int, int, int]]:
    """name -> (sectors_read, sectors_written, io_ms)."""
    out: dict[str, tuple[int, int, int]] = {}
    for line in (text or "").splitlines():
        f = line.split()
        if len(f) < 14:
            continue
        try:
            out[f[2]] = (int(f[5]), int(f[9]), int(f[12]))
        except ValueError:
            continue
    return out


def parse_zram(mm_stat: str | None, disksize: str | None) -> dict | None:
    if not mm_stat or not disksize:
        return None
    parts = mm_stat.split()
    if len(parts) < 3:
        return None
    try:
        orig = int(parts[0])
        compr = int(parts[1])
        used = int(parts[2])
        total = int(disksize)
    except ValueError:
        return None
    if total <= 0:
        return None
    d: dict = {
        "used_mb": _r(used / 1048576.0),
        "total_mb": _r(total / 1048576.0),
        "pct": _r(100.0 * used / total),
    }
    if compr > 0:
        d["compr_ratio"] = _r(orig / compr, 2)
    return d


def _default_iface() -> str | None:
    for line in (_read("/proc/net/route") or "").splitlines()[1:]:
        f = line.split()
        if len(f) >= 2 and f[1] == "00000000":
            return f[0]
    return None


def _net_counters(iface: str) -> tuple[int, int] | None:
    rx = _num(f"/sys/class/net/{iface}/statistics/rx_bytes")
    tx = _num(f"/sys/class/net/{iface}/statistics/tx_bytes")
    if rx is None or tx is None:
        return None
    return int(rx), int(tx)


class Sampler:
    def __init__(self, disk_path: str = "/"):
        self.disk_path = disk_path
        self.cpu_temp = find_cpu_temp()
        self.gpu = find_gpu()
        self.cores = _cpu_cores()
        self._cpu_prev = self._cpu_read()
        self._swap_prev = (time.monotonic(), *self._swap_read())
        self._page_mb = os.sysconf("SC_PAGE_SIZE") / 1048576
        self.block_name = _root_block_name(disk_path)
        self._disk_prev = self._disk_read()
        now = time.monotonic()
        self._net_prev = (now, self._net_read())
        self._net_baseline: dict[str, tuple[int, int]] = {}

    @staticmethod
    def _cpu_read() -> tuple[int, int] | None:
        lines = (_read("/proc/stat") or "").splitlines()[:1]
        if not lines or not lines[0].startswith("cpu "):
            return None
        try:
            f = [int(x) for x in lines[0].split()[1:9]]
        except ValueError:
            return None
        if len(f) < 4:
            return None
        idle = f[3] + (f[4] if len(f) > 4 else 0)
        return sum(f), idle                  # всего, простой (idle + iowait)

    @staticmethod
    def _swap_read() -> tuple[int, int]:
        pin = pout = 0
        for line in (_read("/proc/vmstat") or "").splitlines():
            f = line.split()
            if len(f) < 2:
                continue
            try:
                if f[0] == "pswpin":
                    pin = int(f[1])
                elif f[0] == "pswpout":
                    pout = int(f[1])
            except ValueError:
                continue
        return pin, pout

    def _disk_read(self) -> tuple[int, int, int] | None:
        if not self.block_name:
            return None
        return parse_diskstats(_read("/proc/diskstats")).get(self.block_name)

    def _net_read(self) -> tuple[str | None, tuple[int, int] | None]:
        iface = _default_iface()
        if not iface:
            return None, None
        return iface, _net_counters(iface)

    def sample(self) -> dict:
        m: dict = {}
        now = time.monotonic()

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
        if self.cores:
            cpu["cores"] = len(self.cores)
            freq, turbo = _cpu_freqs(self.cores)
            if freq is not None:
                cpu["freq_mhz"] = freq
            if turbo is not None:
                cpu["turbo_cores"] = turbo
                cpu["non_turbo_cores"] = len(self.cores) - turbo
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
                g["vram_used_mb"] = int(vu / 1048576)
                g["vram_total_mb"] = int(vt / 1048576)
                g["vram_pct"] = _r(100.0 * vu / vt)
            if g:
                m["gpu"] = g

        # RAM и swap
        mi = parse_meminfo(_read("/proc/meminfo") or "")
        if mi.get("MemTotal"):
            tot, av = mi["MemTotal"], mi.get("MemAvailable", mi.get("MemFree", 0))
            m["ram"] = {"pct": _r(100.0 * (tot - av) / tot),
                        "used_mb": (tot - av) // 1024, "total_mb": tot // 1024,
                        "free_mb": av // 1024}
        st = mi.get("SwapTotal", 0)
        pin, pout = self._swap_read()
        t0, pin0, pout0 = self._swap_prev
        dt = max(now - t0, 1e-3)
        self._swap_prev = (now, pin, pout)
        swap_in = max(pin - pin0, 0) * self._page_mb / dt
        swap_out = max(pout - pout0, 0) * self._page_mb / dt
        swap = {"pct": 0.0, "used_mb": 0, "total_mb": 0,
                "in_mb_s": _r(swap_in), "out_mb_s": _r(swap_out)}
        if st:
            used = st - mi.get("SwapFree", 0)
            swap.update(pct=_r(100.0 * used / st), used_mb=used // 1024, total_mb=st // 1024)
        m["swap"] = swap

        # диск: занятость раздела и R/W без swap
        disk: dict = {}
        try:
            s = os.statvfs(self.disk_path)
            used = (s.f_blocks - s.f_bfree) * s.f_frsize
            avail = s.f_bavail * s.f_frsize
            total = used + avail
            disk["pct"] = _r(100.0 * used / total) if total else None
            disk["used_gb"] = _r(used / 1e9)
            disk["total_gb"] = _r(total / 1e9)
        except OSError:
            pass
        cur_disk = self._disk_read()
        if cur_disk and self._disk_prev:
            sect_r = max(cur_disk[0] - self._disk_prev[0], 0)
            sect_w = max(cur_disk[1] - self._disk_prev[1], 0)
            dio = max(cur_disk[2] - self._disk_prev[2], 0)
            read_mb_s = sect_r * 512 / 1e6 / dt
            write_mb_s = sect_w * 512 / 1e6 / dt
            disk["read_mb_s"] = _r(max(read_mb_s - swap_in, 0.0))
            disk["write_mb_s"] = _r(max(write_mb_s - swap_out, 0.0))
            disk["busy_pct"] = _r(min(100.0, 100.0 * dio / (dt * 1000.0)))
        self._disk_prev = cur_disk
        disk = {k: v for k, v in disk.items() if v is not None}
        if disk:
            m["disk"] = disk

        # ZRAM
        z = parse_zram(_read("/sys/block/zram0/mm_stat"), _read("/sys/block/zram0/disksize"))
        if z:
            m["zram"] = z

        # Сеть
        iface, counters = self._net_read()
        nt0, (iface0, counters0) = self._net_prev
        if iface and counters:
            if iface not in self._net_baseline:
                self._net_baseline[iface] = counters
            base = self._net_baseline[iface]
            rx, tx = counters
            ndt = max(now - nt0, 1e-3)
            net = {
                "iface": iface,
                "up": (_read(f"/sys/class/net/{iface}/operstate") or "") == "up",
                "rx_total": rx,
                "tx_total": tx,
                "rx_session": max(rx - base[0], 0),
                "tx_session": max(tx - base[1], 0),
            }
            spd = _num(f"/sys/class/net/{iface}/speed")
            if spd is not None and spd > 0:
                net["speed_mbps"] = int(spd)
            if counters0 and iface0 == iface:
                net["rx_bps"] = _r(max(rx - counters0[0], 0) / ndt)
                net["tx_bps"] = _r(max(tx - counters0[1], 0) / ndt)
            else:
                net["rx_bps"] = 0.0
                net["tx_bps"] = 0.0
            m["net"] = net
        self._net_prev = (now, (iface, counters))

        return m
