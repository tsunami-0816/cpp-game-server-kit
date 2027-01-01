// 迭代 v2（T-01）：通用有界连接池（RAII Lease + 复用统计）
#pragma once
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace db {

template <typename T>
class ConnectionPool {
public:
    using Factory = std::function<std::unique_ptr<T>()>;

    class Lease {
    public:
        Lease() = default;
        Lease(ConnectionPool* pool, std::unique_ptr<T> conn)
            : pool_(pool), conn_(std::move(conn)) {}
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : pool_(other.pool_), conn_(std::move(other.conn_)) {
            other.pool_ = nullptr;
        }
        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) {
                reset();
                pool_ = other.pool_;
                conn_ = std::move(other.conn_);
                other.pool_ = nullptr;
            }
            return *this;
        }
        ~Lease() { reset(); }

        void reset() {
            if (pool_ && conn_) {
                pool_->release(std::move(conn_));
            }
            pool_ = nullptr;
        }
        T* operator->() const { return conn_.get(); }
        T& operator*() const { return *conn_; }
        explicit operator bool() const { return static_cast<bool>(conn_); }

    private:
        ConnectionPool* pool_ = nullptr;
        std::unique_ptr<T> conn_;
    };

    ConnectionPool(std::size_t max_size, Factory factory)
        : max_size_(max_size), factory_(std::move(factory)) {
        if (max_size_ == 0) throw std::invalid_argument("ConnectionPool max_size must be > 0");
        if (!factory_) throw std::invalid_argument("ConnectionPool factory must not be empty");
    }

    ConnectionPool(const ConnectionPool&) = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;

    Lease acquire() {
        std::unique_lock<std::mutex> lk(mutex_);
        cv_.wait(lk, [this]() { return !idle_.empty() || created_ < max_size_; });
        if (!idle_.empty()) {
            auto conn = std::move(idle_.back());
            idle_.pop_back();
            ++reused_;
            return Lease(this, std::move(conn));
        }
        ++created_;
        lk.unlock();
        try {
            auto conn = factory_();
            if (!conn) throw std::runtime_error("ConnectionPool factory returned null");
            lk.lock();
            ++total_created_;
            lk.unlock();
            return Lease(this, std::move(conn));
        } catch (...) {
            lk.lock();
            --created_;
            cv_.notify_one();
            throw;
        }
    }

    std::size_t max_size() const { return max_size_; }

    std::size_t idle_count() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return idle_.size();
    }

    std::size_t created_total() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return total_created_;
    }

    std::size_t reused_total() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return reused_;
    }

    std::size_t in_use() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return created_ - idle_.size();
    }

private:
    friend class Lease;

    void release(std::unique_ptr<T> conn) {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            idle_.push_back(std::move(conn));
        }
        cv_.notify_one();
    }

    std::size_t max_size_;
    Factory factory_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::unique_ptr<T>> idle_;
    std::size_t created_ = 0;
    std::size_t total_created_ = 0;
    std::size_t reused_ = 0;
};

}  // namespace db
