#!/bin/bash
# Проверка разбора протокола на компьютере (без платы). Нужен g++ и исходники ArduinoJson 7:
#   git clone --depth 1 --branch v7.4.2 https://github.com/bblanchon/ArduinoJson /tmp/ArduinoJson
#   ARDUINOJSON=/tmp/ArduinoJson/src ./run.sh
# Если рядом лежит ../../agent, дополнительно проверяются настоящие сообщения агента.
set -e
cd "$(dirname "$0")"
AJ="${ARDUINOJSON:-/tmp/ArduinoJson/src}"
[ -d "$AJ" ] || { echo "нет ArduinoJson в $AJ, см. комментарий в начале"; exit 1; }
g++ -std=c++17 -Wall -Wextra -I"$AJ" -I../include test_proto.cpp -o /tmp/test_proto
SAMPLES=""
if [ -d ../../agent/inakenti_agent ]; then
  python3 make_samples.py > /tmp/agent_samples.jsonl && SAMPLES=/tmp/agent_samples.jsonl
fi
/tmp/test_proto $SAMPLES
