#!/bin/sh
# files.sh - внутренний портал очков: файловый менеджер, терминал и отладочный telnet.
#
# Режимы:
#   --start        поднять портал (лаунчер вызывает при входе на страницу WEB server)
#   --status       строки для экрана очков
#   --stop         погасить, если портал поднят страницей (постоянный режим не трогаем)
#   --daemon       постоянный режим: портал в переднем плане под runit
#   --boot on|off  включить/выключить постоянный режим (сервис runit)
#
# Настройки в /usrdata/opt/var/files.conf (все необязательные):
#   PORT=8080  ROOT=/media_data  TELNET=1  TPORT=2223
#   FM=1 (файловый менеджер dufs)  FMPORT=8082 (только localhost)

OPT=/usrdata/opt
VAR=$OPT/var
LOG=$VAR/log/files.log
CNF=$VAR/files.conf
PIDF=$VAR/files.pid
TPID=$VAR/files-telnet.pid
SVC=/etc/services/webportal
TSVC=/etc/services/telnetd
BIN=$OPT/bin/xreal-portal
FM_BIN=$OPT/bin/dufs
FM_PIDF=$VAR/files-fm.pid
UI=$OPT/share/portal/index.html
ACT=$VAR/actions.tsv
BOOT_OLD=$OPT/init.d/S70-webportal

PORT=8080
ROOT=/media_data
TELNET=1
TELNET_BOOT=1     # telnet живёт всегда, отдельным сервисом runit
TPORT=2223
FM=1
FMPORT=8082
[ -f "$CNF" ] && . "$CNF"

mkdir -p "$VAR/log" 2>/dev/null

hexport() { printf '%04X' "$1"; }

# busybox: нет nc/curl, состояние слушающего сокета читаем из /proc/net/tcp
listening() {
    # telnetd слушает на :: (видно только в /proc/net/tcp6), портал - в tcp
    _p=":$(hexport "$1")"
    for f in /proc/net/tcp /proc/net/tcp6; do
        awk -v lp="$_p" '$2 ~ lp && $4 == "0A" { f = 1 } END { exit !f }' "$f" 2>/dev/null && return 0
    done
    return 1
}

usb_ip() {
    # busybox 1.25 печатает "inet addr:169.254.1.1", новые сборки - "inet 169.254.1.1"
    ifconfig -a 2>/dev/null |
        sed -n -e 's/.*inet addr:\([0-9.]*\).*/\1/p' -e 's/^ *inet \([0-9.]*\).*/\1/p' |
        grep -v '^127\.' | head -1
}

free_mb() {
    df -k "$1" 2>/dev/null | awk 'NR == 2 { print int($4 / 1024) }'
}

# pid-файл: "<pid> <page|boot>"
pid_of() { [ -f "$1" ] && cut -d' ' -f1 "$1" 2>/dev/null; }
owner_of() { [ -f "$1" ] && cut -d' ' -f2 "$1" 2>/dev/null; }

ensure_lo() {
    # после загрузки у lo нет адреса: bind("127.0.0.1") даёт EADDRNOTAVAIL
    /sbin/ifconfig lo 127.0.0.1 netmask 255.0.0.0 up 2>/dev/null ||
        ifconfig lo 127.0.0.1 up 2>/dev/null
}

ensure_devpts() {
    # проверять /dev/pts/0 нельзя: файла нет, пока нет открытых сессий, и тогда
    # каждый вызов накладывал новый devpts поверх старого (до 17 слоёв - новые
    # сессии получают /dev/pts/N из верхнего слоя, старые ломаются)
    if grep -qs ' /dev/pts ' /proc/mounts; then
        # лишние слои убираем, пока не останется один
        n=$(grep -c ' /dev/pts ' /proc/mounts)
        while [ "$n" -gt 1 ]; do
            umount /dev/pts 2>/dev/null || break
            n=$(grep -c ' /dev/pts ' /proc/mounts)
        done
        return 0
    fi
    mkdir -p /dev/pts 2>/dev/null
    mount -t devpts devpts /dev/pts 2>/dev/null
}

# отдельный сервис runit для telnet: живёт независимо от портала, переживает
# выход из меню и перезагрузку (портал гасится, telnet остаётся)
telnet_service() {
    sv_bin=/usr/usrdata/bin/runit/sv
    case "$1" in
        on)
            mkdir -p "$TSVC"
            cat >"$TSVC/run" <<EOF
#!/bin/sh -e
export PATH=\$PATH:/usr/usrdata/bin/runit
exec /usr/sbin/telnetd -b 0.0.0.0 -p $TPORT -F
EOF
            chmod 755 "$TSVC/run"
            sync
            [ -x "$sv_bin" ] && "$sv_bin" -w 5 start "$TSVC" >/dev/null 2>&1
            ;;
        off)
            [ -x "$sv_bin" ] && "$sv_bin" -w 5 down "$TSVC" >/dev/null 2>&1
            rm -rf "$TSVC"
            for p in $(pidof telnetd 2>/dev/null); do kill "$p" 2>/dev/null; done
            ;;
    esac
}

start_telnet() {
    [ "$TELNET" = "1" ] || return 0
    [ -x /usr/sbin/telnetd ] || return 0
    ensure_devpts
    if [ "$TELNET_BOOT" = "1" ]; then
        # постоянный telnet: один раз создаём сервис, дальше им рулит runit
        [ -d "$TSVC" ] || telnet_service on
        listening "$TPORT" && return 0
        [ -x /usr/usrdata/bin/runit/sv ] && /usr/usrdata/bin/runit/sv -w 5 start "$TSVC" >/dev/null 2>&1
        i=0
        while [ $i -lt 15 ]; do
            listening "$TPORT" && return 0
            sleep 0.2
            i=$((i + 1))
        done
    fi
    listening "$TPORT" && return 0
    # без -l: busybox telnetd сам вызывает /bin/login, то есть спрашивает пароль
    # root. Забыли пароль портала - заходим сюда и удаляем portal.pass
    # -b 0.0.0.0: IPv4-сокет, иначе busybox слушает только :: и порт не виден в tcp;
    # -F: без демонизации, иначе $! не тот pid и процесс нечем погасить
    setsid /usr/sbin/telnetd -b 0.0.0.0 -p "$TPORT" -F >>"$LOG" 2>&1 </dev/null &
    echo $! >"$TPID"
}

# файловый менеджер dufs: слушает только 127.0.0.1, наружу отдаётся порталом по /fm/
start_fm() {
    [ "$FM" = "1" ] || return 0
    [ -x "$FM_BIN" ] || return 0
    listening "$FMPORT" && return 0
    ensure_lo
    setsid "$FM_BIN" "$ROOT" -A -b 127.0.0.1 -p "$FMPORT" --path-prefix /fm \
        --hidden "*.pid,*.log,*.pass" >>"$LOG" 2>&1 </dev/null &
    echo $! >"$FM_PIDF"
    i=0
    while [ $i -lt 25 ]; do
        listening "$FMPORT" && break
        sleep 0.2
        i=$((i + 1))
    done
}

stop_fm() {
    [ -f "$FM_PIDF" ] && { kill "$(cat "$FM_PIDF" 2>/dev/null)" 2>/dev/null; rm -f "$FM_PIDF"; }
    for p in $(pidof dufs 2>/dev/null); do kill "$p" 2>/dev/null; done
}

start_portal() {   # $1 = page | boot
    who=${1:-page}
    if listening "$PORT"; then
        cur=$(owner_of "$PIDF")
        [ -n "$cur" ] || echo "$(pid_of "$PIDF") boot" >"$PIDF"
        echo "уже работает на :$PORT (${cur:-boot})"
        return 0
    fi
    rm -f "$PIDF"
    [ -x "$BIN" ] || { echo "нет $BIN — портал не установлен"; return 1; }

    # stdin/stdout/stderr обязательно в лог: run_capture читает наш stdout до EOF
    # и завис бы на детях, которые держат трубу открытой
    start_fm
    setsid "$BIN" --port "$PORT" --root "$ROOT" --ui "$UI" --actions "$ACT" \
        --fm-port "$FMPORT" >>"$LOG" 2>&1 </dev/null &
    echo "$! $who" >"$PIDF"

    start_telnet

    # сторож: страница закрылась или лаунчер упал - портал гасим
    if [ "$who" = "page" ]; then
        lpid=$(cat "$VAR/menu.open" 2>/dev/null)
        if [ -n "$lpid" ]; then
            ( while kill -0 "$lpid" 2>/dev/null; do sleep 5; done; sh "$0" --stop ) \
                >>"$LOG" 2>&1 </dev/null &
        fi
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

stop_portal() {   # $1 = page | all
    mode=${1:-page}
    if [ "$mode" != "all" ] && [ -d "$SVC" ]; then
        echo "работает как сервис — не трогаю"
        return 0
    fi
    who=$(owner_of "$PIDF")
    if [ "$mode" != "all" ] && [ "$who" = "boot" ]; then
        echo "работает как сервис — не трогаю"
        return 0
    fi
    if [ -f "$PIDF" ]; then
        p=$(pid_of "$PIDF")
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
    stop_fm
    # telnet с TELNET_BOOT=1 живёт своим сервисом - его не трогаем,
    # иначе при выходе из меню терялась бы отладка
    if [ "$TELNET_BOOT" != "1" ] && [ -f "$TPID" ]; then
        kill "$(cat "$TPID" 2>/dev/null)" 2>/dev/null
        rm -f "$TPID"
    fi
    echo "остановлен"
}

# постоянный режим: сервис runit (/etc/services/webportal). На этой прошивке
# /usrdata/opt/init.d НЕ исполняется при загрузке - boot идёт через runsvdir.
daemon_foreground() {
    ensure_lo
    ensure_devpts
    start_telnet
    [ -x "$BIN" ] || { echo "нет $BIN"; exit 1; }
    start_fm
    exec "$BIN" --port "$PORT" --root "$ROOT" --ui "$UI" --actions "$ACT" --fm-port "$FMPORT"
}

boot_mode() {
    sv_bin=/usr/usrdata/bin/runit/sv
    case "$1" in
        on)
            mkdir -p "$SVC"
            cat >"$SVC/run" <<EOF
#!/bin/sh -e
# постоянный режим портала очков (включается кнопкой в портале)
export PATH=\$PATH:/usr/usrdata/bin/runit
exec /bin/sh $OPT/bin/files.sh --daemon
EOF
            chmod 755 "$SVC/run"
            sync
            ensure_lo
            start_telnet
            [ -x "$sv_bin" ] && "$sv_bin" -w 5 start "$SVC" >/dev/null 2>&1
            echo "постоянный режим включён ($SVC)"
            i=0
            while [ $i -lt 25 ]; do
                listening "$PORT" && break
                sleep 0.2
                i=$((i + 1))
            done
            status
            ;;
        off)
            [ -x "$sv_bin" ] && "$sv_bin" -w 5 down "$SVC" >/dev/null 2>&1
            rm -rf "$SVC"
            rm -f "$BOOT_OLD"
            if [ "$TELNET_BOOT" = "1" ]; then
                start_telnet      # telnet остаётся жить своим сервисом
            else
                for p in $(pidof telnetd 2>/dev/null) $(cat "$TPID" 2>/dev/null); do kill "$p" 2>/dev/null; done
                rm -f "$TPID"
            fi
            for p in $(pidof xreal-portal 2>/dev/null); do kill "$p" 2>/dev/null; done
            sleep 1
            for p in $(pidof xreal-portal 2>/dev/null); do kill -9 "$p" 2>/dev/null; done
            stop_fm
            sync
            echo "постоянный режим выключен"
            ;;
        *) echo "usage: files.sh --boot on|off"; return 2 ;;
    esac
}

status() {
    ip=$(usb_ip)
    [ -n "$ip" ] || ip=169.254.1.1
    if listening "$PORT"; then
        if [ -d "$SVC" ]; then who=boot; else who=$(owner_of "$PIDF"); fi
        echo "PORTAL  http://$ip:$PORT ${who:+($who)}"
    else
        echo "PORTAL  не слушает :$PORT"
    fi
    if [ "$FM" = "1" ] && listening "$FMPORT"; then
        echo "FILES   $ROOT  $(free_mb "$ROOT") МБ свободно"
    else
        echo "FILES   $ROOT  $(free_mb "$ROOT") МБ свободно (менеджер выключен)"
    fi
    if [ "$TELNET" = "1" ] && listening "$TPORT"; then
        echo "SHELL   telnet $ip $TPORT (root)"
    else
        echo "SHELL   telnet выключен"
    fi
}

case "$1" in
    --start) start_portal page ;;
    --stop) stop_portal page ;;
    --status) status ;;
    --daemon) daemon_foreground ;;
    --boot) boot_mode "$2" ;;
    --telnet) telnet_service "$2" ;;
    *) echo "usage: files.sh --start|--stop|--status|--daemon|--boot on|off"; exit 2 ;;
esac