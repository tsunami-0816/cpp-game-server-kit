#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""迭代 v2 T4：网关登录接口压测（与 v1 perf_test.py 同口径：短连接、10/20/50 并发、每档 10s）。

结果落 08_测试/v2/perf_login_v2.json；并做阈值判定：
- 错误率 = 0
- 单请求（avg）< 50ms
- 并发 20 / 50 的 TPS >= v1 基线 533.4 / 536.0
"""
import argparse
import concurrent.futures
import json
import os
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
QA = HERE.parent / "qa-automation"
sys.path.insert(0, str(QA))
from common.gateway_client import GatewayClient  # noqa: E402

REPORT = HERE / "perf_login_v2.json"
ACCOUNTS = [("user1", "123456"), ("user2", "123456")]
V1_BASELINE = {20: 533.4, 50: 536.0}


def percentile(xs, p):
    if not xs:
        return 0.0
    xs = sorted(xs)
    k = (len(xs) - 1) * p
    f = int(k)
    c = min(f + 1, len(xs) - 1)
    return xs[f] + (xs[c] - xs[f]) * (k - f)


def load_level(concurrency: int, duration: float) -> dict:
    deadline = time.time() + duration
    rts, lock = [], threading.Lock()
    ok = biz_fail = exc = 0

    def worker(idx: int):
        nonlocal ok, biz_fail, exc
        gc = GatewayClient()
        i = idx
        while time.time() < deadline:
            user, pw = ACCOUNTS[i % len(ACCOUNTS)]
            i += 1
            t0 = time.time()
            try:
                r = gc.login(user, pw, timeout=3.0)
                rt = (time.time() - t0) * 1000
                with lock:
                    rts.append(rt)
                    if r.code == 0:
                        ok += 1
                    else:
                        biz_fail += 1
            except Exception:
                with lock:
                    exc += 1

    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
        futs = [pool.submit(worker, i) for i in range(concurrency)]
        for f in futs:
            f.result()

    total = ok + biz_fail + exc
    return {
        "concurrency": concurrency,
        "duration_s": duration,
        "total_requests": total,
        "success": ok,
        "business_fail": biz_fail,
        "exception": exc,
        "error_rate": round((biz_fail + exc) / total, 4) if total else 1.0,
        "tps": round(total / duration, 1) if duration else 0,
        "avg_rt_ms": round(sum(rts) / len(rts), 2) if rts else 0,
        "p95_rt_ms": round(percentile(rts, 0.95), 2),
        "max_rt_ms": round(max(rts), 2) if rts else 0,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dur", type=float, default=10.0)
    ap.add_argument("--levels", default="10,20,50")
    args = ap.parse_args()
    levels = [int(x) for x in args.levels.split(",")]

    results, verdicts = [], []
    print(f"=== v2 登录接口压测（每档 {args.dur}s，短连接，同 v1 口径）===")
    for n in levels:
        print(f"-- 并发 {n} ...")
        res = load_level(n, args.dur)
        results.append(res)
        print(f"   TPS={res['tps']} avg={res['avg_rt_ms']}ms P95={res['p95_rt_ms']}ms "
              f"max={res['max_rt_ms']}ms err={res['error_rate']} "
              f"(ok={res['success']} bizFail={res['business_fail']} exc={res['exception']})")
        v = {"concurrency": n, "error_rate_zero": res["error_rate"] == 0,
             "avg_lt_50ms": res["avg_rt_ms"] < 50}
        if n in V1_BASELINE:
            v["tps_ge_v1"] = res["tps"] >= V1_BASELINE[n]
            v["v1_tps"] = V1_BASELINE[n]
        v["pass"] = all(val for k, val in v.items() if isinstance(val, bool))
        verdicts.append(v)

    all_pass = all(v["pass"] for v in verdicts)
    data = {"target": "gateway login TCP 8001 (v2 async EventLoop + ConnectionPool)",
            "baseline_v1": V1_BASELINE, "results": results, "verdicts": verdicts,
            "all_pass": all_pass}
    REPORT.write_text(json.dumps(data, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"\n[v2_perf] verdicts={json.dumps(verdicts, ensure_ascii=False)}")
    print(f"[v2_perf] all_pass={all_pass} -> {REPORT}")
    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
