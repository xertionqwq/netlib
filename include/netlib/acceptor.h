#ifndef NETLIB_ACCEPTOR_H
#define NETLIB_ACCEPTOR_H

#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

#include "netlib/inetAddress.h"
#include "netlib/eventloop.h"
#include "netlib/noncopyable.h"
#include "netlib/socket.h"
#include "netlib/log.h"
#include "netlib/timerId.h"

namespace netlib{

class Acceptor : private Noncopyable{
    /*
    ** Socket owns listen fd, Channel watches incoming connections
    ** noncopyable
    */

public:
    // using alias
    // 调用回调时转交 fd 所有权，由回调负责接管和异常清理；地址引用仅在本次调用有效。
    // 回调执行期间不能销毁 Acceptor，loop 必须比 Acceptor 存活更久。
    using NewConnectionCallback = std::function<void(int sockfd, const InetAddress &)>;

    // 构造、配置、监听、查询和析构均在 loop 所属线程执行。
    Acceptor(EventLoop *loop, const InetAddress &listenAddr, bool reuseport = false);
    ~Acceptor();

    void setNewConnectionCallback(NewConnectionCallback cb) {
        loop_->assertInLoopThread();
        newConnectionCallback_ = std::move(cb);
    }

    // 重复调用直接返回；事件注册失败时保持未启动状态，可重试或销毁。
    void listen();
    bool listening() const {
        loop_->assertInLoopThread();
        return listening_;
    }
    // 返回内核实际绑定的地址，包含请求端口 0 时分配的临时端口。
    InetAddress listenAddress() const {
        loop_->assertInLoopThread();
        return InetAddress(Socket::getLocalAddr(acceptSocket_.fd()));
    }

    static int createNonblockingOrDie();
private:
    // 暂停连接的等待时间, 50ms
    static constexpr double kAcceptRetryDelaySeconds = 0.05;

    void handleRead();
    void pauseAccepting();
    void resumeAccepting();

    // variable
    EventLoop *loop_; // 借用指针，不负责释放
    Socket acceptSocket_;
    std::unique_ptr<Channel> acceptChannel_;      // 管理监听事件，fd 由 Socket 持有
    NewConnectionCallback newConnectionCallback_; // 连接建立时负责执行的回调
    bool listening_; // 监听和事件注册均已成功
    int idleFd_ = -1;
    bool acceptPaused_ = false;
    TimerId resumeTimerId_;
    std::shared_ptr<bool> resumeCanceled_;
};

/*
** 根据给出的地址端口创建监听fd
** 同时将监听 fd 和新连接创建回调封装为 channel 并放到 mainLoop 的 poller 进行事件分发
** 事件发生时创建连接 fd, 并将 fd 交给设置的连接回调
*/
inline Acceptor::Acceptor(EventLoop *loop, const InetAddress &listenAddr, bool reuseport)
    : loop_(checkLoopInThread(loop))
    , acceptSocket_(Acceptor::createNonblockingOrDie())
    , acceptChannel_(std::make_unique<Channel>(loop_, acceptSocket_.fd()))
    , listening_(false)
{
    // 设置地址复用选项并绑定，listen() 前不注册读事件。
    acceptSocket_.setReuseAddr(true);
    acceptSocket_.setReusePort(reuseport);
    acceptSocket_.bindAddress(listenAddr);

    // 设置读回调为新建连接 fd
    acceptChannel_->setReadCallback([this](Timestamp)
                                    { handleRead(); });

    idleFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (idleFd_ < 0) {
        const int savedErrno = errno;
        NETLIB_LOG_WARN << "Acceptor::Acceptor open /dev/null errno=" << savedErrno;
    }
}

inline Acceptor::~Acceptor() {
    loop_->assertInLoopThread();
    if (acceptPaused_) {
        *resumeCanceled_ = true;
        loop_->cancel(resumeTimerId_);
        acceptPaused_ = false;
    }
    acceptChannel_->disableAll();
    acceptChannel_->remove();
    if (idleFd_ >= 0)
        ::close(idleFd_);
}

// 开始监听
inline void Acceptor::listen() {
    loop_->assertInLoopThread();
    if (listening_)
        return;
    acceptSocket_.listen(); // 设置监听
    acceptChannel_->enableReading(); // 向 epoll 注册读事件
    listening_ = true;
}

inline int Acceptor::createNonblockingOrDie() {
    // 创建监听 fd
    const int sockfd = ::socket(AF_INET,
                          SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                          IPPROTO_TCP);
    if (sockfd < 0) {
        const int savedErrno = errno;
        NETLIB_LOG_FATAL << __FUNCTION__
                         << " listen socket create errno=" << savedErrno;
    }

    return sockfd;
}

// listenfd 有事件发生了, 即有新用户连接
inline void Acceptor::handleRead() {
    loop_->assertInLoopThread();
    InetAddress connAddr(0);
    // 根据监听 fd 创建连接 fd
    const int connfd = acceptSocket_.accept(&connAddr);
    const int savedErrno = errno;

    if (connfd >= 0) {
        if (idleFd_ < 0)
            idleFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        // 连接成功, 进入连接回调
        if (newConnectionCallback_) { // 有新连接回调，由回调负责 fd 的后续生命周期
            newConnectionCallback_(connfd, connAddr);
        } else {
            ::close(connfd);
        }
        return;
    }

    // 当前使用 LT 模式，EINTR 时可返回，下一轮继续处理仍就绪的监听事件。
    if (savedErrno == EAGAIN || savedErrno == EWOULDBLOCK || savedErrno == EINTR)
        return;

    NETLIB_LOG_ERROR << "Acceptor::handleRead accept fd=" << acceptSocket_.fd()
                     << " errno=" << savedErrno;
    if (savedErrno == EMFILE) { // 该进程的 fd 配额已用完
        NETLIB_LOG_ERROR << "Acceptor::handleRead socket fd limit reached"
                         << " fd=" << acceptSocket_.fd() << " errno=" << savedErrno;
        if (idleFd_ >= 0) {
            ::close(idleFd_);
            // 拿出新连接并且迅速断掉
            idleFd_ = ::accept4(acceptSocket_.fd(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            const int retryErrno = idleFd_ < 0 ? errno : 0;
            if (idleFd_ >= 0)
                ::close(idleFd_);
            // 重新占回坑位
            idleFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (retryErrno != EMFILE && retryErrno != ENFILE)
                return;
        }
        pauseAccepting();
    } else if (savedErrno == ENFILE) { // 整台机器的 fd 配额已用完
        pauseAccepting();
    }
}

// 暂停接受连接
inline void Acceptor::pauseAccepting() {
    if (acceptPaused_ || !listening_)
        return;

    resumeCanceled_ = std::make_shared<bool>(false);
    acceptPaused_ = true;
    try {
        acceptChannel_->disableReading();
        resumeTimerId_ = loop_->runAfter(kAcceptRetryDelaySeconds, [this, canceled = resumeCanceled_] {
            // TimerQueue 已取入本批的回调仍会执行，检查标记后再访问 Acceptor。
            if (!*canceled)
                resumeAccepting();
        });
    } catch (...) {
        resumeAccepting();
        throw;
    }
}

// 定时恢复(由 pause 完成)
inline void Acceptor::resumeAccepting() {
    loop_->assertInLoopThread();
    if (!acceptPaused_)
        return;

    acceptPaused_ = false;
    resumeTimerId_ = TimerId();
    resumeCanceled_.reset();
    if (idleFd_ < 0)
        idleFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (listening_ && !acceptChannel_->isReading())
        acceptChannel_->enableReading();
}

}; // netlib

#endif // NETLIB_ACCEPTOR_H
