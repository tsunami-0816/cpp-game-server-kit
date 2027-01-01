#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""迭代 v2 T3：gateway 异步模型协议探针（raw TCP，4B 大端长度 + protobuf LoginReq/LoginRsp）。

覆盖：完整包、半包/分段发送、粘包连续请求（同连接串行响应）、业务错误码 1001/1002、
非法长度（0 / >4MB）连接关闭、空 body 解析失败关闭、并发短连接。
结果落 08_测试/v2/gateway_async_probe.json。
"""
import json
import os
import socket
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
QA = HERE.parent / "qa-automation"
sys.path.insert(0, str(QA))
os.environ.setdefault("PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION", "python")
from common.proto_util import pb2  # noqa: E402

HOST, PORT = "127.0.0.1", 8001
OUT = HERE / "gateway_async_probe.json"
checks = []


def rec(name, ok, detail=""):
    checks.append({"name": name, "ok": bool(ok), "detail": detail})
    print(f"[v2_probe] {'PASS' if ok else 'FAIL'} {name}" + (f" | {detail}" if detail else ""))


def pack(user, pw):
    req = pb2.LoginReq()
    req.username = user
    req.password = pw
    body = req.SerializeToString()
    return struct.pack(">I", len(body)) + body


def recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            break
        buf += chunk
    return buf


def recv_rsp(s, timeout=3.0):
    s.settimeout(timeout)
    hdr = recv_exact(s, 4)
    if len(hdr) < 4:
        return None, "header truncated"
    blen = struct.unpack(">I", hdr)[0]
    body = recv_exact(s, blen)
    if len(body) < blen:
        return None, "body truncated"
    rsp = pb2.LoginRsp()
    try:
        rsp.ParseFromString(body)
    except Exception as e:
        return None, f"parse error: {e}"
    return rsp, ""


def expect_closed(s, timeout=2.0):
    s.settimeout(timeout)
    t0 = time.time()
    try:
        while time.time() - t0 < timeout:
            data = s.recv(64)
            if not data:
                return True
            # 服务器不应回包；若回包则错误
            return False
    except socket.timeout:
        return False
    except (ConnectionResetError, BrokenPipeError, OSError):
        return True
    return False


def connect():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(3.0)
    s.connect((HOST, PORT))
    return s


def main():
    # 1) 完整包
    s = connect()
    s.sendall(pack("user1", "123456"))
    r, err = recv_rsp(s)
    rec("complete_packet_login_ok", r is not None and r.code == 0 and r.uid == 1 and len(r.token) == 64,
        err or f"code={r.code} uid={r.uid} token_len={len(r.token)} msg={r.msg}")
    s.close()

    # 2) 半包：先发 2B 头，再发剩余头，再发一半 body，最后补全
    pkt = pack("user2", "123456")
    s = connect()
    s.sendall(pkt[:2])
    time.sleep(0.08)
    s.sendall(pkt[2:4])
    time.sleep(0.08)
    mid = 4 + (len(pkt) - 4) // 2
    s.sendall(pkt[4:mid])
    time.sleep(0.08)
    # 此时不应收到响应（包未完整）
    s.settimeout(0.15)
    early = b""
    try:
        early = s.recv(64)
    except socket.timeout:
        pass
    rec("half_packet_not_processed_early", early == b"", f"early_bytes={len(early)}")
    s.sendall(pkt[mid:])
    r, err = recv_rsp(s)
    rec("half_packet_login_ok_after_tail", r is not None and r.code == 0 and r.uid == 2,
        err or f"code={r.code} uid={r.uid}")
    s.close()

    # 3) 粘包/连续请求：一次发送 2 个完整包，按顺序收到 2 个响应（processing 串行）
    s = connect()
    s.sendall(pack("user1", "123456") + pack("user2", "123456"))
    r1, e1 = recv_rsp(s)
    r2, e2 = recv_rsp(s)
    rec("pipelined_two_requests_two_responses",
        r1 is not None and r2 is not None and r1.code == 0 and r2.code == 0 and r1.uid == 1 and r2.uid == 2,
        f"e1={e1} e2={e2} uid1={getattr(r1,'uid',None)} uid2={getattr(r2,'uid',None)}")
    s.close()

    # 4) 业务错误码：不存在 1001 / 密码错 1002
    s = connect()
    s.sendall(pack("nobody_xyz", "123456"))
    r, err = recv_rsp(s)
    rec("business_error_user_not_found_1001", r is not None and r.code == 1001 and r.token == "" and r.uid == 0,
        err or f"code={getattr(r,'code',None)} msg={getattr(r,'msg','')}")
    s.close()
    s = connect()
    s.sendall(pack("user1", "wrongpass"))
    r, err = recv_rsp(s)
    rec("business_error_wrong_password_1002", r is not None and r.code == 1002 and r.token == "",
        err or f"code={getattr(r,'code',None)} msg={getattr(r,'msg','')}")
    s.close()

    # 5) 非法长度 0 / >4MB：服务端关闭连接且不回包
    for name, hdr in [("invalid_len_zero_closes", struct.pack(">I", 0)),
                      ("invalid_len_too_large_closes", struct.pack(">I", 4 * 1024 * 1024 + 1))]:
        s = connect()
        s.sendall(hdr + b"abc")
        closed = expect_closed(s)
        rec(name, closed, "server closed connection" if closed else "connection still open / replied")
        s.close()

    # 6) 非法 protobuf body（4 字节 0xFF 连续非法 varint）：连接关闭
    s = connect()
    s.sendall(struct.pack(">I", 4) + b"\xff\xff\xff\xff")
    closed = expect_closed(s)
    rec("malformed_protobuf_closes", closed,
        "server closed connection" if closed else "connection still open / replied")
    s.close()

    # 7) 50 并发短连接登录
    def one(i):
        u, p = ("user1", "123456") if i % 2 == 0 else ("user2", "123456")
        try:
            s = connect()
            s.sendall(pack(u, p))
            r, err = recv_rsp(s)
            s.close()
            return r is not None and r.code == 0 and r.uid == (1 if i % 2 == 0 else 2), err
        except Exception as e:  # noqa: BLE001
            return False, str(e)

    with ThreadPoolExecutor(max_workers=50) as ex:
        res = list(ex.map(one, range(50)))
    ok_n = sum(1 for x in res if x[0])
    rec("concurrent_50_short_conn_logins", ok_n == 50,
        f"ok={ok_n}/50 errs={[x[1] for x in res if not x[0]][:3]}")

    passed = sum(1 for c in checks if c["ok"])
    summary = {"target": "gateway async model T-01", "total": len(checks),
               "passed": passed, "failed": len(checks) - passed, "checks": checks}
    OUT.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"\n[v2_probe] SUMMARY total={len(checks)} passed={passed} failed={len(checks)-passed} -> {OUT}")
    return 0 if passed == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())
