# inakenti

Пульт «кеша»: ESP32-S3 с TFT, энкодером и двумя лентами WS2812B, плюс ПК-агент (Linux, niri) и веб-интерфейс.

ТЗ и план доработок: [`docs/tz.md`](docs/tz.md).

## Структура

```
docs/tz.md          ТЗ: текущее состояние и план доработок (вход в docs/tz/)
docs/protocol.md    протокол плата <-> агент <-> веб (главный документ)
docs/pinout.md      распиновка ESP32-S3 (черновик)
webui/              управление светом с ПК/телефона (статическая страница, WS-клиент)
deploy/homelab/     nginx-конфиг и установка сайта inakenti.home.arpa
emulator/           эмулятор платы на Python, работает без железа
firmware/           PlatformIO-проект: экран, энкодер, две ленты, WebSocket-сервер
legacy/             старый код (Искра + serial), см. ниже
agent/              ПК-агент на Python (этап 2), см. agent/README.md
ambi/               захват экрана (план; первая версия — Python в агенте)
```

## Старый код в legacy/

Из корня старого репозитория:

```
mkdir legacy
git mv app.py lcd.py sketch_may19a.ino start.sh config core controllers services legacy/
```

`.env` и `.gitignore` оставь в корне.

## Эмулятор

```
cd emulator
python -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt
python selftest.py          # 15 проверок протокола
cd ../agent && python tests/run_tests.py   # тесты агента против эмулятора
python emulator.py          # интерактивно; help покажет команды
```

Эмулятор слушает `ws://127.0.0.1:8765` и UDP `4210`. Команды с клавиатуры имитируют энкодер (`n`, `p`, `space`, `l`, `+`, `-`) и веб (`back rainbow 60`, `top desk`, `desk`, `status`). Для проверки сна: `python emulator.py --sleep-after 20`.

## Свет и webui

Две ленты: верхняя GPIO21 (43 диода) и задняя GPIO47 (49 диодов).

Постоянный сайт: <https://inakenti.home.arpa> (nginx на homelab + WS-прокси на плату, работает и с телефона через VPN). Без установки локального CA есть запасной <http://inakenti.home.arpa>.

Локально с ПК:

```
./webui/serve.sh
```

Открыть <http://127.0.0.1:8080>, ввести `ws://<ip-платы>/ws`. Подробнее: `webui/README.md`, установка сайта: `deploy/homelab/README.md`.

Прошивка сама считает ток по цветам каждого кадра и держит бюджет БП 25 Вт × 80% = 20 Вт (4 А при 5 В). Режим `desk` получает приоритет, вторая лента — остаток.

Двойное нажатие энкодера открывает меню: быстрые «Весь свет: вкл/выкл», «Верхняя: белый 100% / выкл», список источников музыки (Spotify, Telegram, Firefox/YouTube и т. д.) и «Закрыть». Вращение выбирает, короткое нажатие применяет, долгое — назад/закрывает. Выбор источника сохраняется в NVS. Сон по `sleep_after_s` гасит ленты и подсветку экрана, кроме `desk`; будит энкодер или возвращение ПК.

## Прошивка: первое включение (PlatformIO)

PlatformIO IDE как расширение в VSCodium, насколько я знаю, из Open VSX недоступно, поэтому используем консольный `pio` из терминала VSCodium. Расширения `ms-vscode.cpptools` тоже нет в Open VSX; для подсветки кода можно взять `clangd`.

```
pip install platformio      # или пакет platformio-core из твоего overlay
cd firmware
pio run                     # сборка (первый раз долго: качает toolchain)
pio run -t upload           # прошивка
pio device monitor          # серийный монитор, выход Ctrl+C
```

Плату втыкай в порт **UART** (не USB). Если `Permission denied` на `/dev/ttyUSB0` или `/dev/ttyACM0`, на Gentoo нужна группа: `gpasswd -a $USER uucp` и перелогиниться.

Ожидаемый вывод монитора: `chip: ESP32-S3`, `flash: 16 MB`, `psram: 8 MB`, список Wi-Fi сетей, на плате переливается цветом встроенный светодиод. Если flash или psram показывают не то, пришли вывод, поправим `platformio.ini`.
