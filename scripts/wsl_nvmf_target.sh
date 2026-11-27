#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

action=${1:-}
if [[ $action != start && $action != stop ]]; then
    printf 'Usage: %s start|stop\n' "$0" >&2
    exit 2
fi

cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
umask 077
state_dir=$PWD/.vscode/nvmf-tgt
mkdir -p "$state_dir"
exec 9>"$state_dir/task.lock"
flock -x 9

rpc_socket=$state_dir/spdk.sock
target_log=$state_dir/nvmf_tgt.log
address=127.0.0.1
port=4420
nqn=nqn.2016-06.io.spdk:cnode1
rpc=(./scripts/rpc.py -t 2 -s "$rpc_socket")

if [[ $action == stop ]]; then
    if [[ -n $(ss -H -xln src "$rpc_socket") ]]; then
        "${rpc[@]}" spdk_kill_instance SIGTERM
        for _ in {1..100}; do
            if [[ -z $(ss -H -xln src "$rpc_socket") ]]; then
                printf 'Stopped the VS Code nvmf_tgt\n'
                exit 0
            fi
            sleep 0.1
        done
        printf 'Timed out stopping nvmf_tgt; see %s\n' "$target_log" >&2
        exit 1
    fi
    printf 'No VS Code nvmf_tgt is running\n'
    exit 0
fi

if [[ -n $(ss -H -ltn "sport = :$port") ]]; then
    # Verify that the existing demo exports exactly the expected RAM disk.
    for socket in "$rpc_socket" /var/tmp/spdk.sock; do
        if ./scripts/rpc.py -t 2 -s "$socket" nvmf_get_subsystems "$nqn" 2>/dev/null |
            python3 -c 'import json, sys
subsystems = json.load(sys.stdin)
found = any(s["nqn"] == sys.argv[1]
            and s["allow_any_host"]
            and [ns["bdev_name"] for ns in s["namespaces"]] == ["Malloc0"]
            and any(a["trtype"].lower() == "tcp" and a["traddr"] == sys.argv[2]
                    and a["trsvcid"] == sys.argv[3] for a in s["listen_addresses"])
            for s in subsystems)
sys.exit(not found)' "$nqn" "$address" "$port" 2>/dev/null &&
            ./scripts/rpc.py -t 2 -s "$socket" bdev_get_bdevs -b Malloc0 2>/dev/null |
            python3 -c 'import json, sys
sys.exit(not any(b["product_name"] == "Malloc disk" for b in json.load(sys.stdin)))' 2>/dev/null; then
            printf 'Using the existing Malloc0 listener at %s:%s\n' "$address" "$port"
            exit 0
        fi
    done
    printf 'TCP port %s is occupied by another listener\n' "$port" >&2
    exit 1
fi

export LD_LIBRARY_PATH="$PWD/build/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
nohup ./build/bin/nvmf_tgt -m 0x2 --no-huge -s 512 -u -r "$rpc_socket" \
    > "$target_log" 2>&1 < /dev/null 9>&- &
target_pid=$!
cleanup_failed_start() {
    kill "$target_pid" 2>/dev/null || true
    wait "$target_pid" 2>/dev/null || true
    tail -n 25 "$target_log" >&2
}
trap cleanup_failed_start EXIT
for _ in {1..100}; do
    kill -0 "$target_pid" 2>/dev/null || exit 1
    if [[ -S $rpc_socket ]] && "${rpc[@]}" framework_wait_init >/dev/null 2>&1; then
        break
    fi
    sleep 0.1
done
"${rpc[@]}" bdev_malloc_create -b Malloc0 16 512
"${rpc[@]}" nvmf_create_transport -t TCP
"${rpc[@]}" nvmf_create_subsystem "$nqn" -a -s SPDK00000000000001 -d SPDK_Controller1
"${rpc[@]}" nvmf_subsystem_add_ns "$nqn" Malloc0
"${rpc[@]}" nvmf_subsystem_add_listener "$nqn" -t tcp -a "$address" -s "$port"
trap - EXIT
printf 'Ready: %s at %s:%s (log: %s)\n' "$nqn" "$address" "$port" "$target_log"
