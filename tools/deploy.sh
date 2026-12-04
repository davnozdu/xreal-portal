#!/bin/sh
# deploy.sh - залить портал на очки с Mac/Linux.
#   tools/deploy.sh -h 169.254.1.1 [-p 22] [-k key] [-b build/xreal-portal]
# Как и у лаунчера: tar -> /tmp/xl-portal -> install.sh на устройстве.
set -e

HOST=169.254.1.1
PORT=22
KEY=""
BIN=""
ROOT=$(cd "$(dirname "$0")/.." && pwd)

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--host) HOST=$2; shift 2 ;;
        -p|--port) PORT=$2; shift 2 ;;
        -k|--key)  KEY=$2; shift 2 ;;
        -b|--bin)  BIN=$2; shift 2 ;;
        *) echo "usage: $0 -h HOST [-p PORT] [-k KEY] [-b BINARY]"; exit 2 ;;
    esac
done

[ -n "$BIN" ] || BIN=$ROOT/build/xreal-portal
if [ ! -f "$BIN" ]; then
    echo "нет $BIN — сначала make arm64 (или скачайте артефакт CI)"
    exit 1
fi

SSHOPT="-o StrictHostKeyChecking=no -o HostKeyAlgorithms=+ssh-rsa -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
[ -n "$KEY" ] && SSHOPT="$SSHOPT -i $KEY -o PubkeyAuthentication=yes"

# очки пускают по паролю (sshpass) или по ключу
SSHPASS_CMD=""
if [ -z "$KEY" ] && [ -f "$HOME/.xreal_pass" ] && command -v sshpass >/dev/null; then
    SSHPASS_CMD="sshpass -p $(cat "$HOME/.xreal_pass")"
    SSHOPT="$SSHOPT -o PubkeyAuthentication=no -o PreferredAuthentications=password"
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
cp -R "$ROOT/device/." "$TMP/"
cp "$BIN" "$TMP/xreal-portal"

tar -C "$TMP" -czf "$TMP/pkg.tar.gz" .
echo "-> $HOST:$PORT"
# scp для dropbear: -O нужен старым OpenSSH, новые его не знают
$SSHPASS_CMD scp $SSHOPT -O -P "$PORT" "$TMP/pkg.tar.gz" root@"$HOST":/tmp/xl-portal.tar.gz 2>/dev/null ||
    $SSHPASS_CMD scp $SSHOPT -P "$PORT" "$TMP/pkg.tar.gz" root@"$HOST":/tmp/xl-portal.tar.gz

$SSHPASS_CMD ssh $SSHOPT -p "$PORT" root@"$HOST" \
    'rm -rf /tmp/xl-portal && mkdir -p /tmp/xl-portal && tar -C /tmp/xl-portal -xzf /tmp/xl-portal.tar.gz && sh /tmp/xl-portal/install.sh'