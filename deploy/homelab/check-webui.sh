#!/usr/bin/env sh
# Проверка webui перед выкладкой. Ничего не меняет.
set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
cd "$root"

fail() {
  printf 'webui: %s\n' "$*" >&2
  exit 1
}

for f in webui/index.html webui/app.js webui/style.css; do
  [ -s "$f" ] || fail "нет или пустой файл $f"
done

# JS: синтаксис. Node есть на ПК; на сервере проверка не нужна.
command -v node >/dev/null 2>&1 || fail "нет node для проверки app.js"
node --check webui/app.js || fail "синтаксис webui/app.js"

# HTML должен подключать оба файла, иначе сайт откроется без стилей/логики.
grep -q 'app\.js' webui/index.html || fail "index.html не подключает app.js"
grep -q 'style\.css' webui/index.html || fail "index.html не подключает style.css"

# UTF-8 и отсутствие маркеров конфликта.
python3 - <<'PY' || exit 1
from pathlib import Path
import sys
for name in ("webui/index.html", "webui/app.js", "webui/style.css"):
    try:
        text = Path(name).read_text(encoding="utf-8")
    except UnicodeDecodeError as e:
        print(f"webui: {name}: не UTF-8: {e}", file=sys.stderr)
        sys.exit(1)
    for marker in ("<<<<<<<", ">>>>>>>"):
        if marker in text:
            print(f"webui: {name}: маркер конфликта {marker}", file=sys.stderr)
            sys.exit(1)
PY

printf 'webui: проверки пройдены\n'
