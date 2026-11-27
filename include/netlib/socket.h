#ifndef NETLIB_SOCKET_H
#define NETLIB_SOCKET_H

#include <cerrno>
#include <memory>
#include <string>
#include <system_error>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/tcp.h>

#include "netlib/noncopyable.h"
#include "netlib/log.h"
#include "netlib/inetAddress.h"

namespace netlib {

class Socket : private Noncopyable {
    /*
    ** Socket fd 的 RAII 独占封装类，负责底层 socket 系统调用与常用选项配置
    ** 构造即接管有效 fd，析构自动 close，禁止拷贝以避免重复关闭
    ** 配合 InetAddress，为 Acceptor、Connector 与 TcpConnection 提供底层支撑
    */
public:
    explicit Socket(int sockfd) : sockfd_(sockfd) {
        NETLIB_ASSERT(sockfd_ >= 0);
    }
    ~Socket() {
        ::close(sockfd_); // 唯一出口：销毁对象时释放内核 fd
    }

    int fd() const { return sockfd_; }
    // 安全接管裸 fd 并包装为 unique_ptr；即使分配 Socket 内存失败也会兜底关闭 fd。
    static std::unique_ptr<Socket> adopt(int sockfd) {
        NETLIB_ASSERT(sockfd >= 0);
        try {
            return std::make_unique<Socket>(sockfd); // 接管成功后由返回对象负责释放
        } catch (...) {
            // 捕获 make_unique 可能的内存分配异常（bad_alloc），防止裸 fd 泄漏
            ::close(sockfd);
            throw;
        }
    }

    // 服务端监听流程：绑定本机地址并开启内核监听队列，失败时直接 FATAL 终止
    void bindAddress(const InetAddress &localaddr);
    void listen();

    // 接收一条新连接并填入对端地址（peeraddr 必须非空）；成功返回带 NONBLOCK/CLOEXEC 的新 fd 并交由调用方接管，失败返回 -1 且保留 errno。
    int accept(InetAddress *peeraddr);
    // 半关闭连接写端（发送 FIN），保留读端继续接收对端数据
    void shutdownWrite();

    // 查询 socket 待处理错误、两端地址及检测 TCP 自连接（地址查询失败抛 system_error）
    static int getSocketError(int sockfd);
    static sockaddr_in getLocalAddr(int sockfd);
    static sockaddr_in getPeerAddr(int sockfd);
    static bool isSelfConnect(int sockfd);

    // 设置常用 TCP/Socket 选项（失败仅记日志并保留 errno，不抛异常）
    void setTcpNoDelay(bool on);
    void setReuseAddr(bool on);
    void setReusePort(bool on);
    void setKeepAlive(bool on);

private:
    // 统一封装 bool 型 setsockopt 调用与错误日志输出
    void setSocketOption(int level, int option, bool on, const char* optionName);

private:
    const int sockfd_; // 独占持有的内核 socket 文件描述符
};

inline void Socket::bindAddress(const InetAddress &localaddr) {
    const int ret = ::bind(sockfd_, reinterpret_cast<const sockaddr*>(&localaddr.addr()),
                           sizeof(localaddr.addr()));
    if (ret < 0) {
        const int savedErrno = errno;
        NETLIB_LOG_FATAL << "bind fd=" << sockfd_ << " errno=" << savedErrno;
    }
}

inline void Socket::listen() {
    const int ret = ::listen(sockfd_, 1024);
    if (ret < 0) {
        const int savedErrno = errno;
        NETLIB_LOG_FATAL << "listen fd=" << sockfd_ << " errno=" << savedErrno;
    }
}

inline int Socket::accept(InetAddress *peeraddr) {
    NETLIB_ASSERT(peeraddr != nullptr);
    sockaddr_in addr{};
    socklen_t len = sizeof addr;
    // 获取新连接 fd，一步设置非阻塞与 exec 自动关闭
    const int connfd = ::accept4(sockfd_, reinterpret_cast<sockaddr*>(&addr), &len,
                                  SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (connfd >= 0) {
        peeraddr->setSockAddrInet(addr); // 填入客户端地址信息
    }
    return connfd; // 将新连接 fd 所有权移交给调用方（如 Acceptor）
}

inline void Socket::shutdownWrite() {
    if (::shutdown(sockfd_, SHUT_WR) < 0) {
        const int savedErrno = errno;
        NETLIB_LOG_ERROR << "shutdownWrite fd=" << sockfd_ << " errno=" << savedErrno;
    }
}

inline int Socket::getSocketError(int sockfd) {
    int optval = 0;
    socklen_t optlen = static_cast<socklen_t>(sizeof optval);
    // 读取并清除内核记录在 socket 上的异步错误码（常用于非阻塞 connect 验真）
    if (::getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &optval, &optlen) < 0)
        return errno; // getsockopt 自身失败，返回系统调用 errno
    else
        return optval; // 查询成功，返回 socket 上的待处理错误（0 表示无错）
}

inline sockaddr_in Socket::getLocalAddr(int sockfd) {
    sockaddr_in local{};
    socklen_t addrlen = static_cast<socklen_t>(sizeof local);
    if (::getsockname(sockfd, reinterpret_cast<sockaddr*>(&local), &addrlen) < 0) {
        const int savedErrno = errno;
        throw std::system_error(savedErrno, std::generic_category(),
                                "getsockname fd=" + std::to_string(sockfd));
    }
    return local;
}

inline sockaddr_in Socket::getPeerAddr(int sockfd) {
    sockaddr_in peer{};
    socklen_t addrlen = static_cast<socklen_t>(sizeof peer);
    if (::getpeername(sockfd, reinterpret_cast<sockaddr*>(&peer), &addrlen) < 0) {
        const int savedErrno = errno;
        throw std::system_error(savedErrno, std::generic_category(),
                                "getpeername fd=" + std::to_string(sockfd));
    }
    return peer;
}

inline bool Socket::isSelfConnect(int sockfd) {
    // 分别查出本端与对端地址，判断是否撞上“客户端随机源端口恰好等于本机未监听目标端口”的自连接
    const sockaddr_in local = getLocalAddr(sockfd);
    const sockaddr_in peer = getPeerAddr(sockfd);
    return local.sin_family == AF_INET && peer.sin_family == AF_INET
        && local.sin_port == peer.sin_port && local.sin_addr.s_addr == peer.sin_addr.s_addr;
}

inline void Socket::setTcpNoDelay(bool on) {
    setSocketOption(IPPROTO_TCP, TCP_NODELAY, on, "TCP_NODELAY");
}

inline void Socket::setReuseAddr(bool on) {
    setSocketOption(SOL_SOCKET, SO_REUSEADDR, on, "SO_REUSEADDR");
}

inline void Socket::setReusePort(bool on) {
    setSocketOption(SOL_SOCKET, SO_REUSEPORT, on, "SO_REUSEPORT");
}

inline void Socket::setKeepAlive(bool on) {
    setSocketOption(SOL_SOCKET, SO_KEEPALIVE, on, "SO_KEEPALIVE");
}

inline void Socket::setSocketOption(int level, int option, bool on, const char* optionName) {
    const int optval = on ? 1 : 0;
    if (::setsockopt(sockfd_, level, option, &optval, sizeof optval) < 0) {
        const int savedErrno = errno;
        NETLIB_LOG_ERROR << "setsockopt fd=" << sockfd_ << " option=" << optionName
                         << " errno=" << savedErrno;
    }
}

} // namespace netlib

#endif // NETLIB_SOCKET_H
