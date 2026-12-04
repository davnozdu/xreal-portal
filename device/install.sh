#!/bin/sh
# install.sh - раскладка портала на очках. Запускается НА очках (root),
# обычно через tools/deploy.sh с Mac. Единственная authority для файлов:
# всё, что здесь не прописано, на устройстве не появится.
set -e

OPT=/usrdata/opt
SRC=$(cd "$(dirname "$0")" && pwd)

BIN_URL_BASE="${BIN_URL_BASE:-}"
LAUNCHER_PORT=8080

say() { echo "[portal] $*"; }

mkdir -p "$OPT/bin" "$OPT/share/portal" "$OPT/var/log" "$OPT/packages/files"

# 1. бинарник: рядом с install.sh (build/xreal-portal) или уже на месте
if [ -f "$SRC/xreal-portal" ]; then
    cp "$SRC/xreal-portal" "$OPT/bin/xreal-portal.new"
    chmod 755 "$OPT/bin/xreal-portal.new"
    mv -f "$OPT/bin/xreal-portal.new" "$OPT/bin/xreal-portal"
    say "binary: $(wc -c <"$OPT/bin/xreal-portal") bytes"
elif [ ! -x "$OPT/bin/xreal-portal" ]; then
    say "НЕТ бинарника: положите build/xreal-portal рядом с install.sh"
    exit 1
fi

# 1b. файловый менеджер dufs (статический aarch64-musl, ~1.9 МБ)
if [ -f "$SRC/opt/bin/dufs" ]; then
    cp "$SRC/opt/bin/dufs" "$OPT/bin/dufs.new"
    chmod 755 "$OPT/bin/dufs.new"
    mv -f "$OPT/bin/dufs.new" "$OPT/bin/dufs"
    say "dufs: $(wc -c <"$OPT/bin/dufs") bytes"
elif [ ! -x "$OPT/bin/dufs" ]; then
    say "dufs не найден — файлы будут в простом списке портала"
fi

# 2. скрипт-обвязка и меню
cp "$SRC/opt/bin/files.sh" "$OPT/bin/files.sh"
chmod 755 "$OPT/bin/files.sh"
cp "$SRC/opt/packages/files/app.conf" "$OPT/packages/files/app.conf"

# 3. страница портала
cp "$SRC/opt/share/portal/index.html" "$OPT/share/portal/index.html"

# 4. действия: только если пользователь ещё не завёл свой файл
if [ ! -f "$OPT/var/actions.tsv" ]; then
    cp "$SRC/opt/var/actions.tsv" "$OPT/var/actions.tsv"
    say "actions.tsv: установлен дефолтный"
fi

# 5. конфиг портала: не перетираем существующий
if [ ! -f "$OPT/var/files.conf" ]; then
    cat >"$OPT/var/files.conf" <<EOF
# портал очков (см. files.sh). Все ключи необязательные.
PORT=$LAUNCHER_PORT
ROOT=/media_data
TELNET=1
TPORT=2223
FM=1
FMPORT=8082
EOF
    say "files.conf: создан (порт $LAUNCHER_PORT)"
fi

# 6. очки выключаются выдёргиванием кабеля: без sync файлы вернутся нулевыми
sync

sh "$OPT/lib/scan_apps.sh" >/dev/null 2>&1 || true
say "готово. В меню появится 'WEB server'; статус: sh $OPT/bin/files.sh --status"
sh "$OPT/bin/files.sh" --status || true
