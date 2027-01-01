#!/bin/bash
# v2 迭代：echo_server 冒烟（验证改写后的 TcpServer/EventLoop 未破坏 ASan 异步 echo 路径）
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="$HERE/../../05_代码/backend/build/bin/echo_server"
LOG="$HERE/echo_smoke.log"
"$BIN" 8000 > "$LOG" 2>&1 &
PID=$!
sleep 1
python3 - <<'PY'
import socket
s = socket.create_connection(("127.0.0.1", 8000), 2)
s.sendall(b"ping-v2")
print("ECHO_REPLY", s.recv(32))
s.close()
PY
RC=$?
kill "$PID" 2>/dev/null || true
wait "$PID" 2>/dev/null || true
cat "$LOG"
echo "ECHO_SMOKE_RC=$RC"
exit $RC
