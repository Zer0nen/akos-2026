#!/usr/bin/env bash
# bash demo.sh — потери UDP, bash demo.sh reconnect — возврат садовников.
set -eu
cd "$(dirname "$0")"
mode=${1:-loss}
if [[ $# -gt 1 || ( $mode != loss && $mode != reconnect ) ]]; then
    echo 'Запуск: bash demo.sh [loss|reconnect]' >&2
    exit 1
fi
bin=build/cmake-debug
ip=127.0.0.1
tmp=$(mktemp -d)
cleanup() {
    for pid in $(jobs -pr); do kill -TERM "$pid" 2>/dev/null || true; done
    wait || true
    rm -f "$tmp/server" "$tmp/link"
    rmdir "$tmp"
}
trap cleanup EXIT
port_of() {
    for ((i=0;i<200;i++)); do
        if grep -q "^$2 " "$1"; then awk -v n="$3" 'NR==1 {print $n}' "$1"; return; fi
        sleep .01
    done
    return 1
}
await_event() {
    for ((i=0;i<500;i++)); do
        if grep -Fq "$1" garden.log; then return; fi
        sleep .01
    done
    echo "В журнале нет события «$1»" >&2
    exit 1
}
disconnect() {
    local code=0
    kill -INT "$1"
    wait "$1" || code=$?
    [[ $code == 130 ]]
    await_event "Садовник $2: отключился"
}
"$bin/garden5_server" "$ip" 0 watch data/demo.txt >"$tmp/server" &
server=$!
port=$(port_of "$tmp/server" READY 3)
proxy=$port
if [[ $mode == loss ]]; then
    "$bin/garden5_link" "$port" >"$tmp/link" &
    proxy=$(port_of "$tmp/link" PORT 2)
fi
"$bin/garden5_view" "$ip" "$port" &
viewer=$!
await_event 'VIEW '
"$bin/garden5_worker" "$ip" "$proxy" 1 >/dev/null &
one=$!
"$bin/garden5_worker" "$ip" "$port" 2 >/dev/null &
two=$!
if [[ $mode == reconnect ]]; then
    # Оставляем второго одного, затем ставим на паузу весь сад.
    await_event 'Садовник 1: начал обработку (0,2)'
    disconnect "$one" 1
    sleep 1
    disconnect "$two" 2
    sleep 1
    "$bin/garden5_worker" "$ip" "$port" 1 >/dev/null &
    one=$!
    await_event 'Садовник 1: переподключился'
    sleep 1
    "$bin/garden5_worker" "$ip" "$port" 2 >/dev/null &
    two=$!
    await_event 'Садовник 2: переподключился'
fi
wait "$viewer"
wait "$server"
wait "$one"
wait "$two"
if [[ $mode == loss ]]; then
    printf '\nСбои на линии садовника 1\n'
    tail -n +2 "$tmp/link"
else
    printf '\nКак менялся счёт при переподключении\n'
    awk '/^INFO Садовник [12]: (отключился|переподключился)/ {event=substr($0,6)}
         /^VIEW / && event {printf "%2d из %d  %s\n", $4, $5, event; event=""}
         /^INFO Итог/ {print substr($0,6)}' garden.log
fi
tail -n +2 "$tmp/server"
