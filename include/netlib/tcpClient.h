#ifndef NETLIB_TCPCLIENT_H
#define NETLIB_TCPCLIENT_H

#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <unistd.h>

#include "netlib/Callbacks.h"
#include "netlib/connector.h"
#include "netlib/eventloop.h"
#include "netlib/inetAddress.h"
#include "netlib/log.h"
#include "netlib/noncopyable.h"
#include "netlib/socket.h"
#include "netlib/tcpConnection.h"

namespace netlib {

class TcpClient : private Noncopyable {
    /*
    ** 客户端单连接总管家：对外提供拨号、半关闭断开与断线重连入口，串联底层拨号与业务连接生命周期
    ** 拨号期委托内部 Connector 异步探路并接管拨通的 sockfd，建立期包装为 TcpConnection 挂上所属 EventLoop 收发数据
    ** 须在所属 loop 线程构造、并在事件分发之外析构；loop 必须比 TcpClient 活得更久
    */
public:
    // 在所属 loop 线程构造并绑定 Connector 接管回调；析构时同步停掉在途拨号并摘除存量连接
    TcpClient(EventLoop* loop, const InetAddress& serverAddr, const std::string& nameArg);
    ~TcpClient();

    // 客户端基础信息与当前活动连接查询系列（connection() 加锁返回副本，支持跨线程安全拿连接发数据）
    EventLoop* getLoop() const { return loop_; }
    const std::string& name() const { return name_; }
    TcpConnectionPtr connection() const;

    // 断线自动重连配置系列（默认关闭；开启后已建立的连接若被动断开且意愿仍在，会自动重新拨号，支持跨线程）
    bool retry() const { return retry_.load(); }
    void enableRetry() { retry_.store(true); }

    // 业务回调与写排空超时配置系列（须在首次 connect() 前串行配置，或之后在所属 loop 线程内配置）
    void setConnectionCallback(ConnectionCallback cb);
    void setMessageCallback(MessageCallback cb);
    void setWriteCompleteCallback(WriteCompleteCallback cb);
    void setWriteDrainTimeout(double seconds);

    // 连接启停控制系列：均支持跨线程调用（调用期间须保证客户端与 loop 存活）
    // connect 发起拨号；disconnect 停拨并对存量连接走 shutdown 半关闭；stop 仅停拨号与重连、保留存量连接收发
    void connect();
    void disconnect();
    void stop();

private:
    void assertConfigurable() const;                                                    // 校验首次拨号后只能在所属 loop 线程改配置
    void connectInLoop();                                                               // 在所属 loop 线程串行处理拨号请求与旧连接收尾等待
    void startConnector();                                                              // 按是否交接过连接选择 start 或 restart 启动拨号（持 mutex_ 调用）
    void newConnection(int sockfd);                                                     // 接管 Connector 交出的 sockfd，装配并上线 TcpConnection
    void handleEstablishFailure(int sockfd, TcpConnectionPtr conn, const char* error);  // 连接装配或上线抛异常时回滚状态、释放资源并按需重拨
    void removeConnection(const TcpConnectionPtr& conn);                                // 连接彻底关闭后移出当前记录、排队销毁并按需触发重连

private:
    EventLoop* const loop_;                            // 所属事件循环（借用指针，不负责释放）
    const std::string name_;                           // 客户端名称前缀（用于拼接每代 TcpConnection 的唯一名字）
    const ConnectorPtr connector_;                     // 底层专职拨号器（用 shared_ptr 承载，满足其异步保活契约）
    const std::shared_ptr<std::atomic_bool> alive_;    // 客户端存活令牌（供跨线程排队任务与旧连接回调感知客户端已析构）
    std::atomic_bool connectRequested_{false};         // 是否调用过 connect()（用于约束回调配置的线程安全边界）
    std::atomic_bool connect_{false};                  // 当前连接意愿总开关（connect 置 true，disconnect/stop/析构置 false）
    std::atomic_bool retry_{false};                    // 已建立连接意外断开后是否自动重连

    // 以下回调与拨号计数仅在首次拨号前或所属 loop_ 线程内读写
    ConnectionCallback connectionCallback_;            // 连接上线/下线用户回调
    MessageCallback messageCallback_;                  // 收到数据时的用户回调（未设置时默认丢弃缓冲防积压）
    WriteCompleteCallback writeCompleteCallback_;      // 发送缓冲排空时的用户回调
    double writeDrainTimeout_ = 0.0;                   // 半关闭期间写停滞兜底超时秒数（0.0 表示禁用）
    std::size_t nextConnId_ = 1;                       // 客户端内递增连接代数序号（重连后会生成 #2、#3...）
    bool connectorHandedOff_ = false;                  // Connector 是否已成功交出过 fd（决定下次拨号走 start 还是 restart）

    // 互斥锁：保护当前活动连接指针以及跨线程启停/重连的待决状态，支持外部线程随时调 connection()/disconnect()
    mutable std::mutex mutex_;
    TcpConnectionPtr connection_;                      // 当前正在服役的连接（与外部调用者及底层事件回调共享生命周期）
    bool disconnectPending_ = false;                   // 已请求 disconnect() 但存量连接尚未彻底走完关闭流程
    bool reconnectPending_ = false;                    // 旧连接正在关闭收尾期间，用户又显式调了 connect() 预约重拨
};

inline TcpClient::TcpClient(EventLoop* loop, const InetAddress& serverAddr, const std::string& nameArg)
    : loop_(checkLoopInThread(loop)),
      name_(nameArg),
      connector_(std::make_shared<Connector>(loop_, serverAddr)),
      alive_(std::make_shared<std::atomic_bool>(true)) {
    const std::weak_ptr<std::atomic_bool> weak = alive_;
    // 向 Connector 注册拨通后的 fd 移交回调，通过弱引用存活令牌守卫 this 指针
    connector_->setNewConnectionCallback([this, weak](int sockfd) {
        auto alive = weak.lock();
        if (alive && alive->load())
            // 1. 客户端仍存活：正式接管这颗健康 sockfd 并装配 TcpConnection
            newConnection(sockfd);
        else
            // 2. 客户端已进入或完成析构：无人接管，当场关闭刚拨通的裸 sockfd 防泄漏
            ::close(sockfd);
    });
}

inline TcpClient::~TcpClient() {
    loop_->assertInLoopThread();
    // 先置死存活令牌并关闭拨号意愿，使待办队列中尚未执行的跨线程 connect 任务自动失效
    alive_->store(false);
    connect_.store(false);
    // 析构后外层可能紧接着销毁 EventLoop，必须当场同步取消退避定时器并关掉在途拨号 fd
    connector_->stopSynchronously();

    // 锁内移出当前活动连接的所有权，锁外执行清理以避免持锁触发用户下线回调导致死锁
    TcpConnectionPtr conn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        conn = std::move(connection_);
    }
    if (conn) {
        // 清空关闭回调避免重入已析构的 TcpClient，随后同步从 Poller 摘除该连接的 Channel；
        // 若外部不再持有 conn 副本，其内部 Socket 随 conn 离开作用域自动 close(fd)
        conn->setCloseCallback({});
        conn->connectDestroyed();
    }
}

inline TcpConnectionPtr TcpClient::connection() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return connection_;
}

inline void TcpClient::assertConfigurable() const {
    NETLIB_ASSERT(!connectRequested_.load() || loop_->isInLoopTread());
}

inline void TcpClient::setConnectionCallback(ConnectionCallback cb) {
    assertConfigurable();
    connectionCallback_ = std::move(cb);
}

inline void TcpClient::setMessageCallback(MessageCallback cb) {
    assertConfigurable();
    messageCallback_ = std::move(cb);
}

inline void TcpClient::setWriteCompleteCallback(WriteCompleteCallback cb) {
    assertConfigurable();
    writeCompleteCallback_ = std::move(cb);
}

inline void TcpClient::setWriteDrainTimeout(double seconds) {
    assertConfigurable();
    if (seconds < 0.0)
        throw std::invalid_argument("Write drain timeout must be nonnegative");
    writeDrainTimeout_ = seconds;
    // 若已在所属 loop 线程且当前存在活动连接，顺带把新超时同步给正在服役的连接
    if (loop_->isInLoopTread()) {
        if (auto conn = connection())
            conn->setWriteDrainTimeout(seconds);
    }
}

inline void TcpClient::connect() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connectRequested_.store(true);
        connect_.store(true);
    }
    // 借存活令牌保护跨线程投递，防止排队期间 TcpClient 提前析构造成悬空调用
    const std::weak_ptr<std::atomic_bool> weak = alive_;
    loop_->runInLoop([this, weak] {
        auto alive = weak.lock();
        if (alive && alive->load())
            connectInLoop();
    });
}

inline void TcpClient::disconnect() {
    TcpConnectionPtr conn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connect_.store(false);
        reconnectPending_ = false;
        connector_->stop(); // 异步停掉可能还在路上的拨号或退避重拨
        conn = connection_;
        disconnectPending_ = static_cast<bool>(conn);
    }
    // 在锁外对存量连接发起优雅半关闭（排空输出缓冲后发 FIN，仍保留读端收完对端回包）
    if (conn)
        conn->shutdown();
}

inline void TcpClient::stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    connect_.store(false);
    reconnectPending_ = false;
    // 仅掐断未完成的拨号与后续重连，不动已经建立好的存量连接
    connector_->stop();
}

inline void TcpClient::connectInLoop() {
    loop_->assertInLoopThread();
    std::lock_guard<std::mutex> lock(mutex_);
    // 1. 排队期间已被 disconnect() 或 stop() 撤回连接意愿，直接放弃
    if (!connect_)
        return;
    // 2. 手里仍有存量连接：若它正常工作则沿用不重拨；若正在走半关闭收尾，则挂上预约标记等它彻底移除后再拨
    if (connection_) {
        if (disconnectPending_ || !connection_->connected())
            reconnectPending_ = true;
        return;
    }
    // 3. 当前无存量连接，立即启动底层 Connector 拨号
    startConnector();
}

inline void TcpClient::startConnector() {
    if (connectorHandedOff_) {
        // 之前已经拨通移交过连接，Connector 停留在 kConnected，必须调 restart() 复位状态机并重置退避间隔
        connectorHandedOff_ = false;
        connector_->restart();
    } else {
        // 首次发起或此前从未交出过连接，直接走常规 start()
        connector_->start();
    }
}

inline void TcpClient::newConnection(int sockfd) {
    loop_->assertInLoopThread();
    // 一旦进入本回调，说明 Connector 已置为 kConnected 并交出 fd，立即记录交接标记供日后重拨判别
    connectorHandedOff_ = true;
    TcpConnectionPtr conn;
    try {
        // 第一时间用 Socket RAII 收编裸 sockfd：若下方提前退出或抛异常，栈展开会自动 close(sockfd)
        auto socket = Socket::adopt(sockfd);
        if (!alive_->load() || !connect_)
            return;

        const InetAddress peerAddr(Socket::getPeerAddr(sockfd));
        const InetAddress localAddr(Socket::getLocalAddr(sockfd));
        const std::string connName = name_ + ':' + peerAddr.toIpPort() + '#' + std::to_string(nextConnId_++);
        // 将 Socket 所有权正式移交给新建的 TcpConnection，此后底层 fd 由该连接独占托管
        conn = std::make_shared<TcpConnection>(loop_, connName, std::move(socket), localAddr, peerAddr);
        conn->setWriteDrainTimeout(writeDrainTimeout_);
        conn->setConnectionCallback(connectionCallback_);
        if (messageCallback_)
            // 1. 用户配置了消息回调：交由用户消费输入缓冲
            conn->setMessageCallback(messageCallback_);
        else
            // 2. 未配置消息回调：兜底清空可读字节，防止对端发来的数据把输入缓冲无限撑爆
            conn->setMessageCallback([](const TcpConnectionPtr&, Buffer* buf, Timestamp) { buf->retrieveAll(); });
        conn->setWriteCompleteCallback(writeCompleteCallback_);
        const std::weak_ptr<std::atomic_bool> weak = alive_;
        conn->setCloseCallback([this, weak](const TcpConnectionPtr& closed) {
            auto alive = weak.lock();
            if (alive && alive->load()) {
                // 1. 客户端仍存活：从客户端摘除连接记录并按需决定是否重拨
                removeConnection(closed);
            } else {
                // 2. 客户端已先行析构（外部保留了连接引用）：直接排队完成连接自身的 Channel 注销收尾
                closed->getLoop()->queueInLoop([closed] { closed->connectDestroyed(); });
            }
        });

        {
            std::lock_guard<std::mutex> lock(mutex_);
            // 若装配期间外部线程刚调了 disconnect()/stop()，不再发布上线，退栈直接释放 conn 与 fd
            if (!connect_)
                return;
            NETLIB_ASSERT(!connection_);
            // 必须在 connectEstablished() 触发用户上线回调之前发布到 connection_，
            // 保证用户在上线回调内调用 client.connection() 能拿到当前连接
            connection_ = conn;
        }
        conn->connectEstablished();
    } catch (const std::exception& error) {
        // 捕获地址查询/epoll_ctl 注册抛出的 system_error、内存分配 bad_alloc 或用户上线回调异常；
        // 交由 handleEstablishFailure 撤回 connection_、摘除半成品 Channel 并释放连接与底层 fd
        handleEstablishFailure(sockfd, std::move(conn), error.what());
        return;
    } catch (...) {
        // 捕获非标准异常，执行同等连接回滚与资源回收，防止异常穿透 EventLoop
        handleEstablishFailure(sockfd, std::move(conn), "unknown error");
        return;
    }

    // 填补竞态窗口：若其他线程恰好在上方解锁后、connectEstablished() 将状态改为 kConnected 之前调了 disconnect()，
    // 当时那次 conn->shutdown() 会因状态尚在 kConnecting 而空转跳过，此处核查 disconnectPending_ 补发半关闭
    bool shouldShutdown;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shouldShutdown = connection_ == conn && disconnectPending_;
    }
    if (shouldShutdown)
        conn->shutdown();
}

inline void TcpClient::handleEstablishFailure(int sockfd, TcpConnectionPtr conn, const char* error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (conn && connection_ == conn) {
            // 撤回刚发布的故障连接记录，避免外部线程拿到半死连接
            connection_.reset();
            disconnectPending_ = false;
        }
    }
    if (conn) {
        // 屏蔽回调防止误发下线通知，同步摘除可能已挂入 Poller 的 Channel，并释放 conn 触发底层 Socket 关闭 fd
        conn->setConnectionCallback({});
        conn->setCloseCallback({});
        conn->connectDestroyed();
        conn.reset();
    }
    NETLIB_LOG_ERROR << "TcpClient::newConnection [" << name_ << "] fd=" << sockfd << ' ' << error;

    // 若连接意愿仍在且开启了自动重连（或已有手动重拨预约），立即重启 Connector 再试下一轮
    std::lock_guard<std::mutex> lock(mutex_);
    if (connectorHandedOff_ && !connection_ && connect_ && (retry_ || reconnectPending_)) {
        reconnectPending_ = false;
        startConnector();
    }
}

inline void TcpClient::removeConnection(const TcpConnectionPtr& conn) {
    loop_->assertInLoopThread();
    std::lock_guard<std::mutex> lock(mutex_);
    const bool current = connection_ == conn;
    if (current) {
        // 解除客户端对已关闭连接的持有，外部若无副本，连接将在下方排队任务执行完后彻底析构并关闭 fd
        connection_.reset();
        disconnectPending_ = false;
    }
    // 当前正处于该连接 Channel::handleEvent 的事件回调栈内，必须排队延后执行 connectDestroyed 自毁 Channel
    loop_->queueInLoop([conn] { conn->connectDestroyed(); });
    if (current) {
        // 连接彻底腾出位置后：只要连接意愿仍在，且开启了自动重连或此前挂有重拨预约，就重新发起拨号
        const bool shouldReconnect = std::exchange(reconnectPending_, false);
        if (connect_ && (retry_ || shouldReconnect))
            startConnector();
    }
}

} // namespace netlib

#endif // NETLIB_TCPCLIENT_H
