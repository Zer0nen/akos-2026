#!/usr/bin/env bash
set -euo pipefail
self=$(realpath "$0")
bin=$(dirname "$self")/../build/cmake-debug
# Даже при прямом запуске не меняем сеть основной системы.
if [[ $# == 0 ]]; then exec unshare --net -- bash "$self" local; fi
[[ $1 == remote || $1 == local && $(readlink /proc/self/ns/net) != $(readlink /proc/1/ns/net) ]] || exit 1
ip=10.40.15.1
port=5000
children=()
trap 'for child in "${children[@]}"; do kill -TERM "$child" 2>/dev/null || true; done; wait || true' EXIT

await() {
    for ((i=0;i<400;i++)); do
        if grep -Fq -- "$2" "$1" 2>/dev/null; then return; fi
        sleep .01
    done
    echo "missing: $1 $2" >&2
    return 1
}

expect() {
    local code=0
    wait "$1" || code=$?
    [[ $code == "$2" ]] || { echo "PID $1 exited $code (expected $2)" >&2; return 1; }
}

if [[ ${1:-} == remote ]]; then
    cd "$2"
    readlink /proc/self/ns/net > remote.ns
    await connected ready
    ip -br -4 addr > remote.ip
    "$bin/garden5_view" "$ip" "$port" > viewer1.out &
    viewer=$!; children+=("$viewer")
    await viewer1.out 'нет связи'
    "$bin/garden5_worker" "$ip" "$port" 2 > worker2.out &
    worker=$!; children+=("$worker")
    await worker2.out 'начал обработку'
    await viewer1.out 'начал обработку'
    kill -INT "$viewer"; expect "$viewer" 130
    "$bin/garden5_view" "$ip" "$port" > viewer2.out &
    viewer=$!; children+=("$viewer")
    await viewer2.out 'обрабатывает'
    kill -TERM "$worker"; expect "$worker" 143
    await viewer2.out 'Садовник 2: отключился'
    "$bin/garden5_worker" "$ip" "$port" 2 > worker2-restarted.out &
    worker=$!; children+=("$worker")
    await worker2-restarted.out 'переподключился'
    await worker2-restarted.out 'начал обработку'
    await viewer2.out 'переподключился'
    echo ready > restarted
    expect "$viewer" 143
    expect "$worker" 143
    for f in viewer2.out worker2-restarted.out; do
        grep -Fq 'Сервер завершил сеанс: сеанс прерван (код 143)' "$f"
    done
    children=()
    exit 0
fi

root=$(mktemp -d /tmp/idz5-lan.XXXXXX)
cd "$root"
echo "Logs: $root"
printf '1 6\n1 2 100\nC 1\n0 0 0 5\n100\n......\n' > input.txt
readlink /proc/self/ns/net > local.ns
unshare --net -- bash "$self" remote "$root" &
remote=$!; children+=("$remote")
await remote.ns 'net:'
[[ $(cat local.ns) != "$(cat remote.ns)" ]]
ip link add idz5-a type veth peer name idz5-b
ip link set idz5-b netns "$remote"
ip link set lo up
ip address add "$ip/24" dev idz5-a
ip link set idz5-a up
nsenter -t "$remote" -n ip link set lo up
nsenter -t "$remote" -n ip address add 10.40.15.2/24 dev idz5-b
nsenter -t "$remote" -n ip link set idz5-b up
ip -br -4 addr > local.ip

"$bin/garden5_server" "$ip" "$port" watch input.txt > server.out &
server=$!; children+=("$server")
await server.out READY
"$bin/garden5_worker" "$ip" "$port" 1 > worker1.out &
worker=$!; children+=("$worker")
await worker1.out 'подключился'
echo ready > connected
await restarted ready
kill -TERM "$server"
expect "$server" 143
expect "$worker" 143
expect "$remote" 0
grep -Fq 'Сервер завершил сеанс: сеанс прерван (код 143)' worker1.out
children=()
printf 'Server and worker 1: %s; client side: %s\n' "$(cat local.ns)" "$(cat remote.ns)"
cat local.ip remote.ip
grep -F 'Садовник 2:' worker2-restarted.out
tail -n 1 viewer2.out worker2-restarted.out worker1.out
