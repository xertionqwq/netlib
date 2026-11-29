#ifndef NETLIB_SIGNAL_STOP_H
#define NETLIB_SIGNAL_STOP_H

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <pthread.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/signalfd.h>
#include <system_error>
#include <unistd.h>
#include <utility>

#include "netlib/channel.h"
#include "netlib/eventloop.h"
#include "netlib/log.h"
#include "netlib/noncopyable.h"

// 示例专用信号处理与命令行解析辅助，不属于安装的公共头文件。
namespace netlib::example {

inline int parseIntOption(const std::string& option, const std::string& text, int minimum, int maximum) {
    int value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value < minimum || value > maximum)
        throw std::invalid_argument("invalid value for " + option + ": " + text);
    return value;
}

inline double parseSecondsOption(const std::string& option, const std::string& text, bool allowZero) {
    double seconds = 0.0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), seconds);
    // timerfd 使用有符号纳秒计时，拒绝无法表示的秒数。
    constexpr double maximum = std::numeric_limits<int64_t>::max() / 1'000'000'000;
    const bool validRange = allowZero ? seconds >= 0.0 : seconds > 0.0;
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        !std::isfinite(seconds) || !validRange || seconds > maximum)
        throw std::invalid_argument("invalid value for " + option + ": " + text);
    return seconds;
}

class StopSignalMask : private Noncopyable {
    /*
    ** 停止信号屏蔽字守卫：在创建任何工作线程前阻塞 SIGINT/SIGTERM，使子线程继承屏蔽字
    ** 析构时自动恢复调用前的原信号屏蔽字
    */
public:
    StopSignalMask() {
        ::sigemptyset(&mask_);
        ::sigaddset(&mask_, SIGINT);
        ::sigaddset(&mask_, SIGTERM);
        const int error = ::pthread_sigmask(SIG_BLOCK, &mask_, &previous_);
        if (error != 0)
            throw std::system_error(error, std::generic_category(), "pthread_sigmask");
    }
    ~StopSignalMask() {
        const int error = ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
        if (error != 0) {
            NETLIB_LOG_ERROR << "restore signal mask errno=" << error;
        }
    }

    const sigset_t& mask() const { return mask_; }

private:
    sigset_t mask_{};
    sigset_t previous_{};
};

class SignalStop : private Noncopyable {
    /*
    ** 基于 signalfd 的停止信号监听器：将 SIGINT/SIGTERM 转为所属 EventLoop 的普通可读事件
    ** 避免在异步信号处理器内直接触碰非信号安全的网络库对象；须比全部工作线程活得更久
    */
public:
    using SignalCallback = std::function<void()>;

    // 在所属 loop 线程屏蔽信号并注册 signalfd 读事件；析构须在事件分发之外执行
    explicit SignalStop(EventLoop* loop)
        : loop_(checkLoopInThread(loop)), fd_(createFd(mask_.mask())), channel_(loop_, fd_) {
        try {
            channel_.setReadCallback([this](Timestamp) {
                for (;;) {
                    signalfd_siginfo signal{};
                    ssize_t count;
                    do {
                        count = ::read(fd_, &signal, sizeof signal);
                    } while (count < 0 && errno == EINTR);
                    if (count == static_cast<ssize_t>(sizeof signal)) {
                        // 1. 读出一条完整信号记录：触发用户停机回调，未配置时默认退出循环
                        if (callback_)
                            callback_();
                        else
                            loop_->quit();
                        continue; // 消费同批待处理的停止信号，再返回事件循环
                    }
                    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                        // 2. 非阻塞 signalfd 已读空，本轮处理结束
                        return;
                    // 3. 非预期短读或系统错误
                    const int error = count < 0 ? errno : EIO;
                    throw std::system_error(error, std::generic_category(), "read signalfd");
                }
            });
            channel_.enableReading();
        } catch (...) {
            // 捕获 Channel 注册失败抛出的异常，摘除半成品注册并关闭 signalfd 防泄漏
            channel_.disableAll();
            channel_.remove();
            ::close(fd_);
            throw;
        }
    }

    ~SignalStop() {
        loop_->assertInLoopThread();
        channel_.disableAll();
        channel_.remove();
        ::close(fd_);
    }

    void setCallback(SignalCallback cb) {
        loop_->assertInLoopThread();
        callback_ = std::move(cb);
    }

private:
    static int createFd(const sigset_t& mask) {
        const int fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (fd < 0) {
            const int error = errno;
            throw std::system_error(error, std::generic_category(), "signalfd");
        }
        return fd;
    }

private:
    EventLoop* loop_;          // 所属事件循环（借用指针）
    StopSignalMask mask_;      // 先阻塞当前线程信号，析构时最后恢复
    const int fd_;             // signalfd 文件描述符
    Channel channel_;          // 监听 signalfd 可读事件的通道
    SignalCallback callback_;  // 每次收到停止信号记录时的回调
};

} // namespace netlib::example

#endif // NETLIB_SIGNAL_STOP_H
