#!/bin/sh
# Собрать быстрый backend захвата (agent/bin/screencap).
#
# Нужны: cc, wayland-scanner, заголовки wayland-client (pkg-config wayland-client).
# Протоколы лежат рядом в native/protocols, поэтому интернет не нужен.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out_dir="$here/../bin"
gen_dir="$here/gen"
mkdir -p "$out_dir" "$gen_dir"

for p in wlr-screencopy-unstable-v1 xdg-output-unstable-v1; do
    xml="$here/protocols/${p}.xml"
    wayland-scanner client-header "$xml" "$gen_dir/${p}-client-protocol.h"
    wayland-scanner private-code  "$xml" "$gen_dir/${p}-protocol.c"
done

cc -O2 -Wall -Wextra -Wno-unused-parameter \
   -I"$gen_dir" \
   -o "$out_dir/screencap" \
   "$here/screencap.c" \
   "$gen_dir/wlr-screencopy-unstable-v1-protocol.c" \
   "$gen_dir/xdg-output-unstable-v1-protocol.c" \
   $(pkg-config --cflags --libs wayland-client)

echo "собрано: $out_dir/screencap"
