// T-14: game_gateway 登录网关
// v1：单线程阻塞 read + 同步 MySQL/Redis；
// v2（迭代 T-01）：worker EventLoop 全异步事件驱动 + DbExecutor 后台执行 + MySQL/Redis 连接池
#include "net/EventLoop.h"
#include "net/TcpServer.h"
#include "net/Channel.h"
#include "net/Buffer.h"
#include "proto_codec/Codec.h"
#include "db/MysqlConn.h"
#include "db/RedisConn.h"
#include "game.pb.h"

#include <openssl/sha.h>
#include <arpa/inet.h>
#include <endian.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

std::string sha256Hex(const std::string& input) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), hash);
    char buf[65];
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        std::snprintf(buf + i * 2, 3, "%02x", hash[i]);
    }
    buf[64] = '\0';
    return std::string(buf);
}

std::string genToken() {
    unsigned char random_bytes[32];
    FILE* fp = fopen("/dev/urandom", "rb");
    if (!fp || fread(random_bytes, 1, sizeof(random_bytes), fp) != sizeof(random_bytes)) {
        if (fp) fclose(fp);
        for (auto& b : random_bytes) b = static_cast<unsigned char>(rand() & 0xff);
    } else {
        fclose(fp);
    }
    char buf[65];
    for (int i = 0; i < 32; ++i) {
        std::snprintf(buf + i * 2, 3, "%02x", random_bytes[i]);
    }
    buf[64] = '\0';
    return std::string(buf);
}

// 固定大小后台任务执行器：登录链路的同步 MySQL/Redis 在这里执行，不阻塞 EventLoop 线程
class DbExecutor {
public:
    explicit DbExecutor(std::size_t thread_num) {
        for (std::size_t i = 0; i < thread_num; ++i) {
            workers_.emplace_back([this]() { workerLoop(); });
        }
    }

    ~DbExecutor() {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
    }

    DbExecutor(const DbExecutor&) = delete;
    DbExecutor& operator=(const DbExecutor&) = delete;

    void post(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (stop_) return;
            tasks_.push(std::move(task));
        }
        cv_.notify_one();
    }

private:
    void workerLoop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(mutex_);
                cv_.wait(lk, [this]() { return stop_ || !tasks_.empty(); });
                if (stop_ && tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop();
            }
            try {
                if (task) task();
            } catch (const std::exception& e) {
                std::cerr << "[gateway] db task exception: " << e.what() << std::endl;
            } catch (...) {
                std::cerr << "[gateway] db task unknown exception" << std::endl;
            }
        }
    }

    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<std::function<void()>> tasks_;
    bool stop_ = false;
};

struct GatewayConn;

std::unique_ptr<db::MysqlPool> g_mysqlPool;
std::unique_ptr<db::RedisPool> g_redisPool;
std::unique_ptr<DbExecutor> g_dbExecutor;
std::mutex g_connMutex;
std::unordered_map<int, std::shared_ptr<GatewayConn>> g_conns;
std::atomic<uint64_t> g_completedLogin{0};
std::mutex g_statsLogMutex;

void logPoolStats(const char* tag) {
    if (!g_mysqlPool || !g_redisPool) return;
    std::lock_guard<std::mutex> lk(g_statsLogMutex);
    std::cout << "[gateway] pool stats " << tag
              << " mysql(created=" << g_mysqlPool->created_total()
              << ",reused=" << g_mysqlPool->reused_total()
              << ",idle=" << g_mysqlPool->idle_count()
              << ",in_use=" << g_mysqlPool->in_use() << ")"
              << " redis(created=" << g_redisPool->created_total()
              << ",reused=" << g_redisPool->reused_total()
              << ",idle=" << g_redisPool->idle_count()
              << ",in_use=" << g_redisPool->in_use() << ")" << std::endl;
}

// 在 DB 执行线程中执行登录业务（MySQL 查用户 -> 校验 SHA-256 -> Redis SETEX session）
std::string processLogin(const std::string& username, const std::string& password) {
    game::LoginRsp rsp;
    try {
        auto mysql_lease = g_mysqlPool->acquire();
        auto user = mysql_lease->findUserByUsername(username);
        if (!user) {
            rsp.set_code(1001);
            rsp.set_msg("user not found");
            rsp.set_uid(0);
        } else {
            std::string expected = sha256Hex(user->salt + password);
            if (expected != user->password_hash) {
                rsp.set_code(1002);
                rsp.set_msg("wrong password");
                rsp.set_uid(0);
            } else {
                std::string token = genToken();
                std::string key = "session:" + std::to_string(user->id);
                auto redis_lease = g_redisPool->acquire();
                redis_lease->setEx(key, token, 7200);
                rsp.set_code(0);
                rsp.set_token(token);
                rsp.set_uid(user->id);
                rsp.set_msg("ok");
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[gateway] processLogin exception: " << e.what() << std::endl;
        rsp.set_code(1001);
        rsp.set_msg("user not found");
        rsp.set_uid(0);
    } catch (...) {
        std::cerr << "[gateway] processLogin unknown exception" << std::endl;
        rsp.set_code(1001);
        rsp.set_msg("user not found");
        rsp.set_uid(0);
    }
    std::string body = rsp.SerializeAsString();
    return codec::encode(body);
}

struct GatewayConn : std::enable_shared_from_this<GatewayConn> {
    int fd;
    net::EventLoop* loop;
    net::Channel channel;
    net::Buffer in_buf;
    std::string out_buf;
    bool closed = false;
    bool processing = false;
    bool want_write = false;

    GatewayConn(int fd_, net::EventLoop* loop_)
        : fd(fd_), loop(loop_), channel(loop_, fd_, net::ClientCtx{fd_}) {}

    void start() {
        auto self = shared_from_this();
        std::weak_ptr<GatewayConn> weak = self;
        channel.setReadCallback([weak](const net::ChannelCtx&) {
            if (auto s = weak.lock()) s->onRead();
        });
        channel.setWriteCallback([weak](const net::ChannelCtx&) {
            if (auto s = weak.lock()) s->onWrite();
        });
        channel.setCloseCallback([weak](const net::ChannelCtx&) {
            if (auto s = weak.lock()) s->closeSelf();
        });
        channel.setEvents(EPOLLIN);
        loop->updateChannel(&channel);
    }

    void closeSelf() {
        if (closed) return;
        closed = true;
        loop->removeChannel(&channel);
        ::close(fd);
        std::lock_guard<std::mutex> lk(g_connMutex);
        g_conns.erase(fd);
    }

    void onRead() {
        if (closed) return;
        char tmp[4096];
        // level-triggered：每次事件最多读 64 次，避免大流量饿死其他连接；剩余数据会再次触发 EPOLLIN
        for (int i = 0; i < 64; ++i) {
            ssize_t n = ::read(fd, tmp, sizeof(tmp));
            if (n > 0) {
                in_buf.append(tmp, static_cast<std::size_t>(n));
            } else if (n == 0) {
                closeSelf();
                return;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                closeSelf();
                return;
            }
        }
        processBuffer();
    }

    void processBuffer() {
        if (closed || processing) return;
        while (!closed && !processing) {
            if (in_buf.readable() < 4) return;
            uint32_t net_len = 0;
            std::memcpy(&net_len, in_buf.peek(), sizeof(net_len));
            uint32_t body_len = be32toh(net_len);
            if (body_len == 0 || body_len > codec::kMaxBodyLen) {
                closeSelf();
                return;
            }
            if (in_buf.readable() < static_cast<std::size_t>(4) + body_len) return;

            auto pkt = in_buf.take(static_cast<std::size_t>(4) + body_len);
            game::LoginReq req;
            if (!req.ParseFromArray(pkt.data() + 4, static_cast<int>(body_len))) {
                closeSelf();
                return;
            }

            processing = true;
            std::string username = req.username();
            std::string password = req.password();
            std::weak_ptr<GatewayConn> weak = weak_from_this();
            net::EventLoop* ep = loop;
            g_dbExecutor->post([weak, ep, username = std::move(username),
                                password = std::move(password)]() mutable {
                std::string packet = processLogin(username, password);
                ep->runInLoop([weak, packet = std::move(packet)]() mutable {
                    auto self = weak.lock();
                    if (!self || self->closed) return;
                    self->processing = false;
                    self->enqueueWrite(std::move(packet));
                    uint64_t n = g_completedLogin.fetch_add(1) + 1;
                    if (n % 2000 == 0) logPoolStats("progress");
                    self->processBuffer();
                });
            });
        }
    }

    void enqueueWrite(std::string data) {
        if (closed) return;
        out_buf.append(data);
        flushWrite();
    }

    void flushWrite() {
        if (closed) return;
        while (!out_buf.empty()) {
            ssize_t n = ::send(fd, out_buf.data(), out_buf.size(), MSG_NOSIGNAL);
            if (n > 0) {
                out_buf.erase(0, static_cast<std::size_t>(n));
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!want_write) {
                    want_write = true;
                    channel.enableWriting();
                }
                return;
            } else {
                closeSelf();
                return;
            }
        }
        if (want_write && out_buf.empty()) {
            want_write = false;
            channel.disableWriting();
        }
    }

    void onWrite() {
        if (closed) return;
        flushWrite();
    }
};

}  // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);

    g_mysqlPool = std::make_unique<db::MysqlPool>(4, []() {
        return db::makeDefaultMysqlConn();
    });
    g_redisPool = std::make_unique<db::RedisPool>(4, []() {
        return db::makeDefaultRedisConn();
    });

    {
        auto mysql_lease = g_mysqlPool->acquire();
        if (!mysql_lease->ping()) {
            std::cerr << "[gateway] MySQL ping failed" << std::endl;
            return 1;
        }
    }
    {
        auto redis_lease = g_redisPool->acquire();
        (void)redis_lease;
    }
    std::cout << "[gateway] DB connected" << std::endl;
    logPoolStats("startup");

    g_dbExecutor = std::make_unique<DbExecutor>(2);

    net::TcpServer server(8001, 3);
    server.setConnCallback([](int client_fd, net::EventLoop* loop) {
        {
            std::lock_guard<std::mutex> lk(g_statsLogMutex);
            std::cout << "[gateway] new conn fd=" << client_fd << std::endl;
        }
        auto conn = std::make_shared<GatewayConn>(client_fd, loop);
        {
            std::lock_guard<std::mutex> lk(g_connMutex);
            g_conns[client_fd] = conn;
        }
        conn->start();
    });

    std::cout << "[gateway] listening on 0.0.0.0:8001" << std::endl;
    server.start();
    return 0;
}
