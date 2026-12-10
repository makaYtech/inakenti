# inakenti на homelab

Сайт: `https://inakenti.home.arpa` (основной) и `http://inakenti.home.arpa` (запасной без TLS).

Устройство простое:

- nginx отдаёт статику из `/var/www/inakenti` (файлы `webui/`);
- `wss://inakenti.home.arpa/ws` и `ws://inakenti.home.arpa/ws` проксируются на плату `http://192.168.0.168:80/ws`;
- DNS-rewrite `inakenti.home.arpa → 192.168.0.201` добавлен в AdGuard Home;
- wildcard-сертификат `*.home.arpa` уже есть в homelab, отдельный сертификат не нужен;
- на ESP32 по-прежнему нет HTTP-сервера, только WebSocket.

Если AdGuard пересоздадут, rewrite нужно добавить снова в его веб-интерфейсе.

## Установка

С ПК, из корня репозитория:

```sh
ssh -t homelab 'sudo install -d -m 755 /var/www/inakenti'
scp webui/index.html webui/app.js webui/style.css homelab:/tmp/
ssh -t homelab 'sudo install -m 644 /tmp/index.html /tmp/app.js /tmp/style.css /var/www/inakenti/'
scp deploy/homelab/nginx-inakenti.conf homelab:/tmp/
ssh -t homelab 'sudo install -m 644 /tmp/nginx-inakenti.conf /etc/nginx/sites-available/inakenti &&
                sudo ln -sfn /etc/nginx/sites-available/inakenti /etc/nginx/sites-enabled/inakenti &&
                sudo nginx -t &&
                sudo systemctl reload nginx'
```

Если плата получила другой IP, поправь `proxy_pass` в
`/etc/nginx/sites-available/inakenti` и перезагрузи nginx. Лучше закрепить
`192.168.0.168` DHCP-резервацией на роутере.

## Проверка

С ПК:

```sh
curl -k https://inakenti.home.arpa/ | head
curl http://inakenti.home.arpa/ | head
```

В браузере: `https://inakenti.home.arpa` (страница сама подставит
`wss://inakenti.home.arpa/ws`) или `http://inakenti.home.arpa` (тогда
`ws://inakenti.home.arpa/ws`).

Если браузер/телефон не доверяет локальному CA, установи его:
<http://192.168.0.201/ca.crt> (подробнее — `HOMELAB.md`, раздел про
сертификат на Android). Если ставить CA не хочется, для телефона есть
HTTP-вариант — он работает только внутри LAN/VPN.

Если плата офлайн, страница откроется, но WebSocket будет ругаться на связь —
это нормально. Прокси проверяется только с включённой платой.

## Почему два варианта

Страница по HTTPS не имеет права открывать `ws://` — браузер заблокирует
mixed content. Поэтому HTTPS-вариант использует `wss://` на тот же домен, а
nginx проксирует его на плату по обычному `ws://` внутри LAN. HTTP-вариант
обходится без TLS и без установки CA, но годится только для доверенной
домашней сети/VPN.

## Автоматическая выкладка webui

Вручную:

```sh
./deploy/homelab/check-webui.sh       # только проверить
./deploy/homelab/sync-webui.sh        # проверить и выложить, если изменилось
./deploy/homelab/sync-webui.sh --force
```

Наблюдатель (проверяет и выкладывает после сохранения `index.html`,
`app.js`, `style.css`):

```sh
./deploy/homelab/watch-webui.py
```

Он уже добавлен в `~/.config/niri/config.kdl` через `spawn-at-startup` и
запускается при входе. Повторный экземпляр сам выходит по блокировке.
Лог: `~/.local/state/inakenti-webui-deploy.log`.

Проверка перед выкладкой:

- `node --check webui/app.js`;
- все три файла существуют и не пустые;
- `index.html` подключает `app.js` и `style.css`;
- файлы читаются как UTF-8, без маркеров конфликта.

Выкладка идёт по SSH на `homelab`:

1. локальные и серверные sha256 сравниваются; если совпали — выхода нет;
2. файлы копируются во временный каталог на сервере;
3. одноразовый `alpine`-контейнер с `-v /var/www/inakenti:/dst` кладёт их
   на место и выставляет `644`;
4. хеши на сервере проверяются ещё раз.

Почему Docker, а не `sudo`: на сервере `sudo` требует пароль, а пользователь
`maka` состоит в группе `docker`. Это тот же уровень доступа (docker = root),
но работает без интерактивного ввода. Если это не нравится, можно добавить
`maka` в sudoers только на `install` в `/var/www/inakenti` и переписать
`sync-webui.sh` на `ssh -t ... sudo install`.
