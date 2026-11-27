#!/bin/sh
# Recreate a recorded match as a live LAN match on this machine, one wine client per slot.
#
#   tools/perf-replay/run-local.sh <game exe> <replay> <slot>...
#
# <replay> is relative to the Replays folder, like -watchReplay. Give one slot for every human
# slot of the replay (observers included): lockstep waits for all of them. Slot N listens on
# 127.0.0.<N+1>:<8088+N>. The result lines are appended to <dir>/perf-result.jsonl, where <dir>
# is $PERF_DIR (default: a new temp directory). Exits 0 only when every client exits 0.
set -u

if [ $# -lt 3 ]; then
	echo "usage: $0 <game exe> <replay> <slot>..." >&2
	exit 64
fi
exe=$1
replay=$2
shift 2

dir=${PERF_DIR:-$(mktemp -d)}
mkdir -p "$dir"
result=$dir/perf-result.jsonl
: > "$result"

peers=
for slot in "$@"; do
	peers="${peers:+$peers,}$slot=127.0.0.$((slot + 1)):$((8088 + slot))"
done

pids=
for slot in "$@"; do
	wine "$exe" -win -perfReplay "$replay" -perfSlot "$slot" -perfPeers "$peers" -perfResult "$result" \
		> "$dir/client-$slot.log" 2>&1 &
	pids="$pids $!"
done

status=0
for pid in $pids; do
	wait "$pid" || status=1
done

echo "results in $result:"
cat "$result"
exit $status
