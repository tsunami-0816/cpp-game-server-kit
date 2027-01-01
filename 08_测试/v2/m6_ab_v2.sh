#!/bin/bash
# 迭代 v2 T8：M6 A/B 复跑（不覆盖 v1 evidence，输出全部落 08_测试/v2/）
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="$ROOT/05_代码/backend/build/bin"
CONN=1000; DUR=10; ROUNDS=3

run_one() {
  local exe=$1; local tag=$2; local out=$3
  pkill -9 echo_baseline 2>/dev/null || true
  pkill -9 echo_server 2>/dev/null || true
  fuser -k 8000/tcp 2>/dev/null || true
  sleep 1
  setsid bash -c "ulimit -n 65535; exec '$BIN/$exe' 8000" > /tmp/ab_v2_srv.log 2>&1 < /dev/null &
  sleep 1
  : > "$out"
  for i in 1 2 3; do
    echo "----- $tag round $i -----" >> "$out"
    "$BIN/stress_client" -c "$CONN" -d "$DUR" -p 8000 >> "$out" 2>&1
  done
  pkill -9 "$exe" 2>/dev/null || true
}

run_one echo_baseline baseline "$HERE/m6_baseline_v2.log"
run_one echo_server optimized "$HERE/m6_optimized_v2.log"

echo "=== BASELINE ==="
grep -E "QPS|平均延迟|中途断开" "$HERE/m6_baseline_v2.log"
echo "=== OPTIMIZED ==="
grep -E "QPS|平均延迟|中途断开" "$HERE/m6_optimized_v2.log"
