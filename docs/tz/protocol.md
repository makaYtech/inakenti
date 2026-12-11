# ТЗ: изменения протокола

Статус: черновик  
Связанные файлы: [`../tz.md`](../tz.md), [`ambilight.md`](ambilight.md), [`metrics.md`](metrics.md), [`boards.md`](boards.md)

## 1. Принципы

- Версия протокола остаётся **1**.
- Новые поля — необязательные; старые клиенты их игнорируют.
- Несовместимых изменений нет.
- Плата — источник правды по конфигу, сценам и состоянию.
- Webui и агент — клиенты; webui общается только с платой.
- Конфиг, который нужен агенту (ambilight, интервал метрик), плата пересылает агенту отдельными сообщениями.

## 2. Транспорт

| Что | Где | Формат |
|---|---|---|
| Управление | `ws://<кеша>/ws` | WebSocket, текстовые JSON-кадры |
| Зоны ambilight | UDP 4210, ПК-агент → плата-лент | бинарный `IK`-кадр |
| Команды лентам | UDP 4211, кеша → плата-лент | бинарный `LC`-кадр |
| Телеметрия лент | UDP 4212, плата-лент → кеша | бинарный `LT`-кадр |

Авторизации нет.

Роли плат и что при обрыве — в [`boards.md`](boards.md).

## 3. Рукопожатие

Плата отвечает версией прошивки:

```json
{"t":"hello","role":"device","proto":1,"fw":"0.11.0"}
```

Версия `0.11.0` — номер этапа; точный номер фиксируется при релизе.

## 4. Клиент → плата

### 4.1. `lights.set`

Добавляется режим `ambilight` для задней ленты:

```json
{"t":"lights.set","strip":"back","mode":"ambilight"}
```

Остальное без изменений:

```json
{"t":"lights.set","strip":"top","mode":"desk"}
{"t":"lights.set","strip":"back","mode":"color","color":"#ff8800","brightness":60,"speed":50}
```

- `ambilight` для `top` — ошибка `unsupported_mode`.
- `desk` для `top` — глобальная desk-сцена (см. ниже).
- `desk` для `back` — deprecated; трактуется как `off` с предупреждением.

### 4.2. `scene.set`

Удобная обёртка для сцен. Не заменяет `lights.set`, а дополняет.

```json
{"t":"scene.set","name":"desk","on":true}
{"t":"scene.set","name":"desk","on":false}
{"t":"scene.set","name":"ambient","on":true}
{"t":"scene.set","name":"ambient","on":false}
{"t":"scene.set","name":"all","on":true}
{"t":"scene.set","name":"all","on":false}
```

- `desk: true` — включить desk, сохранить снимок, погасить остальное.
- `desk: false` — выключить desk и восстановить снимок обеих лент.
- `ambient: true` — включить режим `ambilight` на задней.
- `ambient: false` — выключить заднюю (режим `off`).
- `all: false` — «весь свет выключить», сохранить снимок.
- `all: true` — «весь свет включить», восстановить снимок.

Ответ — обычный `state`.

### 4.3. `config.set`

Расширяется: `value` может быть не только скаляром, но и объектом/массивом.

```json
{"t":"config.set","key":"transition_ms","value":300}
{"t":"config.set","key":"ambi.config","value":{...}}
{"t":"config.set","key":"enc.config","value":{...}}
{"t":"config.set","key":"metrics.config","value":{...}}
{"t":"config.set","key":"comp.encoder","value":true}
```

Ключи:

| Ключ | Тип | Где живёт | Смысл |
|---|---|---|---|
| `sleep_after_s` | int | кеша | Сон, как сейчас |
| `lcd_brightness` | int | кеша | Яркость экрана, как сейчас |
| `transition_ms` | int 0..3000 | кеша + плата-лент | Плавность включения/выключения |
| `ambi.config` | object | кеша + плата-лент | Настройки ambilight (см. ниже) |
| `enc.config` | object | кеша | Привязки и тайминги энкодера |
| `metrics.config` | object | кеша | Порядок, единицы, цвета, интервал |
| `leds.ip` | string | кеша | Адрес платы-лент |
| `comp.encoder` | bool | кеша | Компонент в наличии |
| `comp.display` | bool | кеша | Компонент в наличии |
| `comp.light_back` | bool | плата-лент | Компонент в наличии |
| `comp.light_top` | bool | плата-лент | Компонент в наличии |
| `back.offset` | int | — | Deprecated, совместимость |
| `back.left_len` | int | — | Deprecated, совместимость |
| `back.right_len` | int | — | Deprecated, совместимость |
| `back.gap` | int | — | Deprecated, совместимость |
| `back.reverse` | bool | — | Deprecated, совместимость |

Ключи, которые кеша хранит у себя, но применяет через плату-лент (`transition_ms`, `ambi.config`, `comp.light_*`), кеша при изменении пересылает плате-лент `LC`-кадром.

Ошибки:

- `invalid_config` — неверный тип/диапазон.
- `unknown_key` — ключ не поддерживается.
- `too_large` — JSON больше 2 КБ.

При ошибке состояние не меняется, в `error` уходит причина.

`ambi.config`:

```json
{
  "enabled": true,
  "auto": true,
  "output": "DP-4",
  "sample": "bottom",
  "bottom_pct": 35,
  "zones": 50,
  "reverse": true,
  "fps": 30,
  "smoothing_ms": 120,
  "gamma": 2.2,
  "brightness": 80,
  "black_off": true,
  "max_width": 480,
  "preview": false
}
```

`enc.config` — см. [`encoder.md`](encoder.md).  
`metrics.config` — см. [`metrics.md`](metrics.md).

### 4.4. `ambi.preview.set`

```json
{"t":"ambi.preview.set","on":true}
```

Включает/выключает ретрансляцию предпросмотра web-клиентам.

### 4.5. `ambi.test`

```json
{"t":"ambi.test"}
```

Webui просит плату проверить захват. Плата пересылает `ambi.test` агенту; агент запускает короткую проверку и отвечает `ambi.status`. Результат виден в `state.ambi.error` и в webui.

### 4.6. `net.history.get`

```json
{"t":"net.history.get"}
```

Плата отвечает `net.history`.

### 4.7. `state.get`

Без изменений.

## 5. Агент → плата

### 5.1. `metrics`

Расширяется полями CPU/GPU/RAM/swap/disk/zram/net. Полный пример — в [`metrics.md`](metrics.md).

- PSI больше не отправляется.
- Старые поля можно не слать.
- Плата показывает `--`, если поля нет.

### 5.2. `ambi.status`

Новое сообщение: агент сообщает, удался ли захват.

```json
{"t":"ambi.status","ok":true,"backend":"wf-recorder","error":null}
{"t":"ambi.status","ok":false,"backend":null,"error":"capture_unavailable"}
```

- Плата хранит последний статус и отдаёт в `state.ambi`.
- `error` — короткий код, не текст для пользователя.
- Коды: `capture_unavailable`, `output_not_found`, `backend_crashed`, `permission_denied`.

### 5.3. Остальное

`track`, `volume`, `idle`, `sources`, `bye` — без изменений.

## 6. Плата → агент

### 6.1. `input`

Без изменений:

```json
{"t":"input","action":"play_pause"}
{"t":"input","action":"vol_delta","delta":2}
{"t":"input","action":"next"}
{"t":"input","action":"prev"}
{"t":"input","action":"like"}
```

Новые жесты (desk, ambient, меню) обрабатываются на плате и в `input` не уходят. В `input` уходит только то, что должен сделать агент/ПК.

### 6.2. `source.set`

Без изменений.

### 6.3. `ambi`

Команда захвата:

```json
{"t":"ambi","on":true,"fps":30,"left":{"zones":50},"right":{"zones":0}}
```

- `on: false` — остановить захват.
- `left.zones` — число зон основной ленты.
- `right.zones` — `0`, второй монитор не используется.
- Плата шлёт при каждом изменении потребности: включили ambient, ушли в idle, включили desk, уснули, ПК оффлайн.

### 6.4. `ambi.config`

Новое сообщение: настройки захвата для агента.

```json
{
  "t": "ambi.config",
  "config": {
    "output": "DP-4",
    "sample": "bottom",
    "bottom_pct": 35,
    "zones": 50,
    "reverse": true,
    "fps": 30,
    "max_width": 480
  }
}
```

- Плата отправляет при подключении агента и при изменении `ambi.config`.
- Агент применяет без перезапуска, если меняется только сэмплирование/яркость; при смене `output`/`max_width` перезапускает backend.
- Локальный флаг `--ambi fake/off` имеет приоритет.

### 6.5. `ambi.test`

Новое сообщение: плата пересылает агенту просьбу проверить захват.

```json
{"t":"ambi.test"}
```

Агент запускает короткую проверку backend и отвечает `ambi.status`. Если захват уже идёт, проверка не должна его прерывать надолго.

### 6.6. `metrics.config`

Новое сообщение: интервал метрик.

```json
{"t":"metrics.config","interval_ms":1000}
```

- Плата отправляет при подключении агента и при изменении `metrics.config.interval_ms`.
- Агент меняет период сэмплирования.

## 7. Плата → все

### 7.1. `state`

Добавляются поля:

```json
{
  "t": "state",
  "pc": true,
  "pc_idle": false,
  "sleeping": false,
  "lcd_on": true,
  "source": "spotify",
  "scene": "normal",
  "config": {},
  "lights": {},
  "effective": {},
  "power": {},
  "track": {},
  "volume": {},
  "metrics": {},
  "board": {},
  "components": {},
  "ambi": {},
  "net": {}
}
```

- `scene`: `normal` | `desk` | `all_off`.
- `lights`: **что реально горит** с учётом сцены и сна. В `desk` верхняя показана как `color` белая 100%, задняя — `off`; в `all_off` обе `off`. Запрошенное состояние хранится на плате отдельно и возвращается при выходе из сцены.
- `effective`: то же, что `lights`, оставлено для совместимости.
- `board`: метрики платы.
- `components`: флаги наличия.
- `ambi`: состояние ambilight.
- `net`: текущая сеть (дублируется внутри `metrics.net`, но удобно на верхнем уровне; можно оставить только в `metrics` — решается при реализации, чтобы не дублировать).

`state.ambi`:

```json
{
  "enabled": true,
  "active": true,
  "capture": true,
  "stale": false,
  "backend": "wf-recorder",
  "fps": 30,
  "zones": 50,
  "error": null
}
```

`state.leds` — состояние платы-лент (телеметрия `LT`):

```json
{
  "online": true,
  "ip": "192.168.0.169",
  "back_mode": "rainbow",
  "top_mode": "color",
  "back_ma": 850,
  "top_ma": 1200,
  "last_seq": 12345,
  "age_ms": 42,
  "armed": true
}
```

- `online: false` — плата-лент не отвечает; webui и экран показывают «ленты: нет связи».
- `last_seq` и `age_ms` — для отладки задержки кадров.
- `armed` — плата получила хотя бы одну команду/кадр и что-то показывает.
- В односоставной сборке (`inakenti-local`) поля `leds.ip`/`last_seq`/`age_ms` пустые: телеметрии нет, плата не разделена.

### 7.1.1. `leds` — адрес платы-лент (кеша → агент)

```json
{"t":"leds","ip":"192.168.0.169","online":true}
```

- Кеша шлёт агенту, когда впервые получила `LT` (узнала IP) и при изменении online.
- Агент по этому сообщению начинает слать `IK` напрямую на `ip`.
- Если у агента задан `--leds-ip` / `INAKENTI_LED_IP`, он игнорирует автоадрес.

`state.board` — см. [`metrics.md`](metrics.md).  
`state.components` — см. [`metrics.md`](metrics.md).

### 7.2. `ambi.preview`

Ретрансляция последнего кадра для webui:

```json
{"t":"ambi.preview","zones":[[255,0,0],[254,0,0], ...]}
```

- Не чаще 5 раз в секунду.
- Только если включён `ambi.preview` и есть web-клиент.
- Не входит в `state`, чтобы не раздувать снимок.

### 7.3. `net.history`

Ответ на `net.history.get`:

```json
{
  "t": "net.history",
  "iface": "eno1",
  "interval_ms": 1000,
  "samples": [[120000.0, 40000.0], [121000.0, 41000.0]]
}
```

- `samples` — массив `[rx_bps, tx_bps]`.
- 120 точек, интервал — текущий `metrics.config.interval_ms`.
- История в NVS не хранится.

### 7.4. `sources`, `error`

Без изменений.

## 8. UDP-кадр ambilight

### 8.1. Общее

Есть три UDP-канала (см. [`boards.md`](boards.md)):

| Порт | Имя | Откуда → куда | Зачем |
|---|---|---|---|
| 4210 | `IK` | ПК-агент → плата-лент | зоны ambilight |
| 4211 | `LC` | кеша → плата-лент | команды режима/сцены/цвета |
| 4212 | `LT` | плата-лент → кеша | телеметрия |

Все кадры начинаются с двух ASCII-букв: `IK`, `LC`, `LT`. Числа — little-endian. Неизвестная версия — кадр отбрасывается.

### 8.2. `IK` — зоны ambilight (ПК-агент → плата-лент, порт 4210)

Формат не меняется:

```
байты  поле
0-1    'I' 'K'
2      версия (1)
3-4    seq uint16 LE
5      n_left
6      n_right
7..    RGB × n_left, затем RGB × n_right
```

- `n_left = ambi.zones`, `n_right = 0`.
- Число зон (50) не связано с числом диодов задней ленты (49): плата интерполирует зоны на диоды.
- Плата-лент выбрасывает кадры, если ambilight не активен, seq не новее принятого или прошло меньше 200 мс с прошлого принятого кадра.
- Адрес платы-лент агент узнаёт от кеши сообщением `leds` (см. ниже) или из `--leds-ip`/`INAKENTI_LED_IP`. Пока адрес неизвестен, агент шлёт `IK` на кешу — это работает только в односоставной сборке.

### 8.3. `LC` — команды кеша → плата-лент (порт 4211)

Команды редкие, но с подтверждением по телеметрии (`LT`). Формат — текст-команда внутри бинарного конверта, чтобы не парсить JSON на горячем пути:

```
байты  поле
0-1    'L' 'C'
2      версия (1)
3      тип команды
4..    payload по типу
```

| Тип | Имя | Payload |
|---|---|---|
| 1 | `set_mode` | `side`(0 back,1 top), `mode`(1 байт), `r`,`g`,`b`, `brightness`, `speed` |
| 2 | `set_scene` | `scene`(0 normal,1 desk,2 all_off) |
| 3 | `set_ambi_cfg` | `fps`, `smoothing_ms`, `gamma×10`, `brightness`, `black_off`, `zones`, `reverse`, `max_width`, `transition_ms`, `color_invert` |
| 4 | `ping` | — (кеша раз в 2 с вместе с полной синхронизацией; плата-лент отвечает `LT`) |
| 5 | `set_sleep` | `asleep`(0/1): кеша уснула, ленты гаснут; `lights` и сцена не меняются |

Режимы (`mode`): `0 off`, `1 color`, `2 rainbow`, `3 chase`, `4 breathe`, `5 desk`, `6 ambilight`.
Для задней ленты `desk` означает `off` (desk — сцена верхней).

Полная синхронизация кеши — это `set_mode` для обеих лент, `set_scene`, `set_ambi_cfg` и `ping` подряд. Она идёт при каждом изменении света/настроек и раз в 2 с как keepalive: после потери части пакетов или перезагрузки платы состояние догоняется само. `set_ambi_cfg` несёт те и `transition_ms`, которые не приходят в `set_mode`.

- Кеша шлёт `set_mode`/`set_scene` при каждом действии пользователя/меню/сцены.
- `set_ambi_cfg` — при изменении настроек ambilight в webui.
- `transition_ms` едет в `set_ambi_cfg` (переходы выполняет плата-лент).
- `color_invert` инвертирует RGB зон до проверки `black_off`: белый экран остаётся белым, а не гаснет как «чёрный кадр».

### 8.4. `LT` — телеметрия плата-лент → кеша (порт 4212)

```
байты  поле
0-1    'L' 'T'
2      версия (1)
3      flags (бит0 ambi_active, бит1 ambi_stale, бит2 leds_ok)
4-5    back_ma uint16 LE
6-7    top_ma uint16 LE
8      back_mode
9      top_mode
10-11  last_seq uint16 LE
```

- `flags`: бит0 — ambilight активен; бит1 — кадры устарели (лента гаснет); бит2 — плата получила хотя бы одну команду/кадр (`armed`).
- Плата-лент шлёт по событию (смена режима, ошибка, `ping`) и раз в секунду.
- Кеша кладёт данные в `state.leds` и `state.ambi`; webui показывает фактическую мощность и статус. Моде, `seq` и IP платы берутся из `LT`, не из запрошенного состояния кеши.

Кеша принимает `LT` на порт 4212. Если `LT` нет дольше 3.5 с — `state.leds.online=false`, мощность обнуляется, экран/webui показывают «ленты: нет связи».

### 8.5. Совместимость

- Односоставная сборка (`LEDS_LOCAL`) шлёт `LC`/`LT` самой себе не по сети, а через прямой вызов; формат тот же.
- Старый агент, который шлёт `IK` на кешу, перестаёт работать штатно: кеша больше не слушает 4210. Агент надо перенастроить на адрес платы-лент (`ambi.output`).


## 9. Семантика сцен

### 9.1. `normal`

Обычный режим: каждая лента живёт своей жизнью.

### 9.2. `desk`

- Верхняя — белый 100%.
- Задняя — выключена.
- Ambilight — приостановлен.
- Desk — оверлей: запрошенное состояние `lights` не меняется.
- Выход — просто снять оверлей, ленты возвращаются к тому, что было до desk.
- Выход через другой режим (например, включили ambient) — верхняя в 0 + подсказка «Вернуть верхнюю ленту?». Снимок только верхней, в RAM.

### 9.3. `all_off`

- Обе ленты выключены.
- Это тоже оверлей: запрошенное состояние `lights` сохраняется.
- `all: true` — вернуться к сцене, которая была до выключения (`normal` или `desk`).

Снимки высокоуровневых сцен не переживают перезагрузку. После перезагрузки — `normal`, ленты из NVS.

## 10. Хранение

- `lights2` — состояние лент, как сейчас.
- `source` — выбранный источник.
- `sleep_after_s`, `lcd_brightness` — как сейчас.
- `transition_ms`.
- `ambi.config` — JSON, ≤ 2 КБ.
- `enc.config` — JSON, ≤ 2 КБ.
- `metrics.config` — JSON, ≤ 2 КБ.
- `comp.*` — bool.
- Legacy-ключи `back.*` читаются, но не используются.

Если JSON битый — применяются значения по умолчанию, в лог пишется ошибка.

## 11. Совместимость

- Старый webui без новых полей продолжает работать: он просто не показывает новые настройки.
- Старый агент без `ambi.status` работает: плата считает статус неизвестным.
- Новый агент со старым firmware: новые поля метрик игнорируются, `ambi.status` игнорируется.
- Новый webui со старым firmware: `scene.set`/`ambilight` вернут `error`; webui показывает сообщение «прошивка старая».
- `proto` не меняется; при несовместимом изменении — `proto: 2`.

## 12. Примеры

Включить ambient:

```json
{"t":"scene.set","name":"ambient","on":true}
```

Плата → агент:

```json
{"t":"ambi.config","config":{"output":"DP-4","sample":"bottom","bottom_pct":35,"zones":50,"reverse":true,"fps":30,"max_width":480}}
{"t":"ambi","on":true,"fps":30,"left":{"zones":50},"right":{"zones":0}}
```

Агент → плата:

```json
{"t":"ambi.status","ok":true,"backend":"wf-recorder","error":null}
```

Плата → все:

```json
{"t":"state","scene":"normal","lights":{"back":{"mode":"ambilight"}},"ambi":{"enabled":true,"active":true,"capture":true,"stale":false,"backend":"wf-recorder","fps":30,"zones":50,"error":null}}
```

Включить desk во время ambient:

```json
{"t":"scene.set","name":"desk","on":true}
```

Плата → агент:

```json
{"t":"ambi","on":false,"fps":30,"left":{"zones":50},"right":{"zones":0}}
```

Включить ambient во время desk:

```json
{"t":"scene.set","name":"ambient","on":true}
```

Плата:

- desk выключается, верхняя гаснет;
- задняя переходит в ambilight;
- в `state` появляется `restore_prompt: true` (или отдельное сообщение `prompt`); короткое нажатие возвращает верхнюю.

Для подсказки добавляем в `state`:

```json
"prompt": {"id":"restore_top","text":"Вернуть верхнюю ленту?","ms_left":3000}
```

Короткое нажатие энкодера в это время обрабатывается платой локально.

## 13. Открытые вопросы к ревью

1. Нужен ли `scene` в `state`, или достаточно `lights` + `prompt`.
2. Дублировать ли `net` на верхнем уровне `state` или оставить только в `metrics`.
3. Нужно ли отдельное сообщение `prompt` вместо поля в `state`.
4. Хранить ли снимки сцен в NVS (сейчас — только RAM).
