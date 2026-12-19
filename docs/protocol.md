# Протокол inakenti, версия 1

Источник правды по свету, сценам, меню и настройкам — **кеша** (ESP32-S3, `inakenti`). Второе устройство — **плата-лент** (`inakenti-leds`): держит обе ленты, принимает зоны ambilight от ПК-агента и команды от кеши. Односоставная сборка `inakenti-local` (`LEDS_LOCAL`) делает всё на одной плате.

Авторизации нет (домашняя сеть). Клиентов WebSocket может быть несколько: обычно один `agent` и любое число `web`.

## Транспорт

| Что | Где | Формат |
|---|---|---|
| Управление и события | `ws://<кеша>/ws` (порт 80) | WebSocket, текстовые кадры, JSON-объект в каждом |
| Зоны ambilight | UDP 4210, ПК-агент → плата-лент | бинарный `IK` |
| Команды лентам | UDP 4211, кеша → плата-лент | бинарный `LC` |
| Телеметрия лент | UDP 4212, плата-лент → кеша | бинарный `LT` |

## Рукопожатие

Первое сообщение клиента обязано быть `hello`. Иначе плата отвечает `error` и закрывает соединение.

```json
{"t":"hello","role":"agent","proto":1,"name":"desktop"}
```

`role`: `agent` (ПК-агент) или `web` (интерфейс). Ответ:

```json
{"t":"hello","role":"device","proto":1,"fw":"0.13.0"}
```

Сразу после `hello` плата присылает полный `state` (веб-клиенту ещё и `sources`). Любое сообщение от `agent` считается признаком жизни ПК. Тишина дольше 5 секунд означает «ПК оффлайн».

## Агент → плата

| `t` | Поля | Когда |
|---|---|---|
| `track` | `artist`, `title`, `album`, `len_ms`, `pos_ms`, `status` (`playing`/`paused`/`stopped`), `liked` (`true`/`false`/`null`), `art_url` (необяз.) | смена трека, паузы, перемотки; позицию плата интерполирует сама |
| `volume` | `pct` (0..100), `muted` | смена громкости |
| `metrics` | см. [`metrics.md`](metrics.md) | с интервалом `metrics.config.interval_ms` |
| `idle` | `idle` (bool) | niri сообщил об idle/возвращении |
| `sources` | `active`, `list[{id,label}]` | список MPRIS-плееров; при подключении и изменении |
| `ambi.status` | `ok`, `backend`, `error` | удался ли захват экрана |
| `bye` | — | агент завершается: ПК сразу считается оффлайн |

Строки в UTF-8. Перевод в шрифты экрана делает плата.

Формат `metrics`: расширенные поля CPU (ядра, турбо, частота), RAM free, GPU VRAM, диск (занятость, R/W, busy), zram, сеть — см. [`metrics.md`](metrics.md). PSI не отправляется. Плата ретранслирует `metrics` web-клиентам как есть.

## Плата → агент

| `t` | Поля | Смысл |
|---|---|---|
| `input` | `action`: `play_pause` / `next` / `prev` / `like` / `vol_delta`; для `vol_delta` ещё `delta` (целое, шаги в %) | действие пользователя с энкодера |
| `source.set` | `player` (id MPRIS-плеера) | плата просит агента переключиться на выбранный источник |
| `ambi` | `on` (bool), `fps`, `left.zones`, `right.zones` | включить/выключить захват и сколько зон слать |
| `ambi.config` | `config{output,sample,bottom_pct,zones,reverse,fps,max_width}` | настройки захвата; при подключении агента и изменении |
| `ambi.test` | — | проверить backend и ответить `ambi.status` |

`ambi` приходит при каждом изменении потребности (включили ambilight, ПК ушёл в idle, плата уснула, включили desk). Число зон берётся из калибровки на плате.

## Веб/агент → плата

| `t` | Поля |
|---|---|
| `lights.set` | `strip` (`back`/`top`), любые из: `mode`, `color`, `brightness` (0..100), `speed` (0..100) |
| `scene.set` | `name` (`desk`/`ambient`/`all`/`restore_top`), `on` (bool) |
| `config.set` | `key`, `value` (скаляр или JSON-объект) |
| `source.set` | `player` (id из `sources`); можно из webui, плата перешлёт агенту и запомнит |
| `ambi.preview.set` | `on` (bool) |
| `ambi.test` | — |
| `state.get` | — |
| `net.history.get` | — | история сети (120 точек из RAM кеши) |

Ленты: `back` — GPIO47, 49 диодов, задняя; `top` — GPIO21, 43 диода, верхняя.
Режимы: `off`, `color`, `rainbow`, `chase`, `breathe`, `desk`, `ambilight`.
- `ambilight` доступен только задней ленте: цвет берётся из кадров агента, `color` и `speed` не используются, яркость — из `ambi.config.brightness`.
- `desk` для `top` — глобальная сцена desk. `desk` для `back` устарел и трактуется как `off`.
Цвета: `red`, `green`, `blue`, `white` или `#rrggbb`.
`speed` влияет только на анимации (`rainbow`, `chase`, `breathe`).
В сцене `desk` верхняя горит белым на максимум в пределах лимита тока и получает приоритет.

### Сцены

- `scene.set name=desk on=true` — включить desk: сохранить снимок обеих лент, верхняя белый 100%, задняя off, ambilight приостановлен.
- `desk on=false` — выключить desk и восстановить снимок.
- `ambient on=true` — включить режим `ambilight` на задней. Во время desk desk выключается без восстановления верхней, появляется подсказка `restore_top`.
- `ambient on=false` — выключить заднюю (`off`).
- `all on=false` — «весь свет выключить», сохранить снимок (включая факт desk).
- `all on=true` — «весь свет включить», восстановить снимок.
- `restore_top on=true` — вернуть верхнюю ленту из `restoreTopSnapshot`, пока активна подсказка.

Снимки сцен живут в RAM и не переживают перезагрузку. После перезагрузки — `normal`, ленты из NVS.

### Ключи `config.set`

| Ключ | Тип | Где живёт | Смысл |
|---|---|---|---|
| `sleep_after_s` | int 10..86400 | кеша | сон при оффлайн-ПК и бездействии (по умолч. 600) |
| `lcd_brightness` | int 0..100 | кеша | яркость подсветки экрана |
| `transition_ms` | int 0..3000 | кеша + плата-лент | плавность включения/выключения (по умолч. 300) |
| `ambi.config` | object | кеша + плата-лент | настройки ambilight; см. [`ambilight.md`](ambilight.md) |
| `enc.config` | object | кеша | привязки и тайминги энкодера; см. [`encoder.md`](encoder.md) |
| `metrics.config` | object | кеша | настройки метрик; см. [`metrics.md`](metrics.md) |
| `screen.config` | object | кеша | раскладка главного экрана 320×240; см. раздел ниже |
| `comp.encoder` / `comp.display` / `comp.light_back` / `comp.light_top` | bool | кеша | ручные флаги компонентов |
| `back.offset`, `back.left_len`, `back.right_len`, `back.gap`, `back.reverse` | int/bool | — | deprecated, читаются для совместимости, не используются |

Ключи, которые кеша применяет через плату-лент (`transition_ms`, `ambi.config`), при изменении пересылаются `LC`-кадрами. Ошибки приходят в `error.msg`: `invalid_config: ...`, `unknown_key: ...`, `too_large` (JSON > 8 КБ). При ошибке состояние не меняется. Прошивка применяет `sleep_after_s`, `lcd_brightness`, `transition_ms`, `enc.config`, `ambi.config`, `metrics.config`, `screen.config` и `comp.*`. `metrics.config` ограничен общим лимитом сообщения `config.set` 8 КБ.

#### `screen.config` — главный экран

```json
{
  "t": "config.set",
  "key": "screen.config",
  "value": {
    "template": "player",
    "bg": "#282828",
    "elements": [
      {"type": "box", "x": 0, "y": 0, "w": 320, "h": 26, "color": "#32302f", "radius": 0},
      {"type": "line", "x": 0, "y": 26, "w": 320, "h": 2, "color": "#d8a657", "color2": "#e78a4e"},
      {"type": "text", "x": 16, "y": 38, "w": 288, "h": 40, "text": "{track.title}",
       "color": "#d4be98", "bg": "#32302f", "font_family": "sans", "font_size": 30,
       "font_weight": 400, "font_italic": false, "letter_spacing": 0,
       "align": "left", "marquee": true},
      {"type": "bar", "x": 46, "y": 124, "w": 160, "h": 12, "field": "track.progress",
       "color": "#d8a657", "color2": "#e78a4e", "rail": "#45403d", "bg": "#32302f", "knob": true},
      {"type": "icon", "x": 16, "y": 118, "w": 24, "h": 24, "field": "track.status",
       "color": "#a9b665", "bg": "#32302f"}
    ]
  }
}
```

- `template` — строка до 15 символов (обычно `default`, `player`, `metrics`, `minimal`, `status` или `custom`); `bg` — `#rrggbb`. Пустые `elements` или `template: "default"` возвращают встроенный экран прошивки и сбрасывают пользовательскую раскладку.
- Элементов не больше 20. Координаты и размеры целые, элементы целиком в пределах 320×240. Высота `text`/`bar`/`icon` — не больше 64 px, иконка — не меньше 4×4. `bar` с `knob: true` требует `y >= 3`, `y + h + 3 <= 240` и `h <= 58`.
- Цвета — `#rrggbb`. `text`: `text`, `bg`, `font_family` (`sans`/`mono`/`serif`), `font_size` (целое 6..64 px), `font_weight` (целое 100..900; 400 — обычный, 700 — жирный; на плате синтетически утолщается до 3 px), `font_italic` (bool, синтетический наклон), `letter_spacing` (целое −4..16 px), `align` (`left`/`center`/`right`), `marquee` (bool). Старое поле `font` (`small`/`medium`/`large`/`xl`/`title`/`sub`) принимается при разборе для совместимости и переводится в `font_family`/`font_size`/`font_weight`; в `state` всегда отдаются новые поля. Размер шрифта на плате получается масштабированием ближайшей кириллической гарнитуры U8g2, поэтому произвольный размер в диапазоне 6–64 px доступен без фиксированного списка пресетов. В `text` поддерживаются поля в фигурных скобках: трек (`track.title`, `track.artist`, `track.album`, `track.pos`, `track.len`, `track.time`, `track.status`, `track.liked`, `track.progress`, `track.playing`), источник/устройство (`source.label`, `device.name`, `device.ip`, `pc.status`, `pc.online`, `scene`, `light.back`, `light.top`), громкость (`volume.pct`, `volume.text`, `volume.muted`), метрики (`metrics.cpu.pct`, `metrics.cpu.temp`, `metrics.cpu.cores`, `metrics.cpu.turbo`, `metrics.cpu.freq`, `metrics.ram.*`, `metrics.gpu.*`, `metrics.gpu.vram_*`, `metrics.swap.*`, `metrics.disk.*`, `metrics.zram.*`, `metrics.net.rx`, `metrics.net.tx`, `metrics.net.iface`, `metrics.net.up`, `metrics.net.speed`) и плата (`board.temp`, `board.uptime`, `board.heap`, `board.rssi`, `board.fw`, `board.ip`). Неизвестное поле выводит `?`.
- `bar`: `field` — процентное поле (`track.progress`, `volume.pct`, `metrics.cpu.pct`, `metrics.ram.pct`, `metrics.gpu.pct`, `metrics.gpu.vram_pct`, `metrics.swap.pct`, `metrics.disk.pct`, `metrics.zram.pct`), цвета `color`→`color2`, `rail`, фон `bg`, `knob`.
- `icon`: `field` — `track.status`, `track.liked`, `pc.online`, `volume.muted`, `light.back`, `light.top`, `track.playing`; цвета `color`, фон `bg`.
- Строки `text` и `field` — до 71 байта UTF-8, без управляющих символов. Карточки (`box`) и линии (`line`) рисуются под текстом/полосами/иконками.
- Конфиг сохраняется в NVS кеши и переживает перезагрузку; после применения экран перерисовывается сразу, кеши текста/полос/иконок сбрасываются. В `state` он возвращается как `config.screen` в том же формате.

## Плата → все

| `t` | Смысл |
|---|---|
| `state` | полный снимок; рассылается при любом изменении |
| `sources` | список источников музыки (`active`, `list`), рассылается web-клиентам |
| `ambi.preview` | `zones[[r,g,b],...]` — предпросмотр кадров, не чаще 5 раз в секунду, только если включён `ambi.preview` и есть web-клиент |
| `error` | `{"t":"error","for":"<t>","msg":"..."}` |

Сообщения агента `track`, `volume`, `metrics` плата ретранслирует клиентам `web` как есть.

`state` (текущий):

```json
{
  "t": "state",
  "pc": {"online": true, "idle": false},
  "sleeping": false,
  "lcd_on": true,
  "source": "spotify",
  "fw": "0.13.0",
  "scene": "normal",
  "config": {
    "sleep_after_s": 600,
    "lcd_brightness": 100,
    "transition_ms": 300,
    "enc": {"rotate": "volume", "hold_rotate": "next_prev", "click": "play_pause",
            "double_click": "menu", "triple_click": "like", "long_press": "desk_toggle",
            "click_hold": "ambient_toggle", "double_ms": 320, "triple_ms": 600,
            "long_ms": 700, "click_hold_ms": 700, "click_hold_window_ms": 400,
            "volume_step": 2, "volume_accel": true, "invert_rotation": false},
    "screen": {"template": "default", "bg": "#282828", "elements": []},
    "ambi": {"enabled": false, "auto": true, "output": "auto", "sample": "bottom",
             "bottom_pct": 35, "zones": 49, "reverse": true, "fps": 30,
             "smoothing_ms": 120, "gamma": 2.2, "brightness": 80, "black_off": true,
             "max_width": 480, "preview": false, "color_invert": false},
    "metrics": {"interval_ms": 1000, "order": ["cpu", "ram", "gpu", "swap", "disk", "zram"],
                "enabled": {"cpu": true, "ram": true, "gpu": true, "swap": true, "disk": true, "zram": true},
                "main": ["cpu", "gpu", "ram"],
                "units": {"temp": "C", "mem": "auto", "net": "auto", "freq": "auto"},
                "colors": {"cpu": "#a9b665", "ram": "#7daea3", "gpu": "#d3869b",
                           "swap": "#e78a4e", "disk": "#89b482", "zram": "#d8a657"},
                "thresholds": {"warn": 60, "crit": 85},
                "net": {"rx_color": "#89b482", "tx_color": "#7daea3", "scale": "auto"}}
  },
  "components": {"encoder": true, "display": true, "light_back": true, "light_top": true},
  "board": {"temp_c": 42.0, "uptime_s": 12345, "heap_free": 123456, "heap_min": 98765,
            "rssi": -55, "ip": "192.168.0.168", "fw": "0.13.0", "reset_reason": "power_on"},
  "lights": {"back": {"mode": "rainbow", "color": "#ffffff", "brightness": 60, "speed": 50},
             "top": {"mode": "color", "color": "#ffffff", "brightness": 100, "speed": 50}},
  "effective": {"back": {"mode": "rainbow"}, "top": {"mode": "color"}},
  "ambi": {"enabled": false, "active": false, "capture": false, "stale": false,
           "backend": null, "fps": 30, "zones": 49, "error": null},
  "prompt": null,
  "power": {"back_ma": 850, "top_ma": 1200, "total_ma": 2050, "budget_ma": 4000, "limited": false},
  "leds": {"online": true, "ip": "192.168.0.216", "back_mode": "rainbow", "top_mode": "color",
           "back_ma": 850, "top_ma": 1200, "last_seq": 12345, "age_ms": 42, "armed": true}
}
```

- `pc` — `online` и `idle`; в старых клиентах использовалось `pc` как bool.
- `scene`: `normal` | `desk` | `all_off`.
- `lights` — запрошенное пользователем (с учётом сцены через `effective`), `effective` — что реально горит с учётом сцены, сна, оффлайна.
- `prompt`: `{"id":"restore_top","text":"Вернуть верхнюю ленту?","ms_left":3000}` или `null`.
- `power`: расчётный ток `back_ma`, `top_ma`, `total_ma`, `budget_ma`, `limited`.
- `leds` — телеметрия платы-лент (`LT`). В `inakenti-local` поля IP/seq/age пустые. `online:false` — нет `LT` дольше 3.5 с; webui и экран показывают «ленты: нет связи».
- `ambi` в `state`: `enabled` — задняя в режиме `ambilight`; `active` — захват нужен сейчас; `capture` — агент подтвердил захват; `stale` — кадров нет дольше 1.5 с (`AMBI_STALE_MS=1500`); `backend` — `screencap`/`grim`/`fake`/`null`; `error` — код вида `capture_unavailable`.
- В старом `state` также были `track`, `volume`, `metrics`; сейчас они идут отдельными сообщениями (агент ретранслируется web-клиентам как есть).
- `config.metrics`, `components`, `board` — см. [`metrics.md`](metrics.md); `net.history` приходит в ответ на `net.history.get`.

### `leds` — адрес платы-лент (кеша → агент)

```json
{"t":"leds","ip":"192.168.0.216","online":true}
```

Кеша шлёт агенту, когда впервые получила `LT` (узнала IP) и при изменении online. Агент по этому сообщению начинает слать `IK` напрямую на `ip`. Если у агента задан `--leds-ip` / `INAKENTI_LED_IP`, он игнорирует автоадрес.

## Источники музыки

Агент раз в 2 секунды спрашивает `playerctl -l` и присылает плате `sources`. В списке все MPRIS-плееры: Spotify, `spotifast`, Telegram, отдельные экземпляры Firefox/Chromium (в них может играть YouTube). Ярлыки задаёт агент, id — имя MPRIS.

На плате **двойное нажатие** энкодера открывает меню: Desk, Ambient, Метрики (третий), Весь свет, Сеть, Плата, Источник музыки, Закрыть. В списке источников вращение выбирает, короткое нажатие применяет, долгое — назад. Выбор источника сохраняется в NVS; после перезагрузки плата просит агента переключиться на него, если он есть в списке, иначе выбирает первый доступный. В webui тот же выбор доступен в списке «Источник».

## Логика, которую реализует прошивка

1. **Оффлайн ПК:** нет сообщений от агента 5 с. Ambilight гаснет.
2. **Idle ПК** (`idle: true`): гаснет только ambilight. Остальной свет и экран не трогаются.
3. **Сон:** ПК оффлайн **и** нет действий с энкодера дольше `sleep_after_s`; пока открыто меню, сон не наступает. Гаснет всё (обе ленты, подсветка экрана), **кроме режима `desk`**. Будит любое действие энкодера, команда из webui или возвращение ПК.
4. **Лимит тока 4000 мА** (БП 25 Вт, 5 В, запас 20%). Ток считается по реальным цветам каждого кадра: `1 мА` на включённый диод + `20 мА` за каждый полный цветовой канал. Приоритет: `desk → ambilight → остальное`.
5. Настройки света, выбранный источник, `transition_ms`, `enc.config`, `ambi.config`, `metrics.config` и `screen.config` хранятся в NVS и переживают перезагрузку.
6. Подсказка `restore_top`: при уходе с desk в другой режим верхняя гаснет в 0, появляется подсказка на 3 с; короткое нажатие возвращает верхнюю, таймаут/вращение/другое действие оставляет её выключенной.

## UDP-кадры

Все кадры начинаются с двух ASCII-букв: `IK`, `LC`, `LT`. Числа — little-endian. Неизвестная версия или короткий размер — кадр отбрасывается.

### `IK` — зоны ambilight (ПК-агент → плата-лент, порт 4210)

```
байты  поле
0-1    'I' 'K'
2      версия (1)
3-4    seq uint16 LE
5      n_left  (число зон)
6      n_right (0)
7..    RGB × n_left, затем RGB × n_right (3 байта на зону; усреднённый sRGB)
```

49 зон → 154 байта, 50 зон → 157 байт. `n_left` 1..64, `n_right` 0..64 (для задней 49 диодов используется `n_left = zones`, `n_right = 0`). Плата-лент выбрасывает кадры, если ambilight не активен, а также дубликаты/опоздавшие `seq`: в пределах 500 мс от прошлого принятого кадра `seq` обязан расти; после паузы > 500 мс (перезапуск агента) новый `seq` принимается. Агент шлёт на адрес платы-лент из `leds` или `--leds-ip`/`INAKENTI_LED_IP`; пока адрес неизвестен, шлёт на кешу (работает только в односоставной сборке). Сглаживание, гамма, `black_off`, `color_invert`, маппинг зон и `reverse` — на плате-лент. При отсутствии кадров дольше 1.5 с (`AMBI_STALE_MS=1500`) лента плавно гаснет, `stale` ставится в `LT`, режим остаётся. `IK` не перезаписывает адрес кеши для `LT` (он берётся из `LC`), поэтому телеметрия при активном ambilight не уходит на ПК.

### `LC` — команды кеша → плата-лент (порт 4211)

```
байты  поле
0-1    'L' 'C'
2      версия (1)
3      тип команды
4..    payload
```

| Тип | Имя | Payload |
|---|---|---|
| 1 | `set_mode` | `side`(0 back,1 top), `mode`(1 байт), `r`, `g`, `b`, `brightness`, `speed` (всего 11 байт) |
| 2 | `set_scene` | `scene` (0 normal, 1 desk, 2 all_off) |
| 3 | `set_ambi_cfg` | `fps`(1), `smoothing_ms`(2), `gamma×10`(1), `brightness`(1), `black_off`(1), `zones`(1), `reverse`(1), `max_width`(2), `transition_ms`(2), `color_invert`(1) — payload 13 байт, кадр 17 байт |
| 4 | `ping` | — (кеша раз в 2 с вместе с полной синхронизацией; плата отвечает `LT` и запоминает IP кеши) |
| 5 | `set_sleep` | `asleep` (0/1): кеша уснула, ленты гаснут, `lights` и сцена не меняются |

Режимы (`mode`): `0 off`, `1 color`, `2 rainbow`, `3 chase`, `4 breathe`, `5 desk`, `6 ambilight`. Для задней ленты `desk` означает `off`.

Полная синхронизация кеши — `set_mode` для обеих лент, `set_scene`, `set_ambi_cfg`, `ping` подряд. Идёт при каждом изменении света/настроек и раз в 2 с как keepalive: после потери пакетов или перезагрузки платы состояние догоняется само.

### `LT` — телеметрия платы-лент → кеша (порт 4212)

```
байты  поле
0-1    'L' 'T'
2      версия (1)
3      flags (бит0 ambi_active, бит1 ambi_stale, бит2 armed)
4-5    back_ma uint16 LE
6-7    top_ma uint16 LE
8      back_mode
9      top_mode
10-11  last_seq uint16 LE
```

Плата-лент шлёт по событию (смена режима, ошибка, `ping`) и раз в секунду на адрес кеши, выученный из `LC` (`IK` его не меняет; до первого `LC` — broadcast). Кеша кладёт данные в `state.leds` и `state.ambi`. Если `LT` нет дольше 3.5 с — `state.leds.online=false`, мощность обнуляется.

### Совместимость

- Односоставная сборка (`LEDS_LOCAL`) шлёт `LC`/`LT` самой себе не по сети, а через прямой вызов; формат тот же.
- Старый агент, который шлёт `IK` на кешу, штатно работает только в односоставной сборке.
- Поиск платы-лент: кеша шлёт `LC` на broadcast `255.255.255.255:4211`, пока не выучила IP; плата отвечает `LT` на адрес отправителя, кеша запоминает IP в NVS и отдаёт агенту.

## Версионирование

`proto` в `hello` — 1. Новые необязательные поля добавлять можно, неизвестные поля игнорируются. Несовместимое изменение — `proto: 2`, плата отвергает чужой.
