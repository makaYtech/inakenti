#!/usr/bin/env sh
# Запуск webui на ПК. Плата должна быть доступна по сети.
set -e
cd "$(dirname "$0")"
exec python3 -m http.server 8080 --bind 127.0.0.1
