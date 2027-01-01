// 迭代 v2 探针（T-01）：T1 连接池有界/复用/RAII/异常回滚；T2 EventLoop runInLoop 跨线程线程归属与唤醒
#include "net/EventLoop.h"
#include "db/ConnectionPool.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

struct Dummy {
    static std::atomic<int> created;
    int id;
    explicit Dummy(int v) : id(v) { created.fetch_add(1); }
};
std::atomic<int> Dummy::created{0};

int g_fail = 0;

void check(bool cond, const char* what) {
    if (cond) {
        std::cout << "[v2_probe] PASS " << what << std::endl;
    } else {
        std::cout << "[v2_probe] FAIL " << what << std::endl;
        ++g_fail;
    }
}

void testConnectionPool() {
    std::atomic<int> seq{0};
    db::ConnectionPool<Dummy> pool(3, [&seq]() {
        return std::make_unique<Dummy>(seq.fetch_add(1) + 1);
    });

    check(pool.max_size() == 3, "T1 pool max_size=3");
    check(pool.created_total() == 0, "T1 lazily created before acquire");

    // 预热到上限：同时持有 3 个连接后全部归还，确保池容量达到 max_size=3
    {
        auto l1 = pool.acquire();
        auto l2 = pool.acquire();
        auto l3 = pool.acquire();
        check(pool.in_use() == 3, "T1 warm-up holds max_size connections");
    }
    check(pool.idle_count() == 3, "T1 idle=3 after warm-up release");
    const std::size_t created_after_warm = pool.created_total();
    check(created_after_warm == 3, "T1 warm-up created exactly 3 connections");

    std::atomic<int> active{0};
    std::atomic<int> max_active{0};
    std::atomic<int> done{0};
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&]() {
            for (int j = 0; j < 100; ++j) {
                auto lease = pool.acquire();
                if (!lease) {
                    failures.fetch_add(1);
                    continue;
                }
                int cur = active.fetch_add(1) + 1;
                int prev = max_active.load();
                while (cur > prev && !max_active.compare_exchange_weak(prev, cur)) {}
                volatile int x = lease->id;
                (void)x;
                active.fetch_sub(1);
                done.fetch_add(1);
            }
        });
    }
    for (auto& t : threads) t.join();

    check(failures.load() == 0 && done.load() == 800, "T1 8 threads x 100 acquire all succeeded");
    check(pool.created_total() == 3, "T1 created_total <= max_size(3) and no growth after warm-up");
    check(max_active.load() <= 3, "T1 concurrent in-use <= max_size(3)");
    check(pool.reused_total() > 0, "T1 reused_total > 0");
    check(pool.idle_count() == 3, "T1 all leases auto-returned (idle=3)");
    check(pool.in_use() == 0, "T1 in_use=0 after all leases destroyed");

    // 显式 reset 后再次借出复用
    {
        auto lease = pool.acquire();
        check(pool.in_use() == 1, "T1 explicit lease in_use=1");
        lease.reset();
        check(pool.in_use() == 0, "T1 reset returns connection");
    }

    // 工厂异常回滚 created_，不泄漏容量
    db::ConnectionPool<Dummy> bad_pool(1, []() -> std::unique_ptr<Dummy> {
        throw std::runtime_error("factory fail");
    });
    bool caught = false;
    try {
        auto lease = bad_pool.acquire();
        (void)lease;
    } catch (const std::runtime_error&) {
        caught = true;
    }
    check(caught, "T1 factory exception propagates");
    check(bad_pool.created_total() == 0 && bad_pool.in_use() == 0 && bad_pool.idle_count() == 0,
          "T1 failed creation rolls back capacity");
}

void testEventLoopRunInLoop() {
    net::EventLoop loop;
    std::thread loop_thread([&loop]() { loop.loop(); });

    std::promise<std::thread::id> prom;
    auto fut = prom.get_future();
    std::thread::id main_tid = std::this_thread::get_id();

    loop.runInLoop([&prom]() {
        prom.set_value(std::this_thread::get_id());
    });
    auto status = fut.wait_for(std::chrono::seconds(2));
    check(status == std::future_status::ready, "T2 runInLoop callback executed within 2s");
    if (status == std::future_status::ready) {
        std::thread::id cb_tid = fut.get();
        check(cb_tid == loop.threadId(), "T2 callback runs on loop thread");
        check(cb_tid != main_tid, "T2 callback not on caller/main thread");
    }

    // 连续投递 3 个任务，验证队列顺序执行与唤醒
    std::promise<int> prom2;
    auto fut2 = prom2.get_future();
    for (int i = 0; i < 3; ++i) {
        loop.runInLoop([i, &prom2]() {
            if (i == 2) prom2.set_value(3);
        });
    }
    check(fut2.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
              fut2.get() == 3,
          "T2 batched runInLoop tasks all executed");

    auto t_stop = std::chrono::steady_clock::now();
    loop.stop();
    loop_thread.join();
    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t_stop)
                       .count();
    check(stop_ms < 500, "T2 stop() wakes loop promptly (<500ms)");
}

}  // namespace

int main() {
    testConnectionPool();
    testEventLoopRunInLoop();
    std::cout << "[v2_probe] SUMMARY fail=" << g_fail << std::endl;
    return g_fail == 0 ? 0 : 1;
}
