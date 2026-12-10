#!/usr/bin/env sh
# Проверить и выложить webui на homelab.
#
#   ./deploy/homelab/sync-webui.sh            # только если файлы изменились
#   ./deploy/homelab/sync-webui.sh --force    # выложить даже при совпадении хешей
#
# На сервере нет passwordless sudo, зато пользователь в группе docker.
# Поэтому файлы кладутся в /var/www/inakenti через одноразовый alpine-контейнер.
# Это осознанно: docker-группа уже даёт root-доступ, а пароль sudo не нужен.
set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
cd "$root"

host=${INAKENTI_HOST:-homelab}
webroot=${INAKENTI_WEBROOT:-/var/www/inakenti}
image=${INAKENTI_DOCKER_IMAGE:-alpine:latest}
ssh_opts=${INAKENTI_SSH_OPTS:--o BatchMode=yes}
files="index.html app.js style.css"

force=0
if [ "${1:-}" = "--force" ]; then
  force=1
fi

fail() {
  printf 'webui deploy: %s\n' "$*" >&2
  exit 1
}

"$root/deploy/homelab/check-webui.sh"

want=$(for f in $files; do sha256sum "webui/$f" | cut -d' ' -f1; done)

remote_sums() {
  # shellcheck disable=SC2086
  ssh $ssh_opts "$host" "sha256sum $webroot/index.html $webroot/app.js $webroot/style.css 2>/dev/null | cut -d' ' -f1" || true
}

if [ "$force" -eq 0 ] && [ "$(remote_sums)" = "$want" ]; then
  printf 'webui: сервер уже с текущей версией\n'
  exit 0
fi

# Проверяем сервер до копирования, чтобы не плодить временные каталоги.
# shellcheck disable=SC2086
ssh $ssh_opts "$host" "test -d '$webroot' && command -v docker >/dev/null" ||
  fail "на $host нет $webroot или docker"

# shellcheck disable=SC2086
stage=$(ssh $ssh_opts "$host" 'mktemp -d /tmp/inakenti-webui.XXXXXX') ||
  fail "не удалось создать временный каталог на $host"
[ -n "$stage" ] || fail "пустой путь временного каталога"

cleanup() {
  # shellcheck disable=SC2086
  ssh $ssh_opts "$host" "rm -rf '$stage'" >/dev/null 2>&1 || true
}
trap cleanup EXIT INT TERM

# shellcheck disable=SC2086
scp $ssh_opts webui/index.html webui/app.js webui/style.css "$host:$stage/" >/dev/null ||
  fail "scp не удался"

# shellcheck disable=SC2086
ssh $ssh_opts "$host" "docker run --rm -v '$stage':/src:ro -v '$webroot':/dst '$image' sh -c 'cp -f /src/index.html /src/app.js /src/style.css /dst/ && chmod 644 /dst/index.html /dst/app.js /dst/style.css'" ||
  fail "docker cp не удался"

if [ "$(remote_sums)" != "$want" ]; then
  fail "после выкладки хеши на сервере не совпали"
fi

printf 'webui: выложено на %s:%s\n' "$host" "$webroot"
