#ifndef NETLIB_PINGPONG_CLIENT_H
#define NETLIB_PINGPONG_CLIENT_H

#include <atomic>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "signal_stop.h"
#include "netlib/eventloopthreadpool.h"
#include "netlib/tcpClient.h"

// 示例专用字节流乒乓客户端支持代码，不属于安装的公共头文件。
namespace netlib::example {

struct PingPongOptions {
    std::string host = "127.0.0.1";
    uint16_t port = 12300;
    int threads = 1;
    int connections = 4;
    std::size_t blockSize = 1024;
    double duration = 3.0;
    double stopTimeout = 0.5;
    bool retry = false;
    bool help = false;
};

inline PingPongOptions parsePingPongOptions(int argc, const char* const argv[]) {
    constexpr int kMaxConnections = 65535;
    constexpr int kMaxBlockSize = 16 * 1024 * 1024;

    PingPongOptions options;
    for (int i = 1; i < argc; ++i) {
        const std::string option(argv[i]);
        if (option == "--help") {
            options.help = true;
            continue;
        }
        if (option == "--retry") {
            options.retry = true;
            continue;
        }
        if (option != "--host" && option != "--port" && option != "--threads" &&
            option != "--connections" && option != "--block-size" &&
            option != "--duration" && option != "--stop-timeout")
            throw std::invalid_argument("unknown option: " + option);
        if (++i == argc)
            throw std::invalid_argument("missing value for " + option);
        const std::string text(argv[i]);
        if (option == "--host") {
            if (text.empty())
                throw std::invalid_argument("invalid value for --host: empty");
            (void)InetAddress(text, 1); // 立即校验点分十进制 IPv4 地址合法性
            options.host = text;
        } else if (option == "--port") {
            options.port = static_cast<uint16_t>(parseIntOption(option, text, 1, 65535));
        } else if (option == "--threads") {
            options.threads = parseIntOption(option, text, 0, INT_MAX);
        } else if (option == "--connections") {
            options.connections = parseIntOption(option, text, 1, kMaxConnections);
        } else if (option == "--block-size") {
            options.blockSize = static_cast<std::size_t>(parseIntOption(option, text, 1, kMaxBlockSize));
        } else if (option == "--duration") {
            options.duration = parseSecondsOption(option, text, /* allowZero = */ false);
        } else {
            options.stopTimeout = parseSecondsOption(option, text, /* allowZero = */ true);
        }
    }
    return options;
}

inline void printPingPongUsage(std::ostream& output) {
    output << "Usage: pingpong_client [--host IPv4] [--port 1..65535] [--threads N]\n"
           << "                       [--connections 1..65535] [--block-size 1..16777216]\n"
           << "                       [--duration seconds] [--stop-timeout seconds]\n"
           << "                       [--retry] [--help]\n"
           << "Defaults: host 127.0.0.1, port 12300, threads 1, connections 4,\n"
           << "          block-size 1024, duration 3 seconds, stop timeout 0.5 seconds.\n"
           << "When duration expires or the first SIGINT/SIGTERM arrives, active connections\n"
           << "half-close and drain in-flight echo replies within stop-timeout.\n"
           << "A second SIGINT/SIGTERM or stop-timeout expiration forces immediate cleanup.\n";
}

struct PingPongStats {
    std::size_t configuredConnections = 0; // 配置的总会话数
    std::size_t connectedSessions = 0;     // 至少成功建连过一次的会话数
    std::uint64_t roundTrips = 0;          // 完整收齐整块回显的往返总轮数
    std::uint64_t bytesRead = 0;           // 累计收到的回显总字节数
    double elapsedSeconds = 0.0;           // 实际运行耗时秒数

    double qps() const {
        return elapsedSeconds > 0.0 ? static_cast<double>(roundTrips) / elapsedSeconds : 0.0;
    }
    double mibPerSecond() const {
        return elapsedSeconds > 0.0
            ? (static_cast<double>(bytesRead) / (1024.0 * 1024.0)) / elapsedSeconds
            : 0.0;
    }
};

class PingPongSession : private Noncopyable {
    /*
    ** 单条乒乓压测会话：独占包装一个 TcpClient，严格在分配给它的所属 ioLoop 线程构造、运行与析构
    ** 连接建立后发出一块固定大小的初始数据；每收满一整块回显就再发下一块，保证管道内始终只有一块在飞
    ** 进入停止阶段后调 disconnect() 半关闭写端，继续收齐对端回显残余字节后再汇报本会话收尾完成
    */
public:
    PingPongSession(EventLoop* ioLoop,
                    const InetAddress& serverAddr,
                    const std::string& name,
                    const std::string& payload,
                    bool retry,
                    std::function<void()> onSessionDone)
        : loop_(checkLoopInThread(ioLoop)),
          payload_(payload),
          retry_(retry),
          onSessionDone_(std::move(onSessionDone)),
          client_(loop_, serverAddr, name) {
        client_.setConnectionCallback([this](const TcpConnectionPtr& conn) { onConnection(conn); });
        client_.setMessageCallback([this](const TcpConnectionPtr& conn, Buffer* buf, Timestamp time) {
            onMessage(conn, buf, time);
        });
    }

    ~PingPongSession() {
        loop_->assertInLoopThread();
    }

    // 会话生命周期控制系列（均在所属 ioLoop 线程执行）
    void start() {
        loop_->assertInLoopThread();
        if (retry_)
            client_.enableRetry();
        client_.connect();
    }
    void stopGracefully() {
        loop_->assertInLoopThread();
        stopping_ = true;
        // 停掉未完成的拨号并对已建立连接发起半关闭，保留读端等待在途回显排空
        client_.disconnect();
        maybeReportDone();
    }
    void forceStop() {
        loop_->assertInLoopThread();
        stopping_ = true;
        client_.stop();
        if (auto conn = client_.connection())
            conn->forceClose();
        maybeReportDone();
    }

    // 所属循环与无锁统计快照读取系列（统计值由所属线程单写，主线程收尾时读取）
    EventLoop* loop() const { return loop_; }
    bool everConnected() const { return everConnected_.load(std::memory_order_relaxed); }
    std::uint64_t roundTrips() const { return roundTrips_.load(std::memory_order_relaxed); }
    std::uint64_t bytesRead() const { return bytesRead_.load(std::memory_order_relaxed); }

private:
    void onConnection(const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            // 1. 连接上线：清零上一代可能残留的半块计数，若尚未进入停止阶段则发出第一拍数据块
            active_ = true;
            everConnected_.store(true, std::memory_order_relaxed);
            partialBytes_ = 0;
            if (!stopping_)
                conn->send(payload_);
        } else {
            // 2. 连接下线：标记当前无活动连接，核查是否需要向主循环汇报本会话彻底结束
            active_ = false;
            maybeReportDone();
        }
    }

    void onMessage(const TcpConnectionPtr& conn, Buffer* buf, Timestamp) {
        const std::size_t n = buf->readableBytes();
        // 立即清空输入缓冲复位读游标，避免大块乒乓下 Buffer 反复扩容或搬移内存
        buf->retrieveAll();
        bytesRead_.store(bytesRead_.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
        partialBytes_ += n;

        // TCP 流可能把一块回显拆成多次送达，攒够整块大小才计一次完整往返并触发下一拍
        std::uint64_t completed = 0;
        while (partialBytes_ >= payload_.size()) {
            partialBytes_ -= payload_.size();
            ++completed;
            if (!stopping_)
                conn->send(payload_);
        }
        if (completed > 0) {
            roundTrips_.store(roundTrips_.load(std::memory_order_relaxed) + completed,
                              std::memory_order_relaxed);
        }
    }

    void maybeReportDone() {
        loop_->assertInLoopThread();
        if (reportedDone_ || active_)
            return;
        // 1. 已收到主控停止指令且当前连接已彻底断开（或从未连上）
        // 2. 未开启断线自动重连，且曾经连上过又被对端关闭（底层不会再重拨）
        if (stopping_ || (!retry_ && everConnected_.load(std::memory_order_relaxed))) {
            reportedDone_ = true;
            if (onSessionDone_)
                onSessionDone_();
        }
    }

private:
    EventLoop* const loop_;                         // 所属 I/O 事件循环（借用指针）
    const std::string& payload_;                    // 共享只读发送数据块（由 PingPongClient 保活）
    const bool retry_;                              // 断线后是否自动重连
    std::function<void()> onSessionDone_;           // 本会话彻底结束时的单次通知回调
    TcpClient client_;                              // 底层客户端连接管家

    bool active_ = false;                           // 当前是否持有已上线的连接
    bool stopping_ = false;                         // 是否已进入停止排空或强制关闭阶段
    bool reportedDone_ = false;                     // 确保每个会话最多向主控汇报一次完成
    std::size_t partialBytes_ = 0;                  // 当前在途回显块已攒够的字节数

    std::atomic_bool everConnected_{false};         // 是否至少成功建立过一次连接
    std::atomic<std::uint64_t> roundTrips_{0};      // 本会话累计完成的整块往返数
    std::atomic<std::uint64_t> bytesRead_{0};       // 本会话累计收到的回显字节数
};

class PingPongClient : private Noncopyable {
    /*
    ** 多线程多连接乒乓压测总控：在主 baseLoop 上管理工作线程池、全部 PingPongSession 与停机定时器
    ** 启动时将各会话分发到对应工作 loop 线程构造并拨号；到点或收到信号时协调优雅半关闭与超时强关
    ** 析构时通过跨线程屏障在各工作 loop 安全销毁会话（满足 TcpClient 同线程析构契约），最后回收线程池
    */
public:
    using StopCallback = std::function<void()>;

    PingPongClient(EventLoop* baseLoop,
                   const InetAddress& serverAddr,
                   const PingPongOptions& options,
                   const std::string& name = "PingPongClient")
        : baseLoop_(checkLoopInThread(baseLoop)),
          serverAddr_(serverAddr),
          options_(validateOptions(options)),
          name_(name),
          payload_(makePayload(options_.blockSize)),
          pool_(baseLoop_, name_ + "-io"),
          alive_(std::make_shared<std::atomic_bool>(true)) {
        pool_.setThreadNum(options_.threads);
    }

    ~PingPongClient() {
        baseLoop_->assertInLoopThread();
        alive_->store(false);
        cancelTimer(durationTimer_, durationCanceled_);
        cancelTimer(stopDeadlineTimer_, stopDeadlineCanceled_);
        // 必须在 pool_ 析构退出工作线程之前，先把分布在各工作 loop 上的 Session 同步销毁干净
        cleanupSessions();
    }

    // 启动线程池、在各目标 ioLoop 上构造全部会话并发起拨号，同时挂上持续时间定时器
    void start(StopCallback onStopped = {}) {
        baseLoop_->assertInLoopThread();
        if (started_)
            throw std::logic_error("PingPongClient can only be started once");
        started_ = true;
        onStopped_ = std::move(onStopped);

        pool_.start();
        const std::size_t count = static_cast<std::size_t>(options_.connections);
        sessions_.resize(count);
        sessionLoops_.resize(count, nullptr);
        startTime_ = Clock::now();

        try {
            const std::weak_ptr<std::atomic_bool> weak = alive_;
            std::vector<std::future<void>> creations;
            for (std::size_t i = 0; i < count; ++i) {
                EventLoop* ioLoop = pool_.getNextLoop();
                sessionLoops_[i] = ioLoop;
                const std::string sessionName = name_ + '#' + std::to_string(i + 1);
                auto notifyDone = [this, weak] {
                    baseLoop_->queueInLoop([this, weak] {
                        if (auto alive = weak.lock(); alive && alive->load())
                            handleSessionDone();
                    });
                };

                if (ioLoop == baseLoop_) {
                    // 1. 零工作线程模式：直接在主循环线程构造并启动会话
                    sessions_[i] = std::make_unique<PingPongSession>(
                        ioLoop, serverAddr_, sessionName, payload_, options_.retry, std::move(notifyDone));
                    sessions_[i]->start();
                } else {
                    // 2. 多工作线程模式：投递到所属工作 loop 线程构造 TcpClient，满足其同线程构造契约
                    auto ready = std::make_shared<std::promise<void>>();
                    creations.push_back(ready->get_future());
                    ioLoop->runInLoop([this, i, ioLoop, sessionName,
                                       notifyDone = std::move(notifyDone), ready]() mutable {
                        try {
                            sessions_[i] = std::make_unique<PingPongSession>(
                                ioLoop, serverAddr_, sessionName, payload_, options_.retry,
                                std::move(notifyDone));
                            sessions_[i]->start();
                            ready->set_value();
                        } catch (...) {
                            ready->set_exception(std::current_exception());
                        }
                    });
                }
            }
            for (auto& created : creations)
                created.get();
        } catch (...) {
            // 捕获半途构造异常，安全清理已建好的部分会话后再向上抛出
            cleanupSessions();
            throw;
        }

        // 挂上压测总时长闹钟：到期后自动转入第一阶段优雅半关闭排空
        armTimer(durationTimer_, durationCanceled_, options_.duration, [this] {
            stop(options_.stopTimeout);
        });
    }

    // 第一阶段优雅停止：取消新拨号并对在线连接走半关闭排空，同时设置强关兜底死线
    void stop(double timeoutSeconds) {
        baseLoop_->assertInLoopThread();
        if (!started_ || completed_ || stopping_)
            return;
        stopping_ = true;
        cancelTimer(durationTimer_, durationCanceled_);

        if (timeoutSeconds <= 0.0) {
            forceStop();
            return;
        }

        armTimer(stopDeadlineTimer_, stopDeadlineCanceled_, timeoutSeconds, [this] {
            forceStop();
        });
        for (std::size_t i = 0; i < sessions_.size(); ++i) {
            if (!sessions_[i])
                continue;
            PingPongSession* session = sessions_[i].get();
            sessionLoops_[i]->runInLoop([session] { session->stopGracefully(); });
        }
    }

    // 第二阶段强制停止：取消死线并对所有残余活动连接执行 forceClose 立即收尾
    void forceStop() {
        baseLoop_->assertInLoopThread();
        if (!started_ || completed_ || forced_)
            return;
        stopping_ = true;
        forced_ = true;
        cancelTimer(durationTimer_, durationCanceled_);
        cancelTimer(stopDeadlineTimer_, stopDeadlineCanceled_);

        for (std::size_t i = 0; i < sessions_.size(); ++i) {
            if (!sessions_[i])
                continue;
            PingPongSession* session = sessions_[i].get();
            sessionLoops_[i]->runInLoop([session] { session->forceStop(); });
        }
    }

    // 绑定两段式信号退出：首次信号优雅半关闭排空，二次信号立即强关并退出主循环
    void stopOnSignal(SignalStop& signals, double timeoutSeconds) {
        baseLoop_->assertInLoopThread();
        signals.setCallback([this, timeoutSeconds, firstReceived = false]() mutable {
            if (firstReceived) {
                forceStop();
                baseLoop_->quit();
                return;
            }
            firstReceived = true;
            stop(timeoutSeconds);
        });
    }

    // 汇总结果查询与格式化打印系列
    PingPongStats stats() const {
        baseLoop_->assertInLoopThread();
        if (statsSnapshotReady_)
            return finalStats_;
        return collectStats();
    }
    void printSummary(std::ostream& output) const {
        const PingPongStats s = stats();
        const auto flags = output.flags();
        const auto precision = output.precision();
        output << "SUMMARY"
               << " connections=" << s.configuredConnections
               << " connected=" << s.connectedSessions
               << " round_trips=" << s.roundTrips
               << " bytes=" << s.bytesRead
               << std::fixed << std::setprecision(3)
               << " elapsed_s=" << s.elapsedSeconds
               << std::setprecision(1)
               << " qps=" << s.qps()
               << std::setprecision(2)
               << " mib_per_s=" << s.mibPerSecond()
               << std::endl;
        output.flags(flags);
        output.precision(precision);
    }

private:
    using Clock = std::chrono::steady_clock;

    static PingPongOptions validateOptions(const PingPongOptions& options) {
        if (options.threads < 0 || options.connections < 1 || options.blockSize < 1 ||
            options.duration <= 0.0 || options.stopTimeout < 0.0)
            throw std::invalid_argument("invalid PingPongOptions");
        return options;
    }

    static std::string makePayload(std::size_t blockSize) {
        std::string bytes(blockSize, '\0');
        for (std::size_t i = 0; i < blockSize; ++i)
            bytes[i] = static_cast<char>('A' + (i % 26));
        return bytes;
    }

    void armTimer(TimerId& timerId, std::shared_ptr<bool>& canceledFlag,
                  double seconds, std::function<void()> action) {
        cancelTimer(timerId, canceledFlag);
        const std::weak_ptr<std::atomic_bool> weak = alive_;
        auto canceled = std::make_shared<bool>(false);
        timerId = baseLoop_->runAfter(seconds, [weak, canceled, action = std::move(action)] {
            if (auto alive = weak.lock(); alive && alive->load() && !*canceled)
                action();
        });
        canceledFlag = std::move(canceled);
    }

    void cancelTimer(TimerId& timerId, std::shared_ptr<bool>& canceledFlag) {
        if (canceledFlag) {
            *canceledFlag = true;
            baseLoop_->cancel(timerId);
            canceledFlag.reset();
            timerId = TimerId();
        }
    }

    void handleSessionDone() {
        baseLoop_->assertInLoopThread();
        if (completed_)
            return;
        if (++finishedSessions_ < sessions_.size())
            return;

        completed_ = true;
        stopTime_ = Clock::now();
        cancelTimer(durationTimer_, durationCanceled_);
        cancelTimer(stopDeadlineTimer_, stopDeadlineCanceled_);
        if (onStopped_)
            onStopped_();
        else
            baseLoop_->quit();
    }

    PingPongStats collectStats() const {
        PingPongStats result;
        result.configuredConnections = static_cast<std::size_t>(options_.connections);
        if (!started_)
            return result;
        const Clock::time_point end = completed_ ? stopTime_ : Clock::now();
        result.elapsedSeconds = std::chrono::duration<double>(end - startTime_).count();
        for (const auto& session : sessions_) {
            if (!session)
                continue;
            if (session->everConnected())
                ++result.connectedSessions;
            result.roundTrips += session->roundTrips();
            result.bytesRead += session->bytesRead();
        }
        return result;
    }

    void cleanupSessions() {
        if (sessions_.empty())
            return;
        if (!completed_) {
            stopTime_ = Clock::now();
            completed_ = true;
        }
        // 在销毁各会话前先固化最终统计快照，确保析构前或重入清理后数据不丢
        finalStats_ = collectStats();
        statsSnapshotReady_ = true;

        // 1. 先原地销毁归属主循环 baseLoop_ 的会话
        for (std::size_t i = 0; i < sessions_.size(); ++i) {
            if (sessions_[i] && sessionLoops_[i] == baseLoop_)
                sessions_[i].reset();
        }

        // 2. 将归属各工作 loop 的会话打包投递回对应线程销毁，并经两轮队列确认残余回调排空
        std::vector<std::future<void>> completions;
        if (pool_.started()) {
            for (EventLoop* ioLoop : pool_.getAllLoops()) {
                if (ioLoop == baseLoop_)
                    continue;
                auto owned = std::make_shared<std::vector<std::unique_ptr<PingPongSession>>>();
                for (std::size_t i = 0; i < sessions_.size(); ++i) {
                    if (sessions_[i] && sessionLoops_[i] == ioLoop)
                        owned->push_back(std::move(sessions_[i]));
                }
                auto done = std::make_shared<std::promise<void>>();
                completions.push_back(done->get_future());
                // std::function 要求闭包可拷贝，用 shared_ptr 包装独占容器投递到所属 ioLoop 销毁
                ioLoop->queueInLoop([ioLoop, owned, done] {
                    try {
                        owned->clear(); // 在所属 ioLoop 的事件分发之外安全触发 ~PingPongSession -> ~TcpClient
                        ioLoop->queueInLoop([done] { done->set_value(); });
                    } catch (...) {
                        done->set_exception(std::current_exception());
                    }
                });
            }
        }
        for (auto& completion : completions)
            completion.get();
        sessions_.clear();
        sessionLoops_.clear();
    }

private:
    EventLoop* const baseLoop_;                             // 主控事件循环（借用指针）
    const InetAddress serverAddr_;                          // 目标回声服务器地址
    const PingPongOptions options_;                         // 运行参数配置
    const std::string name_;                                // 客户端实例名
    const std::string payload_;                             // 所有会话共享的只读发送块
    EventLoopThreadPool pool_;                              // I/O 工作线程池（须比全部 sessions_ 活得更久）
    const std::shared_ptr<std::atomic_bool> alive_;         // 主控存活令牌

    std::vector<std::unique_ptr<PingPongSession>> sessions_; // 各并发连接会话（按 sessionLoops_ 归属销毁）
    std::vector<EventLoop*> sessionLoops_;                   // 记录每条会话绑定的目标 I/O 循环
    StopCallback onStopped_;                                 // 全部会话收尾完毕时的回调

    bool started_ = false;
    bool stopping_ = false;
    bool forced_ = false;
    bool completed_ = false;
    std::size_t finishedSessions_ = 0;

    Clock::time_point startTime_{};
    Clock::time_point stopTime_{};
    TimerId durationTimer_;
    std::shared_ptr<bool> durationCanceled_;
    TimerId stopDeadlineTimer_;
    std::shared_ptr<bool> stopDeadlineCanceled_;

    PingPongStats finalStats_{};
    bool statsSnapshotReady_ = false;
};

} // namespace netlib::example

#endif // NETLIB_PINGPONG_CLIENT_H
