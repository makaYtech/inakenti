# Метрики, сеть и плата

## 1. Системные метрики (агент и кеша)

PSI убирается. Агент читает из `/proc` и `/sys` без root и внешних программ; ошибки чтения не роняют агента, поле пропускается. Интервал — из `metrics.config.interval_ms`, читается на ходу без перезапуска цикла.

### CPU

| Поле | Тип | Что |
|---|---|---|
| `pct` | float | Загрузка, % (из `/proc/stat`) |
| `temp` | float | Температура пакета, °C (`coretemp`/`k10temp`/`zenpower`) |
| `cores` | int | Число `cpu[0-9]+` в `/sys/devices/system/cpu/` |
| `turbo_cores` | int | Ядер с `scaling_cur_freq` выше `base_frequency`; если базы нет — `null` |
| `non_turbo_cores` | int | `cores - turbo_cores`, если известно |
| `freq_mhz` | float | Среднее `scaling_cur_freq`, MHz |

### RAM

`pct`, `used_mb` (`MemTotal - MemAvailable`), `total_mb`, `free_mb` (`MemAvailable`).

### GPU

`pct`, `temp`, `power_w`, `vram_used_mb`, `vram_total_mb`, `vram_pct` — sysfs AMD GPU. Если GPU нет — скрыт или `--`.

### Swap

`pct`, `used_mb`, `total_mb`, `in_mb_s`, `out_mb_s` — `/proc/meminfo` и `/proc/vmstat`.

### Диск

`pct`, `used_gb`, `total_gb` (`statvfs` для `/`), `read_mb_s`, `write_mb_s` (`/proc/diskstats` для блочного устройства корня, за вычетом swap, не ниже нуля), `busy_pct` (опционально, «ms doing I/O»). Если устройство не определяется — `--`.

### ZRAM

`used_mb` (`mem_used_total`), `total_mb` (`disksize`), `pct`, `compr_ratio` (`orig_data_size / compr_data_size`) — `/sys/block/zram0/mm_stat` и `disksize`. Если zram нет — скрыт.

### Сеть

`iface` (интерфейс default route из `/proc/net/route`), `up` (`operstate == "up"`), `speed_mbps`, `rx_bps`, `tx_bps` (дельты за интервал), `rx_total`, `tx_total` (`/sys/class/net/<iface>/statistics/*_bytes`), `rx_session`, `tx_session` (с запуска агента).

### Формат сообщения `metrics`

```json
{
  "t": "metrics",
  "cpu": {"pct": 12.0, "temp": 41.0, "cores": 16, "turbo_cores": 10, "non_turbo_cores": 6, "freq_mhz": 3200},
  "ram": {"pct": 63.0, "used_mb": 9800, "total_mb": 15600, "free_mb": 5800},
  "gpu": {"pct": 3.0, "temp": 38.0, "power_w": 12.5, "vram_used_mb": 1200, "vram_total_mb": 8000, "vram_pct": 15.0},
  "swap": {"pct": 41.0, "used_mb": 3300, "total_mb": 8000, "in_mb_s": 0.0, "out_mb_s": 0.0},
  "disk": {"pct": 87.0, "used_gb": 420.0, "total_gb": 500.0, "read_mb_s": 1.2, "write_mb_s": 0.4, "busy_pct": 3.0},
  "zram": {"used_mb": 1100.0, "total_mb": 5000.0, "pct": 22.0, "compr_ratio": 2.4},
  "net": {"iface": "eno1", "up": true, "speed_mbps": 1000, "rx_bps": 120000.0, "tx_bps": 40000.0,
          "rx_total": 123456789, "tx_total": 98765432, "rx_session": 1234567, "tx_session": 765432}
}
```

PSI не отправляется; старые поля можно не слать, плата показывает `--`. Плата ретранслирует `metrics` web-клиентам как есть.

## 2. Метрики платы (кеша)

В `state.board`:

```json
"board": {
  "temp_c": 42.0,
  "uptime_s": 12345,
  "heap_free": 123456,
  "heap_min": 98765,
  "rssi": -55,
  "ip": "192.168.0.168",
  "fw": "0.13.0",
  "reset_reason": "power_on"
}
```

Температура — внутренний датчик ESP32 (подпись «температура чипа»). Если API недоступно — `--`. `reset_reason`: `power_on`, `software`, `panic`, `watchdog` и т. п. по `esp_reset_reason()`.

## 3. Флаги компонентов

`state.components`: `encoder`, `display`, `light_back`, `light_top`. Это **ручные** флаги (по умолчанию `true`), не автоопределение; хранятся на кеше в NVS, меняются через `config.set` (`comp.*`) и webui. Если флаг снят — блок скрывается/помечается, отсутствие компонента не ошибка. Кнопка «Сбросить флаги» в webui.

## 4. `metrics.config`

```json
{
  "interval_ms": 1000,
  "order": ["cpu", "ram", "gpu", "swap", "disk", "zram"],
  "enabled": {"cpu": true, "ram": true, "gpu": true, "swap": true, "disk": true, "zram": true},
  "main": ["cpu", "gpu", "ram"],
  "units": {"temp": "C", "mem": "auto", "net": "auto", "freq": "auto"},
  "colors": {"cpu": "#a9b665", "ram": "#7daea3", "gpu": "#d3869b",
             "swap": "#e78a4e", "disk": "#89b482", "zram": "#d8a657"},
  "thresholds": {"warn": 60, "crit": 85},
  "net": {"rx_color": "#89b482", "tx_color": "#7daea3", "scale": "auto"}
}
```

Правила: `interval_ms` 500..10000; `order` — включённые метрики без дублей; неизвестные `units` → `auto`; цвета `#rrggbb`; пороги 0..100, `warn < crit`; JSON в пределах общего лимита `config.set` 8 КБ; NVS кеши; отдаётся в `state.config.metrics`. Поле `main` (до 3 ID) принимается и возвращается для совместимости, но на главном экране кеши метрики не показываются. Кеша шлёт агенту `{"t":"metrics.config","interval_ms":N}` при подключении и изменении; агент применяет интервал на ходу без перезапуска.

## 5. История сети

- Кеша хранит 120 точек `[rx_bps, tx_bps]` в RAM (не в NVS), интервал — текущий `metrics.config.interval_ms`.
- `{"t":"net.history.get"}` → `{"t":"net.history","iface":"eno1","interval_ms":1000,"samples":[[120000.0,40000.0], ...]}`.
- Реализовано в webui на вкладке «Метрики»: ползунки интервала/порогов, чекбоксы и порядок, единицы, цвета, масштаб сети и живой предпросмотр. На вкладке «Сеть» — график до 120 точек, текущие значения и сброс локальной истории. На вкладке «Плата» — метрики кеши, блок платы-лент и флаги компонентов.

## 6. Форматирование

Проценты — целые; температура — целые °C или один знак; память — MB до 1024, дальше GB; скорость — B/s, KB/s, MB/s, GB/s; частота — MHz до 1000, дальше GHz; uptime — `3d 4h 12m`; RSSI — `-55 dBm`; пустые значения — `--`, не `0`.
