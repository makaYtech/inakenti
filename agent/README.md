# ПК-агент inakenti

Подключается к плате по WebSocket (`docs/protocol.md`) и шлёт ей: трек, громкость, расширенные метрики системы и сети, простой ПК. Принимает команды с энкодера (play/pause, next, prev, громкость, лайк), просьбу включить ambilight и `metrics.config`. Кадры ambilight шлёт напрямую на плату-лент по UDP.

Зависимости: `websockets` и, только для лайков, `spotipy`. Метрики читаются из `/proc` и `/sys` без `psutil` и без root.

Нужные программы: `playerctl`, `wpctl` (PipeWire), `pactl` (для событий громкости), `swayidle` (простой, необязательно).

## Установка

```
cd agent
python -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt
```

Без Spotify: `pip install websockets`, запускать с `--no-spotify`.

## 1. Сначала посмотри, что агент видит в системе (без платы)

```
python -m inakenti_agent probe
```

Покажет найденные датчики CPU и GPU, метрики, что играет в Spotify и громкость. Это самый быстрый способ проверить на твоих реальных данных. Результат пришли мне.

## 2. С настоящей платой

```
python -m inakenti_agent run                       # ws://inakenti.local/ws
python -m inakenti_agent run --device ws://192.168.1.50/ws
INAKENTI_DEVICE=ws://192.168.1.50/ws python -m inakenti_agent run
```

Агент сам переподключается, если плата недоступна или перезагрузилась.

## Источник музыки

Агент раз в 2 секунды смотрит `playerctl -l` и отправляет на плату список MPRIS-плееров. В него попадают Spotify, `spotifast`, Telegram и отдельные экземпляры Firefox/Chromium (в них может играть YouTube). Выбор источника хранится на плате в NVS: после перезагрузки она сама пришлёт агенту `source.set` с сохранённым id. Если такого плеера больше нет, плата выберет первый доступный.

На плате меню открывается двойным нажатием энкодера; в webui есть такой же список «Источник». Флаг `--player` задаёт стартовый источник, если на плате ещё ничего не сохранено.

## Spotify (лайки)

Названия треков приходят из MPRIS и API не нужен. API нужен только для лайков.

- Настройки берутся из `.env` с теми же именами, что в старом проекте: `SPOTIFY_CLIENT_ID`, `SPOTIFY_CLIENT_SECRET`, `SPOTIFY_REDIRECT_URI`, `SPOTIFY_PROXY`. Ищется по порядку: `$INAKENTI_ENV`, текущий каталог, `agent/.env`, корень репозитория, `~/.config/inakenti/.env`.
- Токен кеш `~/spotify_cache`, как раньше. Я сузил запрашиваемые права до `user-library-read user-library-modify`. Старый токен с более широкими правами должен подойти. Если нет, выполни один раз: `python -m inakenti_agent spotify-login`.
- Если токена нет или .env не заполнен, агент пишет предупреждение и работает без лайков. Интерактивных запросов в фоне нет.

## Автозапуск в niri

В `config.kdl`:
```
spawn-at-startup "sh" "-c" "cd ~/inakenti/agent && exec .venv/bin/python -m inakenti_agent run"
```
Путь поправь под себя. Systemd не нужен.

## Простой ПК

Агент запускает `swayidle -w timeout 600 'echo IDLE' resume 'echo ACTIVE'` и читает его вывод. Через 10 минут простоя плата гасит ambilight. Таймаут: `--idle-timeout`. Не нужно: `--no-idle`.

## Метрики и сеть

Агент периодически (интервал `metrics.config.interval_ms` 500..10000 мс, по умолчанию 1000) шлёт сообщение `metrics`: CPU (загрузка, температура, ядра, частота, турбо), RAM free, GPU (нагрузка, температура, Вт, VRAM), swap, диск (занятость, R/W без swap, busy), zram и сеть (интерфейс, линк, скорость, RX/TX, суммы за всё время и сессию). PSI не используется. Интервал меняется на ходу по `metrics.config` от кеши, без перезапуска.

## Ambilight

По умолчанию `--ambi auto`: агент захватывает основной монитор, сэмплирует полосу (`stripes`/`bottom`/`average`, по умолчанию `bottom_pct=35`) в зоны (`zones` 1..64, по умолчанию 49) и шлёт UDP-кадры `IK` на плату-лент (адрес из `state.leds`, `--leds-ip` или `INAKENTI_LED_IP`; fallback — адрес кеши). Сглаживание, гамма, `black_off`, `color_invert`, маппинг зон и `reverse` считаются на плате-лент. Выход `auto` — самый большой включённый монитор; конкретное имя можно задать в webui на странице «Ambilight». `--ambi fake` оставляет тестовую радугу, `--ambi off` полностью выключает захват.

Частота отправки кадров ограничена `MAX_RENDER_FPS=30` (и для реального захвата, и для `fake`): плата-лент всё равно перерисовывает ленту раз в `LIGHT_FRAME_MS=33` мс, поэтому `fps` 1..60 в конфиге сверху режется до 30. После паузы > 500 мс `seq` может начинаться заново — плата принимает новый `seq`; если кадров нет дольше 1.5 с, лента плавно гаснет (`stale`).

Чем снимать экран, выбирает `--capture auto|screencap|grim` (или `INAKENTI_CAPTURE`):

- `screencap` — постоянный клиент `wlr-screencopy` (`agent/native/screencap.c`). Один процесс на весь захват, уменьшение кадра в C, в pipe едет только RGB. Быстрее и экономнее `grim`; включается автоматически, если helper собран.
- `grim` — запасной вариант, процесс на каждый кадр. Нужен пакет `grim` и работающий `niri`.

Собрать helper (нужны `cc`, `wayland-scanner`, `wayland-client`; XML протоколов лежит в `agent/native/protocols`):

```
./agent/native/build.sh        # получится agent/bin/screencap
```

Без собранного helper'а агент молча откатится на `grim`.

## Что не проверено на железе

Настоящие `playerctl`, Spotify API, PipeWire, `swayidle` и niri в автотестах не участвовали. Поведение реального `playerctl --follow`, формата `{{mpris:length}}` и вывода `swayidle` на твоей машине ещё не проверено.
