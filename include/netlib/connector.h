#ifndef NETLIB_CONNECTOR_H
#define NETLIB_CONNECTOR_H

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <functional>
#include <memory>
#include <system_error>
#include <utility>
#include <sys/socket.h>
#include <unistd.h>

#include "netlib/channel.h"
#include "netlib/eventloop.h"
#include "netlib/inetAddress.h"
#include "netlib/log.h"
#include "netlib/noncopyable.h"
#include "netlib/socket.h"
#include "netlib/timerId.h"

namespace netlib {

class Connector : private Noncopyable,
                  public std::enable_shared_from_this<Connector> {
    /*
    ** 客户端专职非阻塞拨号器：只负责将 TCP 连接拨通并交出健康 sockfd，不参与业务数据收发
    ** 握手等待期临时持有 sockfd 与 Channel 挂到 Poller 等可写事件；失败则借 EventLoop 定时器做指数退避重拨
    ** 实例须由 shared_ptr 管理（供异步任务与弱引用定时器保活），loop 必须比 Connector 活得更久
    */
public:
    using NewConnectionCallback = std::function<void(int sockfd)>;

    // 允许在任意线程构造（仅校验 loop 非空）；析构时自动取消退避定时器并兜底清理在途 Channel 与 fd
    Connector(EventLoop* loop, const InetAddress& serverAddr);
    ~Connector();

    // 配置与目标地址查询（回调须在首次拨号前或所属 loop 线程内设置；拨通后向该回调移交 sockfd 所有权）
    void setNewConnectionCallback(NewConnectionCallback cb);
    const InetAddress& serverAddress() const { return serverAddr_; }

    // 拨号启停控制系列：start/stop 支持跨线程投递；restart 仅限所属 loop 线程调用（重置退避为 500ms 并立即重拨）
    void start();
    void restart();
    void stop();

private:
    friend class TcpClient;

    enum class StateE {
        kDisconnected, // 未连接或正在等待退避闹钟（手里无 fd、无 Channel）
        kConnecting,   // SYN 已发出，正通过临时 Channel 等握手结果（独占在途 fd 与 Channel）
        kConnected     // 握手成功且已将 fd 移交给上层（手里无 fd、无 Channel）
    };
    static constexpr int kInitRetryDelayMs = 500;      // 重试开始时间 0.5s
    static constexpr int kMaxRetryDelayMs = 30 * 1000; // 重试时间上限 30s

    void startInLoop();            // 在所属 loop 线程检查状态并发起拨号
    void stopInLoop();             // 在所属 loop 线程取消退避并掐断在途握手
    void stopSynchronously();      // TcpClient 在所属 loop 线程、事件分发之外析构时使用
    void connect();                // 创建新非阻塞 fd 并发起 ::connect，按错误码三路分流
    void connecting(int sockfd);   // 包装临时 Channel 注册到 Poller 等待握手结果
    int removeAndResetChannel();   // 从 Poller 摘除临时 Channel、安排延后析构并取出在途 fd
    void handleWrite();            // 可写/挂断唤醒：验明 SO_ERROR 与自连接后移交 fd 或重拨
    void handleError();            // 错误事件唤醒：取出错误码并转入退避重拨
    void retry(int sockfd);        // 关闭失败的旧 fd，按指数退避向 TimerQueue 挂重拨闹钟
    void cancelRetry();            // 取消未到期的退避闹钟并使同批残留回调失效

private:
    EventLoop* const loop_;          // 所属事件循环（借用指针，不负责释放）
    const InetAddress serverAddr_;   // 目标服务端地址
    std::atomic_bool connect_{false}; // 拨号意愿开关（start/restart 置 true，stop 置 false，可跨线程读写）
    std::atomic_bool started_{false}; // 是否已发起过拨号（用于约束回调配置的线程安全）

    // 以下状态与资源仅在所属 loop_ 线程访问（析构收尾除外）
    StateE state_ = StateE::kDisconnected;                        // 当前拨号客观进度
    std::unique_ptr<Channel> channel_;                             // 仅 kConnecting 阶段非空，借 channel_->fd() 兼管在途 sockfd
    std::shared_ptr<NewConnectionCallback> newConnectionCallback_; // 用 shared_ptr 包装，防回调执行期间自改回调引发闭包自毁
    int retryDelayMs_ = kInitRetryDelayMs;                         // 下次退避等待毫秒数（500ms 起步翻倍，上限 30s）
    TimerId retryTimerId_;                                         // 当前挂在 TimerQueue 中的退避闹钟标识
    std::shared_ptr<bool> retryCanceled_;                          // 同批到期取消标记，防已取出的旧定时回调误触发
};

using ConnectorPtr = std::shared_ptr<Connector>;

inline Connector::Connector(EventLoop* loop, const InetAddress& serverAddr)
    : loop_(checkLoop(loop)), serverAddr_(serverAddr) {
}

inline Connector::~Connector() {
    // 取消可能挂在 TimerQueue 里的退避闹钟，避免残留无效任务
    cancelRetry();
    if (channel_) {
        // 若未经 stop 直接在在途握手期析构，必须在所属 loop 线程从 Poller 摘除 Channel 并释放未移交的 fd
        loop_->assertInLoopThread();
        channel_->disableAll();
        channel_->remove();
        ::close(channel_->fd());
    }
}

inline void Connector::setNewConnectionCallback(NewConnectionCallback cb) {
    NETLIB_ASSERT(!started_ || loop_->isInLoopTread());
    newConnectionCallback_ = cb ? std::make_shared<NewConnectionCallback>(std::move(cb)) : nullptr;
}

inline void Connector::start() {
    auto self = shared_from_this(); // 延长生命至排队任务执行完毕
    started_ = true;
    connect_ = true;
    // 投递到所属 loop 线程串行发起拨号
    loop_->runInLoop([self] { self->startInLoop(); });
}

inline void Connector::restart() {
    loop_->assertInLoopThread();
    started_ = true;
    cancelRetry();
    // 若上一次拨号还在半途等待握手，先拆掉旧 Channel 并关闭旧 fd
    if (state_ == StateE::kConnecting)
        ::close(removeAndResetChannel());
    state_ = StateE::kDisconnected;
    retryDelayMs_ = kInitRetryDelayMs; // 重置退避间隔回到初始 500ms
    connect_ = true;
    startInLoop();
}

inline void Connector::stop() {
    auto self = shared_from_this();
    connect_ = false;
    // 一律走 queueInLoop 推迟到事件分发结束后清理，防止在同批其他 Channel 回调栈内直接调 removeChannel 触发断言
    loop_->queueInLoop([self] { self->stopInLoop(); });
}

inline void Connector::startInLoop() {
    loop_->assertInLoopThread();
    if (!connect_ || state_ != StateE::kDisconnected)
        return;
    // 发起新拨号前先清掉可能尚存的退避定时器，防止旧闹钟到期造成重复并发拨号
    cancelRetry();
    connect();
}

inline void Connector::stopInLoop() {
    loop_->assertInLoopThread();
    // 若排队期间用户又调了 start() 或 restart() 重新打开意愿，则放弃本次停机清理
    if (connect_)
        return;
    cancelRetry();
    if (state_ == StateE::kConnecting) {
        // 掐断在途握手：摘除临时 Channel 并回收尚未交出的裸 fd
        channel_->disableAll();
        channel_->remove();
        ::close(channel_->fd());
        channel_.reset();
        state_ = StateE::kDisconnected;
    }
}

inline void Connector::stopSynchronously() {
    // 供 TcpClient 在事件分发之外析构时直接调 stopInLoop 当场回收定时器与在途 fd，不依赖下一轮待办队列
    loop_->assertInLoopThread();
    connect_ = false;
    stopInLoop();
}

inline void Connector::connect() {
    // 每次拨号都必须新建非阻塞 fd（Linux 下 connect 失败过的旧 socket 状态未定义，不可复用）
    const int sockfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    if (sockfd < 0) {
        const int savedErrno = errno;
        NETLIB_LOG_ERROR << "Connector::connect socket errno=" << savedErrno;
        // 进程或系统 fd 暂时耗尽时不崩进程，转入退避等待稍后重拨；其他创建错误直接放弃
        if (savedErrno == EMFILE || savedErrno == ENFILE)
            retry(-1);
        return;
    }

    const int result = ::connect(sockfd, reinterpret_cast<const sockaddr*>(&serverAddr_.addr()),
                                 serverAddr_.size());
    const int savedErrno = result == 0 ? 0 : errno;
    switch (savedErrno) {
    // 1. 立即连上或非阻塞三次握手进行中：将 sockfd 交给临时 Channel 挂到 Poller 等待结果
    case 0:
    case EINPROGRESS:
    case EINTR:
    case EISCONN:
        try {
            connecting(sockfd);
        } catch (...) {
            // 捕获 Channel 分配（bad_alloc）或 epoll_ctl 注册（system_error）异常，兜底关闭刚创建的裸 sockfd 防泄漏
            ::close(sockfd);
            throw;
        }
        break;
    // 2. 对端暂未监听或网络路由暂不可达：在 retry 内关闭本次废 fd 并挂定时器退避重拨
    case EAGAIN:
    case EADDRINUSE:
    case EADDRNOTAVAIL:
    case ECONNREFUSED:
    case ENETUNREACH:
    case EHOSTUNREACH:
    case ETIMEDOUT:
        retry(sockfd);
        break;
    // 3. 权限不足或地址族非法等不可恢复硬错误：重拨无意义，记日志并关闭 sockfd 直接结束
    default:
        NETLIB_LOG_ERROR << "Connector::connect fd=" << sockfd << " errno=" << savedErrno;
        ::close(sockfd);
        break;
    }
}

inline void Connector::connecting(int sockfd) {
    auto channel = std::make_unique<Channel>(loop_, sockfd);
    // 让临时 Channel 观察 Connector 存活状态，防止事件分发期间对象提前销毁
    channel->tie(shared_from_this());
    channel->setWriteCallback([this] { handleWrite(); });
    channel->setErrorCallback([this] { handleError(); });
    // 必须同时绑定 CloseCallback：异步连接被对端 RST 拒绝时内核常返回 EPOLLHUP（且未关注 EPOLLIN），
    // Channel::handleEventWithGuard 执行完 closeCallback 会直接 return，不绑就会漏掉重拨陷入死循环
    channel->setCloseCallback([this] { handleWrite(); });
    channel->enableWriting(); // 向 Poller 注册可写事件；成功后 sockfd 暂由 channel_ 托管
    channel_ = std::move(channel);
    state_ = StateE::kConnecting;
}

inline int Connector::removeAndResetChannel() {
    // 当前正处于 Channel::handleEvent 调用栈内，不能原地析构正在运行的 Channel 自身：
    // 先在待办队列排好延迟释放守卫（若排队抛异常则不破坏原状态），再从 Poller 摘除事件与注册记录
    auto guard = std::make_shared<std::unique_ptr<Channel>>();
    loop_->queueInLoop([guard] {});
    channel_->disableAll();
    channel_->remove();
    const int sockfd = channel_->fd();
    // 将旧 Channel 移入守卫延后到 doPendingFunctors 结束时销毁；成员 channel_ 当场清空，
    // 确保紧接着上层回调拿同一个 sockfd 注册新 Channel（或立刻 restart）时不会与旧 Channel 冲突
    *guard = std::move(channel_);
    return sockfd; // 将在途 sockfd 取出交由调用处决定移交或关闭
}

inline void Connector::handleWrite() {
    if (state_ != StateE::kConnecting)
        return;
    // 先拆掉临时监听 Channel 拿回裸 sockfd，后续无论成败本轮临时监听都已结束
    const int sockfd = removeAndResetChannel();

    // 第一关：EPOLLOUT 就绪不代表握手成功，必须用 SO_ERROR 核验握手是否出错（如被对端 RST 拒绝）
    const int error = Socket::getSocketError(sockfd);
    if (error != 0) {
        NETLIB_LOG_WARN << "Connector::handleWrite fd=" << sockfd << " errno=" << error;
        retry(sockfd);
        return;
    }

    // 第二关：核验是否撞上本机 TCP 自连接（源端口恰好等于未监听的目标端口）
    bool selfConnected;
    try {
        selfConnected = Socket::isSelfConnect(sockfd);
    } catch (const std::system_error& error) {
        // 捕获 getLocalAddr/getPeerAddr 抛出的 system_error（如握手刚成瞬间被对端重置导致 ENOTCONN），
        // 交由 retry 关闭 sockfd 并退避重拨，防止泄漏 fd 或异常逃出 EventLoop
        NETLIB_LOG_WARN << "Connector::handleWrite " << error.what();
        retry(sockfd);
        return;
    }
    if (selfConnected) {
        NETLIB_LOG_WARN << "Connector::handleWrite self-connect fd=" << sockfd;
        retry(sockfd);
        return;
    }

    // 第三关：握手有效，按当前意愿决定移交还是回收 sockfd
    if (connect_) {
        // 1. 仍在正常拨号：进入已连接态；若有回调则正式移交 sockfd 所有权（局部持有副本防回调内自改）
        state_ = StateE::kConnected;
        if (auto callback = newConnectionCallback_) {
            (*callback)(sockfd); // 自此 sockfd 归上层（如 TcpClient）全权接管，Connector 不再触碰
            return;
        }
    } else {
        // 2. 握手完成前已被用户 stop() 取消：不向上汇报，回到未连接态并由下方统一关闭 sockfd
        state_ = StateE::kDisconnected;
    }
    // 未配置新连接回调或已被中途 stop()，由 Connector 自己回收关闭这颗无人接管的 sockfd
    ::close(sockfd);
}

inline void Connector::handleError() {
    if (state_ != StateE::kConnecting)
        return;
    const int sockfd = removeAndResetChannel();
    const int error = Socket::getSocketError(sockfd);
    NETLIB_LOG_WARN << "Connector::handleError fd=" << sockfd << " errno=" << error;
    retry(sockfd); // 交由 retry 关闭失败的 sockfd 并安排退避重拨
}

inline void Connector::retry(int sockfd) {
    // 先释放本轮失败的旧 fd（socket 创建直接失败时传入 -1 则无需关闭）
    if (sockfd >= 0)
        ::close(sockfd);
    state_ = StateE::kDisconnected;
    if (!connect_)
        return; // 用户已主动 stop()，不再挂重拨闹钟

    // 定时器仅抓 weak_ptr，避免长达数十秒的退避闹钟强行给已废弃的 Connector 续命
    const std::weak_ptr<Connector> weakSelf = shared_from_this();
    auto canceled = std::make_shared<bool>(false);
    retryTimerId_ = loop_->runAfter(retryDelayMs_ / 1000.0, [weakSelf, canceled] {
        // 必须先 lock() 确认对象存活再读 *canceled，避免与其他线程触发的 ~Connector() 析构取消发生数据竞争
        if (auto self = weakSelf.lock(); self && !*canceled) {
            self->retryCanceled_.reset();
            self->retryTimerId_ = TimerId();
            self->startInLoop();
        }
    });
    retryCanceled_ = std::move(canceled);
    retryDelayMs_ = std::min(retryDelayMs_ * 2, kMaxRetryDelayMs); // 指数退避翻倍，封顶 30s
}

inline void Connector::cancelRetry() {
    if (retryCanceled_) {
        // 同时置位标记并向 TimerQueue 请求取消：既清掉未到期定时器，也防住已取入当前到期批次的回调
        *retryCanceled_ = true;
        loop_->cancel(retryTimerId_);
        retryCanceled_.reset();
        retryTimerId_ = TimerId();
    }
}

} // namespace netlib

#endif // NETLIB_CONNECTOR_H
