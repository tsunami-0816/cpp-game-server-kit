#include "net/EventLoop.h"
#include "net/Channel.h"
#include "net/FdGuard.h"
#include <iostream>
#include <unistd.h>
#include <cstring>
#include <sys/eventfd.h>

namespace net {

EventLoop::EventLoop() {
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
        std::cerr << "epoll_create1 failed: " << std::strerror(errno) << std::endl;
    }
    wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ < 0) {
        std::cerr << "eventfd failed: " << std::strerror(errno) << std::endl;
    } else if (epfd_ >= 0) {
        wakeup_channel_ = std::make_unique<Channel>(this, wakeup_fd_, TimerCtx{-1});
        wakeup_channel_->setReadCallback([this](const ChannelCtx&) {
            drainWakeup();
            doPending();
        });
        wakeup_channel_->setEvents(EPOLLIN);
        updateChannel(wakeup_channel_.get());
    }
    tid_ = std::this_thread::get_id();
}

EventLoop::~EventLoop() {
    wakeup_channel_.reset();
    if (wakeup_fd_ >= 0) ::close(wakeup_fd_);
    if (epfd_ >= 0) ::close(epfd_);
}

void EventLoop::loop() {
    running_ = true;
    tid_ = std::this_thread::get_id();
    while (running_) {
        int n = ::epoll_wait(epfd_, active_events_.data(), kMaxEvents, kEpollTimeoutMs);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; ++i) {
            auto* ch = static_cast<Channel*>(active_events_[i].data.ptr);
            uint32_t ev = active_events_[i].events;
            if (ev & (EPOLLERR | EPOLLHUP)) {
                ch->handleClose();
            } else {
                if (ev & (EPOLLIN | EPOLLPRI)) ch->handleRead();
                if (ev & EPOLLOUT)             ch->handleWrite();
            }
        }
    }
}

void EventLoop::stop() {
    running_ = false;
    if (wakeup_fd_ >= 0) {
        uint64_t one = 1;
        ssize_t ignored = ::write(wakeup_fd_, &one, sizeof(one));
        (void)ignored;
    }
}

void EventLoop::runInLoop(std::function<void()> cb) {
    if (!cb) return;
    {
        std::lock_guard<std::mutex> lk(pending_mutex_);
        pending_.push_back(std::move(cb));
    }
    if (wakeup_fd_ >= 0) {
        uint64_t one = 1;
        ssize_t ignored = ::write(wakeup_fd_, &one, sizeof(one));
        (void)ignored;
    }
}

void EventLoop::drainWakeup() {
    uint64_t v = 0;
    while (::read(wakeup_fd_, &v, sizeof(v)) > 0) {
    }
}

void EventLoop::doPending() {
    for (;;) {
        std::vector<std::function<void()>> tasks;
        {
            std::lock_guard<std::mutex> lk(pending_mutex_);
            if (pending_.empty()) break;
            tasks.swap(pending_);
        }
        for (auto& t : tasks) {
            if (t) t();
        }
    }
}

void EventLoop::updateChannel(Channel* ch) {
    struct epoll_event ev{};
    ev.events = ch->events();
    ev.data.ptr = ch;
    // EPOLL_CTL_ADD 失败说明已经 add 过，改成 MOD
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, ch->fd(), &ev) < 0) {
        ::epoll_ctl(epfd_, EPOLL_CTL_MOD, ch->fd(), &ev);
    }
}

void EventLoop::removeChannel(Channel* ch) {
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, ch->fd(), nullptr);
}

}  // namespace net
