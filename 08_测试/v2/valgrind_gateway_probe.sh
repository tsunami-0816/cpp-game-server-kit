#!/bin/bash
# 迭代 v2 T7：Valgrind memcheck 覆盖新 gateway 路径（EventLoop runInLoop + DbExecutor + ConnectionPool）
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
REL_BIN="$ROOT/05_代码/backend/build/bin/game_gateway"
QA="$ROOT/08_测试/qa-automation"
LOG="$HERE/vg_gateway_v2.log"
PROBE_LOG="$HERE/vg_gateway_v2_probe.log"
export PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION=python

pkill -9 game_gateway 2>/dev/null || true
fuser -k 8001/tcp 2>/dev/null || true
sleep 1
valgrind --tool=memcheck --leak-check=full --show-leak-kinds=definite \
  --errors-for-leak-kinds=definite --track-origins=no --fair-sched=yes \
  --log-file="$LOG" "$REL_BIN" 8001 &
VG_GW=$!
sleep 6
python3 "$QA/memcheck_probe.py" --target gateway > "$PROBE_LOG" 2>&1
PROBE_RC=$?
kill "$VG_GW" 2>/dev/null || true
wait "$VG_GW" 2>/dev/null || true
sleep 1
pkill -9 game_gateway 2>/dev/null || true

echo "=== Valgrind gateway probe rc=$PROBE_RC ==="
cat "$PROBE_LOG"
echo "=== Valgrind gateway summary ==="
grep -E "definitely lost|indirectly lost|ERROR SUMMARY|Invalid|uninitialised" "$LOG" || echo "(no summary line, process killed by signal)"
VGE=$(grep -c "definitely lost: [1-9]" "$LOG" || true)
echo "DEFINITELY_LOST_NONZERO_LINES=$VGE"

# 恢复 Release gateway
setsid bash -c "exec '$REL_BIN' 8001" > "$QA/reports/gw.log" 2>&1 < /dev/null &
sleep 2
exit $PROBE_RC
