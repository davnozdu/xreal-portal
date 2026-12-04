#!/bin/sh
# files.sh - внутренний портал очков: файловый менеджер, терминал и отладочный telnet.
#
# Живёт ровно столько, сколько открыта страница "Files" в меню лаунчера:
#   лаунчер -> files.sh --start   (перед показом страницы)
#   лаунчер -> files.sh --status  (каждые 6 с, пока страница открыта)
#   лаунчер -> files.sh --stop    (после закрытия страницы)
# Плюс сторож: если лаунчер умер, портал всё равно будет погашен.
#
# Настройки в /usrdata/opt/var/files.conf (все необязательные):
#   PORT=8080          порт портала
#   ROOT=/media_data   корень файлового менеджера (exFAT-том, виден по USB)
#   TELNET=1           поднимать ли отладочный telnet
#   TPORT=2223         порт telnet

OPT=/usrdata/opt
VAR=$OPT/var
LOG=$VAR/log/files.log
CNF=$VAR/files.conf
PIDF=$VAR/files.pid
TPID=$VAR/files-telnet.pid
BIN=$OPT/bin/xreal-portal
UI=$OPT/share/portal/index.html
ACT=$VAR/actions.tsv

PORT=8080
ROOT=/media_data
TELNET=1
TPORT=2223
[ -f "$CNF" ] && . "$CNF"

mkdir -p "$VAR/log" 2>/dev/null

hexport() { printf '%04X' "$1"; }

# busybox: нет nc/curl, состояние слушающего сокета читаем из /proc/net/tcp
listening() {
    awk -v p=":$(hexport "$1")" '$2 ~ p && $4 == "0A" { f = 1 } END { exit !f }' /proc/net/tcp 2>/dev/null
}

usb_ip() {
    ifconfig -a 2>/dev/null | awk '
        /inet addr:/ {
            for (i = 1; i <= NF; i++) if ($i ~ /^inet addr:/) {
                split($i, a, ":"); ip = a[2];
                if (ip != "127.0.0.1" && ip != "0.0.0.0") { print ip; exit }
            }
        }' | head -1
}

free_mb() {
    df -k "$1" 2>/dev/null | awk 'NR == 2 { print int($4 / 1024) }'
}

alive() { [ -f "$1" ] && kill -0 "$(cat "$1" 2>/dev/null)" 2>/dev/null; }

start() {
    # loopback на очках после загрузки без адреса: bind("127.0.0.1") даёт EADDRNOTAVAIL
    /sbin/ifconfig lo 127.0.0.1 netmask 255.0.0.0 up 2>/dev/null ||
        ifconfig lo 127.0.0.1 up 2>/dev/null

    if alive "$PIDF"; then
        echo "уже работает на :$PORT"
        return 0
    fi
    rm -f "$PIDF"

    if [ ! -x "$BIN" ]; then
        echo "нет $BIN — портал не установлен"
        return 1
    fi
    # stdin/stdout/stderr обязательно в лог: run_capture читает наш stdout до EOF
    # и завис бы на детях, которые держат трубу открытой
    setsid "$BIN" --port "$PORT" --root "$ROOT" --ui "$UI" --actions "$ACT" \
        >>"$LOG" 2>&1 </dev/null &
    echo $! >"$PIDF"

    if [ "$TELNET" = "1" ] && [ -x /usr/sbin/telnetd ] && ! listening "$TPORT"; then
        setsid /usr/sbin/telnetd -l /bin/sh -p "$TPORT" >>"$LOG" 2>&1 </dev/null &
        echo $! >"$TPID"
    fi

    # сторож: лаунчер закрыл меню или упал - портал гасим
    lpid=$(cat "$VAR/menu.open" 2>/dev/null)
    if [ -n "$lpid" ]; then
        ( while kill -0 "$lpid" 2>/dev/null; do sleep 5; done; sh "$0" --stop ) \
            >>"$LOG" 2>&1 </dev/null &
    fi

    i=0
    while [ $i -lt 25 ]; do
        listening "$PORT" && break
        sleep 0.2
        i=$((i + 1))
    done
    if listening "$PORT"; then
        echo "портал :$PORT, telnet :$TPORT"
    else
        echo "не поднялся, смотри $LOG"
        tail -3 "$LOG" 2>/dev/null
        return 1
    fi
}

stop() {
    if [ -f "$PIDF" ]; then
        p=$(cat "$PIDF" 2>/dev/null)
        kill "$p" 2>/dev/null
        i=0
        while kill -0 "$p" 2>/dev/null && [ $i -lt 20 ]; do
            sleep 0.1
            i=$((i + 1))
        done
        kill -9 "$p" 2>/dev/null
        rm -f "$PIDF"
    fi
    # дети fork-на-соединение могли остаться на медленной загрузке
    for p in $(pidof xreal-portal 2>/dev/null); do kill -9 "$p" 2>/dev/null; done

    if [ -f "$TPID" ]; then
        kill "$(cat "$TPID" 2>/dev/null)" 2>/dev/null
        rm -f "$TPID"
    fi
    echo "остановлен"
}

status() {
    ip=$(usb_ip)
    [ -n "$ip" ] || ip=169.254.1.1
    if listening "$PORT"; then
        echo "PORTAL  http://$ip:$PORT"
    else
        echo "PORTAL  не слушает :$PORT"
    fi
    echo "FILES   $ROOT  $(free_mb "$ROOT") МБ свободно"
    if [ "$TELNET" = "1" ] && listening "$TPORT"; then
        echo "SHELL   telnet $ip $TPORT"
    else
        echo "SHELL   telnet выключен"
    fi
}

case "$1" in
    --start) start ;;
    --stop) stop ;;
    --status) status ;;
    *) echo "usage: files.sh --start|--stop|--status"; exit 2 ;;
esac
