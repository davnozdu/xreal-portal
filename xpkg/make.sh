#!/bin/sh
# make.sh VERSION XREAL-PORTAL-BIN OUT.tar.gz - пакет portal для xreal-installer.
set -eu
R=$(cd "$(dirname "$0")/.." && pwd); S=$(mktemp -d); P=$S/root
mkdir -p "$P/pkg" "$P/opt/bin" "$P/opt/share/portal" "$P/opt/packages/files" "$P/opt/var"
echo portal > "$P/pkg/ID"; echo "$1" > "$P/pkg/VERSION"
printf 'opt/var/actions.tsv\nopt/var/files.conf\n' > "$P/pkg/conffiles"
install -m 755 "$2" "$P/opt/bin/xreal-portal"
install -m 755 "$R/device/opt/bin/dufs" "$R/device/opt/bin/files.sh" "$P/opt/bin/"
install -m 644 "$R/web/index.html" "$P/opt/share/portal/index.html"
install -m 644 "$R/device/opt/packages/files/app.conf" "$P/opt/packages/files/app.conf"
install -m 644 "$R/device/opt/var/actions.tsv" "$P/opt/var/actions.tsv"
printf '# WEB-портал очков (см. /usrdata/opt/bin/files.sh). Все ключи необязательные.\nPORT=8080\nROOT=/media_data\nTELNET=1\nTPORT=2223\n' > "$P/opt/var/files.conf"
( cd "$P" && tar czf "$3" --owner=0 --group=0 pkg opt ); rm -rf "$S"
