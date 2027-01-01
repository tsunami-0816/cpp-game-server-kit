// T-12: Redis 连接（v1 thread_local，端口 6380；v2 增加连接池别名与默认工厂，保持旧 API 兼容）
#pragma once
#include "db/ConnectionPool.h"
#include <hiredis/hiredis.h>
#include <memory>
#include <string>
#include <string_view>
#include <optional>

namespace db {

class RedisConn {
public:
    RedisConn(const char* host, int port);
    ~RedisConn();

    RedisConn(const RedisConn&) = delete;
    RedisConn& operator=(const RedisConn&) = delete;

    bool setEx(const std::string& key, const std::string& val, int ttl_sec);
    std::optional<std::string> get(const std::string& key);
    bool del(const std::string& key);

private:
    redisContext* ctx_ = nullptr;
};

// v2：连接池类型别名（有界复用；Max 4）
using RedisPool = ConnectionPool<RedisConn>;

// v2：默认连接工厂（参数与 v1 thread_local 相同：127.0.0.1:6380）
std::unique_ptr<RedisConn> makeDefaultRedisConn();

// 每线程一个连接（保留给 battle_server 等旧调用方兼容）
RedisConn& threadLocalRedis();

}  // namespace db
