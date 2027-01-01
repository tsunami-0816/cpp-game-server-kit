// T-04: EventLoop 单线程 epoll_wait 循环 + 跨线程任务投递（v2 T-01）
#pragma once
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <functional>
#include <mutex>
#include <sys/epoll.h>

namespace net {

class Channel;

constexpr int kMaxEvents = 1024;
constexpr int kEpollTimeoutMs = 1000;

class EventLoop {
public:
    EventLoop();
    ~EventLoop();

    void loop();                       // 跑 epoll_wait 循环（在自己线程里）
    void stop();                       // 唤醒退出
    void updateChannel(Channel* ch);   // 增/改 epoll 事件
    void removeChannel(Channel* ch);   // 从 epoll 摘除
    void runInLoop(std::function<void()> cb); // v2：任意线程投递到本 loop 线程执行

    std::thread::id threadId() const { return tid_; }

private:
    void drainWakeup();
    void doPending();

    int epfd_ = -1;
    int wakeup_fd_ = -1;
    std::unique_ptr<Channel> wakeup_channel_;
    std::atomic<bool> running_{false};
    std::thread::id tid_;
    std::vector<struct epoll_event> active_events_{kMaxEvents};
    std::mutex pending_mutex_;
    std::vector<std::function<void()>> pending_;
};

}  // namespace net
