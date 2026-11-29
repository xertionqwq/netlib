#ifndef NETLIB_ECHOCLIENT_H
#define NETLIB_ECHOCLIENT_H

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>
#include <utility>

#include "signal_stop.h"
#include "netlib/tcpClient.h"

namespace netlib::example {

struct EchoClientOptions {
    std::string host = "127.0.0.1";
    uint16_t port = 12300;
    double stopTimeout = 0.5;
    bool retry = false;
    bool help = false;
};

inline EchoClientOptions parseEchoClientOptions(int argc, const char* const argv[]) {
    EchoClientOptions options;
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
        if (option != "--host" && option != "--port" && option != "--stop-timeout")
            throw std::invalid_argument("unknown option: " + option);
        if (++i == argc)
            throw std::invalid_argument("missing value for " + option);
        const std::string text(argv[i]);
        if (option == "--host") {
            (void)InetAddress(text, 1); // 立即校验点分十进制 IPv4 地址合法性
            options.host = text;
        } else if (option == "--port") {
            options.port = static_cast<uint16_t>(parseIntOption(option, text, 1, 65535));
        } else {
            options.stopTimeout = parseSecondsOption(option, text, /* allowZero = */ true);
        }
    }
    return options;
}

inline void printEchoClientUsage(std::ostream& output) {
    output << "Usage: echo_client [--host IPv4] [--port 1..65535] [--stop-timeout seconds] [--retry] [--help]\n"
           << "Defaults: host 127.0.0.1, port 12300, stop timeout 0.5 seconds, retry disabled.\n"
           << "Copies stdin to the server and writes echo bytes to stdout. EOF half-closes the connection.\n"
           << "The first SIGINT/SIGTERM stops input and waits up to stop-timeout for the remaining echo.\n"
           << "A second signal or an expired deadline forces the connection closed.\n";
}

class EchoClient : private Noncopyable {
    /*
    ** 单连接终端与流式回声客户端：在同一个单线程 EventLoop 内串联标准输入流与 TcpClient 网络收发
    ** 支持管道/终端的 epoll 事件驱动读取，以及普通文件或 /dev/null 触发 EPERM 时的分块排队回退
    ** 采用“读一块 -> 等 WriteComplete -> 再读下一块”的背压策略控制内存；输入 EOF 时走半关闭等齐回显
    ** inputFd 与 outputFd 均为借用描述符（由调用者持有并保持到客户端析构，本类绝不代为 close 或改 O_NONBLOCK）
    */
public:
    // 在所属 loop 线程构造并绑定连接、写完成与回显消息回调；析构时自动摘除输入 Channel 与停机定时器
    EchoClient(EventLoop* loop, const EchoClientOptions& options,
               int inputFd = STDIN_FILENO, int outputFd = STDOUT_FILENO)
        : loop_(checkLoopInThread(loop)),
          inputFd_(inputFd),
          outputFd_(outputFd),
          retry_(options.retry),
          stopTimeout_(options.stopTimeout),
          client_(loop_, InetAddress(options.host, options.port), "EchoClient") {
        const std::weak_ptr<bool> alive = alive_;
        client_.setConnectionCallback([this, alive](const TcpConnectionPtr& conn) {
            if (!alive.expired())
                onConnection(conn);
        });
        // 每块输入数据排空到底层 socket 后才解除背压，恢复读取下一块输入
        client_.setWriteCompleteCallback([this, alive](const TcpConnectionPtr& conn) {
            if (!alive.expired() && conn->connected()) {
                writePending_ = false;
                resumeInput(conn);
            }
        });
        client_.setMessageCallback([this, alive](const TcpConnectionPtr&, Buffer* buffer, Timestamp) {
            if (!alive.expired())
                writeOutput(buffer);
        });
        if (retry_)
            client_.enableRetry();
    }

    ~EchoClient() {
        loop_->assertInLoopThread();
        alive_.reset(); // 使待办队列中残留的弱引用任务立即失效
        cancelStopTimer();
        removeInputChannel();
    }

    // 启动拨号与绑定两段式信号退出控制系列
    void start() { client_.connect(); }
    void stopOnSignal(SignalStop& signals) {
        const std::weak_ptr<bool> alive = alive_;
        signals.setCallback([this, alive] {
            if (!alive.expired())
                onStopSignal();
        });
    }

private:
    template<typename Callback>
    void queueWhileAlive(Callback callback) {
        const std::weak_ptr<bool> alive = alive_;
        loop_->queueInLoop([alive, callback = std::move(callback)] {
            if (!alive.expired())
                callback();
        });
    }

    bool canReadInput(const TcpConnectionPtr& conn) const {
        return conn && conn->connected() && !inputEnded_ && !stopping_ && !writePending_;
    }

    void onConnection(const TcpConnectionPtr& conn) {
        writePending_ = false;
        if (conn->connected()) {
            // 1. 连接成功上线：排到待办队列再去注册 inputFd_，避免非 EPERM 的注册异常被 TcpClient::newConnection
            // 的 try-catch 当作网络连接故障吞掉，确保致命输入错误能直达 main() 退出
            queueWhileAlive([this, conn] { resumeInput(conn); });
        } else {
            // 2. 连接断开：先暂停读取输入；若未开重连、输入已读完或正在信号停机，则取消死线直接退出事件循环
            pauseInput();
            if (!retry_ || inputEnded_ || stopping_) {
                cancelStopTimer();
                loop_->quit();
            }
        }
    }

    void resumeInput(const TcpConnectionPtr& conn) {
        if (!canReadInput(conn))
            return;
        // 1. 已知 inputFd_ 不支持 epoll（如普通文件或 /dev/null）：直接排队按块读取
        if (inputUnpollable_) {
            queueInputRead();
            return;
        }
        // 2. 输入 Channel 已创建过：按需重新打开可读监听即可
        if (inputChannel_) {
            if (!inputChannel_->isReading())
                inputChannel_->enableReading();
            return;
        }

        // 3. 首次挂载 inputFd_：同时绑定 Read/Close/Error 回调——尤其空管道关闭写端时内核可能只报 EPOLLHUP
        // 而不带 EPOLLIN，必须绑上 CloseCallback 才能消费 EOF，否则会陷入死循环空转
        auto channel = std::make_unique<Channel>(loop_, inputFd_);
        channel->setReadCallback([this](Timestamp) { queueInputRead(); });
        channel->setCloseCallback([this] { queueInputRead(); });
        channel->setErrorCallback([this] { queueInputRead(); });
        try {
            channel->enableReading();
        } catch (const std::system_error& error) {
            // 捕获 epoll_ctl 注册异常：若是普通文件或 /dev/null 触发的 EPERM，Poller 已自动回滚记录，
            // 局部 channel 直接释放并切换为分块排队读取模式；其他硬错误（如 EBADF/EIO）照常上抛
            if (error.code() != std::errc::operation_not_permitted)
                throw;
            inputUnpollable_ = true;
            queueInputRead();
            return;
        }
        inputChannel_ = std::move(channel);
    }

    void queueInputRead() {
        if (readQueued_)
            return;
        // 推迟到本批事件分发结束后的 doPendingFunctors 中再真正读输入并发送：
        // 既避免读到 EOF 时在 inputChannel_ 自己的 handleEvent 栈内自毁 Channel，
        // 也避免同步 send 失败触发 TCP 连接关闭时与同批活跃 Channel 断言冲突
        queueWhileAlive([this] {
            readQueued_ = false;
            readInput();
        });
        readQueued_ = true;
    }

    void readInput() {
        const auto conn = client_.connection();
        if (!canReadInput(conn))
            return;

        // 单次有界读取 64 KiB（不改借用 fd 的 O_NONBLOCK 标志，避免污染父 Shell 终端状态）
        std::array<char, 64 * 1024> bytes;
        ssize_t count;
        do {
            count = ::read(inputFd_, bytes.data(), bytes.size());
        } while (count < 0 && errno == EINTR);

        if (count > 0) {
            // 1. 读到有效字节：立起写背压标记并暂停继续读输入，等本块经 WriteComplete 排空后再恢复
            writePending_ = true;
            pauseInput();
            conn->send(bytes.data(), static_cast<std::size_t>(count));
        } else if (count == 0) {
            // 2. 读到输入 EOF（Ctrl+D 或管道/文件结束）：彻底摘除输入 Channel（不关借用的 inputFd_），
            // 调用 disconnect() 半关闭 TCP 写端发 FIN，继续留在循环里收齐对端残余回显
            inputEnded_ = true;
            removeInputChannel();
            client_.disconnect();
        } else {
            // 3. 读取出错：非阻塞流偶发 EAGAIN 可等待下次通知；普通文件回退模式或硬错误直接抛异常退出
            const int error = errno;
            if ((error != EAGAIN && error != EWOULDBLOCK) || inputUnpollable_)
                throw std::system_error(error, std::generic_category(), "read input");
        }
    }

    void pauseInput() {
        if (inputChannel_ && inputChannel_->isReading())
            inputChannel_->disableReading();
    }

    void removeInputChannel() {
        if (inputChannel_) {
            pauseInput();
            inputChannel_->remove();
            inputChannel_.reset();
        }
    }

    void writeOutput(Buffer* buffer) const {
        const char* data = buffer->peek();
        std::size_t remaining = buffer->readableBytes();
        while (remaining > 0) {
            const ssize_t count = ::write(outputFd_, data, remaining);
            if (count > 0) {
                data += count;
                remaining -= static_cast<std::size_t>(count);
                continue;
            }
            const int error = count < 0 ? errno : EIO;
            if (error == EINTR)
                continue;
            if (error == EAGAIN || error == EWOULDBLOCK) {
                // 若外部管道将 outputFd_ 设为了非阻塞，短暂等待可写后再续写，避免丢字节
                pollfd output{outputFd_, POLLOUT, 0};
                if (::poll(&output, 1, -1) >= 0 || errno == EINTR)
                    continue;
                const int pollError = errno;
                throw std::system_error(pollError, std::generic_category(), "poll output");
            }
            throw std::system_error(error, std::generic_category(), "write output");
        }
        buffer->retrieveAll();
    }

    void onStopSignal() {
        // 1. 已处于第一阶段停机等待中，再次收到信号则立即强关退出
        if (stopping_) {
            forceStop();
            return;
        }
        stopping_ = true;
        pauseInput();
        // 2. 尚未建立连接（仍在拨号/退避）或超时设为 0：无需等待回显，直接强停退出
        if (!client_.connection() || stopTimeout_ == 0.0) {
            forceStop();
            return;
        }

        // 3. 存量连接仍在服役：挂上兜底强关死线，并对连接发起半关闭等待在途回显排空
        const std::weak_ptr<bool> alive = alive_;
        stopTimer_ = loop_->runAfter(stopTimeout_, [this, alive] {
            if (!alive.expired() && stopTimer_)
                forceStop();
        });
        client_.disconnect();
    }

    void forceStop() {
        cancelStopTimer();
        client_.stop();
        if (auto conn = client_.connection())
            conn->forceClose();
        loop_->quit();
    }

    void cancelStopTimer() {
        if (stopTimer_) {
            loop_->cancel(*stopTimer_);
            stopTimer_.reset();
        }
    }

private:
    EventLoop* const loop_;                                // 所属事件循环（借用指针）
    const int inputFd_;                                    // 借用的输入描述符（默认 STDIN_FILENO，不负责关闭）
    const int outputFd_;                                   // 借用的输出描述符（默认 STDOUT_FILENO，不负责关闭）
    const bool retry_;                                     // 连接意外断开后是否自动重连继续转发剩余输入
    const double stopTimeout_;                             // 首次信号后的半关闭回显等待上限秒数

    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true); // 存活令牌，析构时 reset 使排队回调失效
    std::unique_ptr<Channel> inputChannel_;                // 可 epoll 监听的输入流通道（普通文件回退模式下为空）
    std::optional<TimerId> stopTimer_;                     // 信号停机总死线定时器标识
    bool inputUnpollable_ = false;                         // inputFd_ 是否因 EPERM 走分块排队读取回退模式
    bool inputEnded_ = false;                              // 输入端是否已读到 EOF
    bool readQueued_ = false;                              // 待办队列中是否已排有未执行的 readInput 任务
    bool writePending_ = false;                            // 上一块发送数据是否仍在等待 WriteComplete 排空
    bool stopping_ = false;                                // 是否已收到停止信号进入收尾阶段
    TcpClient client_;                                     // 底层单连接客户端管家（置于末尾以便析构时先摘输入通道后拆连接）
};

} // namespace netlib::example

#endif // NETLIB_ECHOCLIENT_H
