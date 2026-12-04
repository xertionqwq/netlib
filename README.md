# netlib

netlib 是一个面向 Linux 的 C++17 header-only 网络库，通过对照 muduo 学习并实现 Reactor 网络编程。项目使用 C++ 标准库与 Linux/POSIX 接口，无第三方库依赖。

当前已形成 TCP 客户端和服务端的最小实现，并提供持续回声示例、自动回归脚本及 CMake 安装导出。定时器已接入 EventLoop。Fiber 和 Scheduler 仍为学习原型，模块状态与后续路线见 [项目进度](doc/progress.md)。

## 当前能力

- **事件循环**：基于 epoll 的 LT 事件通知，由 Channel 分发回调；通过任务队列与 eventfd 支持跨线程提交任务。
- **定时任务**：EventLoop 通过 timerfd 调度单次和重复任务，支持绝对时间、延迟执行及通过 TimerId 取消。回调在所属 loop 线程执行。
- **线程模型**：每个线程一个 EventLoop，主循环接收连接，工作循环按轮询分配连接；零工作线程时由主循环处理 I/O。
- **TCP 与缓冲**：IPv4 非阻塞 socket、连接生命周期管理、Buffer 读写缓冲、跨线程发送、半关闭及对端 EOF 后排空已有输出。
- **TCP 客户端**：`TcpClient` 通过 `Connector` 非阻塞拨号并接管连接，支持跨线程连接控制、半关闭及可选的断线重连。可通过 `connection()` 取得当前连接并收发数据。
- **排空写停滞超时**：`TcpServer` 和 `TcpClient` 可通过 `setWriteDrainTimeout(seconds)` 为新连接配置，`TcpConnection` 也可单独配置。默认 `0.0` 表示禁用。关闭期间有积压且持续无写进展时，超时触发强制关闭。接口约定见 [设计文档](doc/design.md)。
- **异步停机**：`TcpServer::stop(cb)` 停接后等待存量连接关闭，默认执行 `shutdown()` 排空输出，也可预先设置 `setConnectionStopCallback()` 由协议收尾。`stop(seconds, cb)` 支持设置总等待期限，`0.0` 直接强关。连接移表归零后在 baseLoop 执行 `cb`。
- **HTTP 协议组件**：`netlib::http::HttpContext` 从 `Buffer` 增量解析 HTTP/1.0 和 HTTP/1.1 请求并写入 `HttpRequest`（支持定长二进制消息体和流水线边界保留）；`HttpResponse` 支持多行同名响应头、定长序列化及 `HEAD`/`204`/`304` 边界处理。详见 [HTTP 实现约定](doc/design.md#http)。
- **HTTP 服务端**：`netlib::http::HttpServer` 将请求解析和响应序列化接入 TCP 服务端，支持精确路由、Keep-Alive、流水线请求与异步停机。详见 [HttpServer 约定](doc/design.md#httpserver)。
- **基础设施**：同步流式日志、日志级别过滤、时间戳与项目断言；CMake target 传递 C++17 和线程依赖。

公共头文件位于 [include/netlib/](include/netlib/)，正式示例位于 [examples/](examples/)，测试位于 [tests/](tests/)。线程归属、回调和对象生命周期约定见 [设计文档](doc/design.md)。

## 项目目录

核心实现按头文件组织，均位于 include/netlib/。以下列出整体目录与模块职责，测试源码和学习笔记按目录概括，省略构建产物。

```text
netlib/
├── CMakeLists.txt                 # 构建入口、测试登记与安装导出
├── include/netlib/                # header-only 公共头文件
│   ├── tcpServer.h               # 服务端接入分发与连接管理
│   ├── tcpClient.h               # 客户端连接管理、半关闭与重连
│   ├── acceptor.h                # 监听 socket 与新连接接收
│   ├── connector.h               # 客户端非阻塞拨号与退避重试
│   ├── tcpConnection.h           # 连接状态、缓冲收发与关闭
│   ├── Callbacks.h               # 连接与消息等回调类型别名
│   ├── buffer.h                  # 输入/输出缓冲与 fd 读写
│   ├── socket.h                  # socket 资源与系统调用封装
│   ├── inetAddress.h             # IPv4 地址封装
│   ├── eventloop.h               # 事件循环、跨线程投递与定时接口
│   ├── timer.h                   # 定时回调、到期点与重复间隔
│   ├── timerId.h                 # 用于取消定时任务的标识
│   ├── timerQueue.h              # 基于 timerfd 的定时队列
│   ├── channel.h                 # fd 事件关注与回调分发
│   ├── poller.h                  # I/O 多路复用抽象接口
│   ├── epollpoller.h             # epoll 后端
│   ├── defaultPoller.h           # 默认 Poller 工厂
│   ├── eventloopthread.h         # 单个工作循环的启动与回收
│   ├── eventloopthreadpool.h     # 工作循环管理与轮询分配
│   ├── thread.h                  # 线程封装
│   ├── currentThread.h           # 当前线程信息
│   ├── log.h                     # 同步流式日志与项目断言
│   ├── timestamp.h               # 时间戳与时间格式化
│   ├── noncopyable.h             # 禁止拷贝的辅助基类
│   ├── fiber.h                   # 协程学习原型
│   ├── scheduler.h               # 协程调度学习原型
│   └── http/
│       ├── detail/headerFields.h # HTTP 头字段校验与大小写无关比较工具
│       ├── httpContext.h         # HTTP 请求增量解析状态机
│       ├── httpRequest.h         # HTTP 请求值类型与头字段处理
│       ├── httpResponse.h        # HTTP/1.1 响应值类型与报文序列化
│       └── httpServer.h          # HTTP/1.1 服务端、路由与连接策略
├── examples/
│   ├── http_server.cpp           # HTTP/1.1 演示服务端入口
│   ├── http_server.h             # 演示路由、命令行参数与信号停机
│   ├── echo_server.cpp           # 回声服务器入口
│   ├── echo_server.h             # 回声服务器配置与回显回调
│   ├── echo_client.cpp           # 单连接终端与流式回声客户端入口
│   ├── echo_client.h             # 输入背压、原样回显与信号退出
│   ├── pingpong_client.cpp       # 多连接字节流乒乓客户端入口
│   ├── pingpong_client.h         # 乒乓会话、线程池调度与吞吐统计
│   └── signal_stop.h             # 示例共用的 signalfd 信号退出与参数解析
├── tests/
│   ├── test_*.cpp                # 模块专项、辅助翻译单元与进程回归
│   ├── http/                     # HTTP 模块专项与辅助翻译单元
│   ├── support/netlib/defaultPoller.h  # EventLoop 测试的故障注入后端
│   └── install_consumer/         # 独立使用方安装与链接验证
├── scripts/
│   ├── test.sh                   # 日常构建与回归入口
│   └── test_install.sh           # 安装布局、迁移与使用方验证
├── cmake/
│   └── netlibConfig.cmake.in     # 安装包配置模板
├── doc/
│   ├── progress.md               # 项目状态、路线与待办
│   ├── design.md                 # 接口、线程与生命周期契约
│   ├── testing.md                # 测试入口与覆盖边界
│   ├── install.md                # 安装与外部项目接入
│   ├── benchmark-plan.md         # 压测流程、结果与统计边界
│   └── learning-log/             # muduo、协程与调度学习笔记
├── README.md                     # 项目介绍与快速入口
├── AGENTS.md                     # 通用协作与代码约定
└── CLAUDE.md                     # 读取通用约定的入口
```

## 快速运行 HTTP 示例

在仓库根目录构建并启动示例。

```sh
cmake -S . -B build/http-demo -DCMAKE_BUILD_TYPE=Release \
    -DNETLIB_BUILD_EXAMPLES=ON -DNETLIB_BUILD_TESTS=OFF
cmake --build build/http-demo --target http_server -j 4
./build/http-demo/http_server --port 8080 --threads 3 --stop-timeout 0.5
```

看到 `READY 0.0.0.0:8080` 后，在浏览器打开 `http://127.0.0.1:8080/`，或从另一个终端发起请求。

```sh
curl -I http://127.0.0.1:8080/
curl -i http://127.0.0.1:8080/health
curl -i -H 'If-None-Match: W/"netlib-demo-v1"' http://127.0.0.1:8080/cache
printf 'a\000b' | curl -H 'Content-Type: application/octet-stream' --data-binary @- 'http://127.0.0.1:8080/echo?q=demo' > echo.bin
wrk -t2 -c64 -d10s http://127.0.0.1:8080/ping
```

`/ping` 返回固定的 `pong`，`/cookie` 发出两条 `Set-Cookie` 并在刷新时回显浏览器提交的 Cookie。端口、工作线程和停机等待上限分别默认 `8080`、`3`、`0.5` 秒。`--port 0` 由系统分配端口，连接时使用 READY 公布的实际端口。`--threads 0` 使用主循环，`--help` 查看用法。

首次 `SIGINT` 或 `SIGTERM` 关闭监听，并在 `--stop-timeout` 期限内排空待发响应。到期、再次收到信号或超时为 `0` 时强制清理。程序清理后输出 `STOPPED`。 [示例入口](examples/http_server.cpp) · [路由实现](examples/http_server.h)

## 快速运行回声服务器

需要 Linux、支持 C++17 的编译器和 CMake 3.14 或更新版本。以下命令从仓库根目录执行，只构建示例：

```sh
cmake -S . -B build/quickstart \
    -DCMAKE_BUILD_TYPE=Debug \
    -DNETLIB_BUILD_EXAMPLES=ON \
    -DNETLIB_BUILD_TESTS=OFF
cmake --build build/quickstart --target echo_server echo_client pingpong_client -j 2
./build/quickstart/echo_server --port 12300 --threads 1
```

看到 `READY 0.0.0.0:12300` 后，可在另一个终端用配套的 `pingpong_client` 发起多连接字节流乒乓测试，或用 `nc` 交互连接：

```sh
./build/quickstart/pingpong_client --host 127.0.0.1 --port 12300 --threads 1 --connections 4 --block-size 1024 --duration 2
nc 127.0.0.1 12300
```

输入文本并换行，服务器会持续回显收到的字节。中文验证也使用 nc 或普通 TCP 客户端；Telnet 的控制字符与协议处理可能改变发送内容。

第一次按 Ctrl+C 或发送 `SIGTERM` 时，服务端关闭监听端口，并在 `--stop-timeout` 期限内排空已缓冲的回声。存量连接全部断开，或到期强关剩余连接后，程序输出 `STOPPED` 并退出。等待期间再次发送 `SIGINT` 或 `SIGTERM` 会立即进入强制清理。

可用参数：

- `--port N`：监听端口，默认 12300；传入 0 由系统分配临时端口，实际地址在 READY 中输出。
- `--threads N`：工作线程数，默认 3；传入 0 使用主循环处理 I/O。
- `--stop-timeout seconds`：首次信号后的停机等待上限，默认 `0.5` 秒。接受定时器可表示的非负有限秒数，`0` 直接强关。
- `--help`：查看帮助。

示例入口见 [echo_server.cpp](examples/echo_server.cpp)，回声回调见 [echo_server.h](examples/echo_server.h)，共用信号处理见 [signal_stop.h](examples/signal_stop.h)。示例在入口设置 WARN 日志级别，日志写入 stderr，READY/STOPPED 写入 stdout。

## 交互与流式回声客户端

回声服务器就绪后，用配套的 `echo_client` 交互输入，或将管道和文件的字节原样发送并接收。

```sh
./build/quickstart/echo_client --host 127.0.0.1 --port 12300
printf '中文回声\n' | ./build/quickstart/echo_client
./build/quickstart/echo_client < input.bin > echo.bin
```

客户端默认连接 `127.0.0.1:12300`。标准输出只写回显数据，日志和错误输出到 stderr。终端按 Ctrl+D 或管道和文件读到 EOF 时，客户端关闭 TCP 写端，继续接收回显直到对端关闭。输入按块读取，待上一块写完才继续。普通文件与 `/dev/null` 走分块读取回退。

`--retry` 在连接断开后继续转发尚未读取的输入，默认关闭。首次 `SIGINT` 或 `SIGTERM` 停止读取输入，并在 `--stop-timeout` 期限内等待回显收尾，默认 `0.5` 秒。到期、再次收到信号或超时设为 `0` 时强制关闭。标准输出使用同步写入，目的端阻塞时事件循环也会等待。

## 调度定时任务

`runAt()` 接收绝对 `Timestamp`，`runAfter()` 和 `runEvery()` 接收以秒为单位的 `double`。下面的独立程序在所属 loop 中运行重复任务，随后取消任务并退出。

```cpp
#include <cstdio>
#include "netlib/eventloop.h"

int main() {
    netlib::EventLoop loop;
    const auto tick = loop.runEvery(0.5, [] { std::puts("tick"); });

    loop.runAfter(2.25, [&loop, tick] {
        loop.cancel(tick);
        loop.quit();
    });

    loop.loop();
}
```

已有运行中的 EventLoop 时，可以直接向它提交任务。需要取消时保存返回的 `TimerId`，交回同一个 loop。EventLoop 管理内部队列，调用方负责保证回调捕获对象的有效期。线程与取消约定见 [设计文档](doc/design.md)。

## 安装与接入

安装内容为公共头文件和 CMake 包配置。以下命令安装到仓库的 `build/prefix/`，无需系统目录写入权限：

```sh
cmake -S . -B build/install \
    -DNETLIB_BUILD_TESTS=OFF \
    -DNETLIB_BUILD_EXAMPLES=OFF \
    -DCMAKE_INSTALL_PREFIX="$PWD/build/prefix"
cmake --build build/install --target install
```

独立项目通过 `CMAKE_PREFIX_PATH` 指定该安装前缀，并在自己的 CMakeLists.txt 中使用：

```cmake
cmake_minimum_required(VERSION 3.14)
project(my_app LANGUAGES CXX)

find_package(netlib CONFIG REQUIRED)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE netlib::netlib)
```

`netlib::netlib` 传递头文件路径、C++17 要求与线程依赖。完整使用方示例、安装目录迁移和 `add_subdirectory` 接入方式见 [安装文档](doc/install.md)。

## 构建与验证

仓库提供两个 Bash 脚本：

```sh
scripts/test.sh -j 2
scripts/test_install.sh -j 2
```

前者构建 Debug 测试与示例并运行 CTest，包含已有 NDEBUG 专项及正式回声程序子进程测试；后者验证安装前缀迁移和独立使用方的 Debug/Release 构建运行。

测试覆盖真实网络收发、缓冲与关闭、并发生命周期、错误路径及多翻译单元链接。定向运行、脚本选项和失败现场见 [测试文档](doc/testing.md)；现有 Release 验证范围不包含协程原型的完整回归。

## 压测记录

已在 2 vCPU / 2 GiB 云服务器上完成两轮压测，使用 Release 构建、WARN 日志及 5 B 长连接 ping-pong：3 Mbps 公网配置约 6.2k QPS，50 Mbps 配置约 29k QPS；客户端与服务端同机的回环测试约 70k–105k QPS。

这些数值反映当时的配置、客户端和网络路径；回环客户端与服务端共享两核，尚未测得独立服务端极限。测试配置、错误与延迟、统计边界及仓库外产物说明见 [压测计划与结果](doc/benchmark-plan.md)。

## 当前边界

- 网络层目前支持 IPv4，默认事件后端为 epoll。连接空闲超时和协议心跳由上层协议或应用负责。
- TcpServer 在主循环所属线程同步析构并回收工作线程。业务层可使用 `stop()` 及单连接停机回调组织优雅下线。线程与生命周期约定见 [设计文档](doc/design.md)。
- `TcpClient::disconnect()` 排空后关闭写端，继续读取对端数据。`TcpClient::stop()` 只停止拨号和重连。客户端在所属循环线程同步析构。 [客户端生命周期](doc/design.md#tcpclient)
- 协程与调度相关代码保留为学习原型，工程化审查及与网络层的整合尚未完成。

更多待办与暂缓事项见 [项目进度](doc/progress.md)。

## 文档导航

| 文档 | 内容 |
|---|---|
| [项目进度](doc/progress.md) | 模块成熟度、路线与已知限制 |
| [设计文档](doc/design.md) | 接口、线程归属与生命周期契约 |
| [安装与接入](doc/install.md) | CMake 安装、包查找与源码接入 |
| [构建与测试](doc/testing.md) | 回归入口、覆盖边界与问题排查 |
| [压测记录](doc/benchmark-plan.md) | 公网及回环测试配置、结果与分析 |
| [学习笔记](doc/learning-log/) | muduo 回顾、协程与调度原理记录 |
