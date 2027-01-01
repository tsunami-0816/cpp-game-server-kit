#!/bin/bash
# 迭代 v2 T7：ASan 版 game_gateway 跑 T3 异步协议探针（完整/半包/粘包/错误码/非法长度/50 并发）
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ASAN_BIN="$ROOT/05_代码/backend/build-asan/bin/game_gateway"
REL_BIN="$ROOT/05_代码/backend/build/bin/game_gateway"
LOG="$HERE/asan_gateway_v2.log"
PROBE_LOG="$HERE/asan_gateway_v2_probe.log"
export ASAN_OPTIONS="detect_leaks=1:symbolize=1:abort_on_error=0"
export PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION=python

pkill -9 game_gateway 2>/dev/null || true
fuser -k 8001/tcp 2>/dev/null || true
sleep 1
setsid bash -c "exec '$ASAN_BIN' 8001" > "$LOG" 2>&1 < /dev/null &
sleep 2.5
if [ -f "$HERE/gateway_async_probe.json" ]; then
  cp "$HERE/gateway_async_probe.json" "$HERE/gateway_async_probe.release.json"
fi
python3 "$HERE/gateway_async_probe.py" > "$PROBE_LOG" 2>&1
PROBE_RC=$?
if [ -f "$HERE/gateway_async_probe.release.json" ]; then
  mv "$HERE/gateway_async_probe.release.json" "$HERE/gateway_async_probe.json"
fi
pkill -TERM game_gateway 2>/dev/null || true
sleep 1
pkill -9 game_gateway 2>/dev/null || true

echo "=== ASan gateway probe rc=$PROBE_RC ==="
tail -6 "$PROBE_LOG"
echo "=== ASan scan ==="
if grep -E "AddressSanitizer|LeakSanitizer|ERROR:|SEGV|heap-buffer|stack-buffer|use-after" "$LOG" "$PROBE_LOG" 2>/dev/null; then
  echo "ASAN_FOUND_ISSUES=1"
  ASAN_RC=1
else
  echo "ASAN_FOUND_ISSUES=0"
  ASAN_RC=0
fi

# 恢复 Release gateway
setsid bash -c "exec '$REL_BIN' 8001" > "$ROOT/08_测试/qa-automation/reports/gw.log" 2>&1 < /dev/null &
sleep 2
[ "$PROBE_RC" -eq 0 ] && [ "$ASAN_RC" -eq 0 ]
