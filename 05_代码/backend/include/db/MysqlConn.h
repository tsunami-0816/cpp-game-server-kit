// T-11: MySQL 连接（v1 thread_local；v2 增加连接池别名与默认工厂，保持旧 API 兼容）
#pragma once
#include "db/ConnectionPool.h"
#include <mysql/mysql.h>
#include <memory>
#include <string>
#include <string_view>
#include <optional>

namespace db {

struct UserRow {
    uint64_t id;
    std::string username;
    std::string password_hash;
    std::string salt;
};

class MysqlConn {
public:
    MysqlConn(const char* host, const char* user, const char* pass, const char* db);
    ~MysqlConn();

    MysqlConn(const MysqlConn&) = delete;
    MysqlConn& operator=(const MysqlConn&) = delete;

    // 按用户名查用户，找不到返回 nullopt
    std::optional<UserRow> findUserByUsername(const std::string& username);

    bool ping();

private:
    MYSQL* conn_ = nullptr;
};

// v2：连接池类型别名（有界复用；Max 4，连接由 Conn 自行建/连）
using MysqlPool = ConnectionPool<MysqlConn>;

// v2：默认连接工厂（参数与 v1 threadlocal 相同：127.0.0.1 root "" cpp_game）
std::unique_ptr<MysqlConn> makeDefaultMysqlConn();

// 每线程一个连接（保留给旧调用方兼容）
MysqlConn& threadLocalMysql();

}  // namespace db
