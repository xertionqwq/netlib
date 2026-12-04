# 构建与测试

以下命令从仓库根目录执行，环境要求见 [安装说明](install.md)。脚本依赖 Bash、CMake/CTest 与常见 Linux 命令，通过自身位置定位源码；`--build-dir` 的相对路径基于调用目录。

## 日常回归

```sh
scripts/test.sh
scripts/test.sh -j 2 -R '^test_buffer(_ndebug)?$'
scripts/test.sh -B build/check -j 2 --timeout 30
scripts/test.sh --help
```

[test.sh](../scripts/test.sh) 配置 Debug，启用测试与示例，先构建再运行 CTest；默认目录为 `build/`。构建并行数取 `CMAKE_BUILD_PARALLEL_LEVEL`，未设置时为 4。

`-R` 按测试名称筛选，未匹配任何测试时返回失败。`--timeout` 设置 CTest 默认超时，默认 30 秒；用例自身的 `TIMEOUT` 属性优先。

已有 `_ndebug` 专项目标会在 Debug 主构建中定义 NDEBUG。当前回归不代表协程原型已通过 Release；模块状态与暂缓事项见 [progress.md](progress.md)。测试数量和名称以 CMake 与 `ctest -N` 为准。

## 手动构建与定向测试

```sh
cmake -S . -B build -DNETLIB_BUILD_TESTS=ON -DNETLIB_BUILD_EXAMPLES=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
(cd build && ctest --output-on-failure --timeout 30)
```

从已配置的 `build/` 目录运行下列命令。先列出测试，再按需选择；正式回声程序的子进程测试要求同时启用测试与示例构建。

```sh
cd build
ctest -N
ctest -R '^(test_channel|test_epollpoller|test_eventloop|test_eventloopthread|test_eventloopthreadpool)(_ndebug)?$' --output-on-failure
ctest -R '^test_thread$' --output-on-failure
ctest -R '^test_log(_ndebug)?$' --output-on-failure
ctest -R '^test_timer(queue)?(_ndebug)?$' --output-on-failure
ctest -R '^test_net$' --output-on-failure
ctest -R '^test_buffer(_ndebug)?$' --output-on-failure
ctest -R '^test_httprequest(_ndebug)?$' --output-on-failure
ctest -R '^test_httpcontext(_ndebug)?$' --output-on-failure
ctest -R '^test_httpresponse(_ndebug)?$' --output-on-failure
ctest -R '^test_httpserver(_ndebug)?$' --output-on-failure
ctest -R '^test_http_server_(support(_ndebug)?|process)$' --output-on-failure
ctest -R '^test_tcpconnection(_ndebug)?$' --output-on-failure
ctest -R '^test_tcpclient(_ndebug)?$' --output-on-failure
ctest -R '^test_tcpserver(_ndebug)?$' --output-on-failure
ctest -R '^test_echo_support(_ndebug)?$' --output-on-failure
ctest -R '^test_echo_process$' --output-on-failure
ctest -R '^test_echo_client_(support(_ndebug)?|process)$' --output-on-failure
ctest -R '^test_pingpong_support(_ndebug)?$' --output-on-failure
ctest -R '^test_pingpong_process$' --output-on-failure
ctest -R '^test_socket(_ndebug)?$' --output-on-failure
ctest -R '^test_connector(_ndebug)?$' --output-on-failure
ctest -R '^test_acceptor(_ndebug)?$' --output-on-failure
```

网络模块专项覆盖真实 I/O、生命周期与错误路径，适用时包含多翻译单元和 NDEBUG。EPollPoller 测试使用真实 epoll；EventLoop 独立测试使用 `tests/support/` 的 poll 后端进行故障注入，两者用途不同。

Timer 专项覆盖 Timestamp 的微秒存储、亚秒差值与加减、64 位格式化、当前时间，以及 Timer 的亚秒重启、单次失效和跨翻译单元序列号共享。[TimerQueue 专项](../tests/test_timerqueue.cpp) 使用真实 EventLoop 和 timerfd，验证单位换算、待入队取消、析构后处理待办、注册与读取失败，以及回调异常的传播、到期批次恢复和剩余任务唤醒。专项也覆盖 EventLoop 四个定时接口，以及 timerfd 和 eventfd 的 Channel 注册失败后清理。两组专项均包含 NDEBUG 版本。

Socket 专项使用真实回环 TCP 连接验证两端地址、自连接检测和 `getpeername` 错误上下文。Connector 专项验证真实回环拨号、fd 交接后立即注册新 Channel 收发、无回调时关闭，以及拒连后启动监听并重拨。故障注入补充同步拒连、独立 HUP、ERR 与写就绪同批、fd 耗尽、自连接、地址查询失败和硬错误。生命周期用例覆盖跨线程与同批事件内停止、重启、退避复位及到期批次内安全析构。两组均包含常规和 NDEBUG 多翻译单元测试。参见 [Socket 专项](../tests/test_socket.cpp) 和 [Connector 专项](../tests/test_connector.cpp)。

TcpClient 专项通过真实回环验证与 TcpServer 的二进制收发、跨线程发送、半关闭后读取回包及默认输入消费。重连用例覆盖晚启动服务端、被动断线、手动重拨、旧连接尚在半关闭时重拨及停止重连。其余用例以停止读取的 TCP 对端验证排空超时，用注册故障验证建立回滚，并覆盖在途拨号、退避和已连接时同步析构以及错误线程断言。专项包含常规和 NDEBUG 多翻译单元测试。见 [TcpClient 专项](../tests/test_tcpclient.cpp)。

HttpRequest 的常规和 NDEBUG 专项跨翻译单元验证构造、修改与读取。用例覆盖方法与版本映射、路径和查询串、二进制消息体、时间戳、头字段合法性与同名拼接，以及拷贝、移动、交换和复用。指针范围错误在子进程中验证 `SIGABRT`。见 [HttpRequest 专项](../tests/http/test_httprequest.cpp)。

HttpContext 的常规和 NDEBUG 专项跨翻译单元驱动存于 `std::any` 的解析状态。用例覆盖逐字节输入、跨分片 CRLF、请求行时间戳、定长二进制消息体、流水线请求、配置边界与复位。错误用例验证请求行和头部校验、消息定界、错误闩锁与空指针断言。见 [HttpContext 专项](../tests/http/test_httpcontext.cpp)。

HttpResponse 的常规和 NDEBUG 专项跨翻译单元验证响应构造与报文序列化。用例覆盖默认与自定义状态短语、覆盖与多行同名头、自引用覆盖安全、受管与非法头拦截、二进制消息体、`HEAD` 与 `1xx`/`204`/`304` 边界，以及非法状态码和空指针断言。见 [HttpResponse 专项](../tests/http/test_httpresponse.cpp)。

HttpServer 的常规和 NDEBUG 多翻译单元专项使用 `127.0.0.1:0` 绑定临时端口。用例覆盖路由、HEAD、404/405、长短连接、分片和流水线、400/500 容错，以及两工作线程的多客户端收发和带期限停机。 [HttpServer 专项](../tests/http/test_httpserver.cpp)

## HTTP 示例与验证范围

```sh
scripts/test.sh -R '^test_http_server_(support(_ndebug)?|process)$'
build/http_server --help
build/http_server --port 0 --threads 2 --stop-timeout 0.5
```

`test_http_server_support` 和 `test_http_server_support_ndebug` 检查命令行边界，并通过真实回环 TCP 验证首页和 HEAD、固定文本、JSON、带查询串的二进制回显、ETag 条件请求、多行 Cookie、204、404 和 405。信号用例保持客户端写端打开，分别验证首个信号等待停机期限、第二个信号提前退出，以及退出后恢复信号屏蔽字。 [进程内测试](../tests/http/test_http_server_support.cpp)

同时启用测试和示例时，`test_http_server_process` 启动真实 `http_server`，检查帮助和错误退出码，从 READY 读取临时端口并复用连接发送 HTTP 请求。发送 SIGINT 后检查 STOPPED 与退出码，异常路径强制回收子进程。支持测试的 CTest 超时为 20 秒，子进程测试为 25 秒。 [子进程测试](../tests/http/test_http_server_process.cpp) · [curl 与 wrk 用法](../README.md#快速运行-http-示例)

## 回声示例与验证范围

```sh
build/echo_server --help
build/echo_server --port 0 --threads 3 --stop-timeout 0.5
scripts/test.sh -R '^test_(tcpconnection|tcpserver|echo_support)(_ndebug)?$'
scripts/test.sh -R '^test_echo_process$'
```

示例默认端口 12300、工作线程 3、停机等待上限 `0.5` 秒。`--threads 0` 使用主循环，`--port 0` 请求临时端口。`--stop-timeout` 接受定时器可表示的非负有限秒数。监听与工作线程就绪后，stdout 刷新 `READY 0.0.0.0:<实际端口>`，以 nc 连接 127.0.0.1 和该端口。日志写入 stderr，`--help` 返回 0，参数错误返回 2。

首个 `SIGINT` 或 `SIGTERM` 由 signalfd 转为 `TcpServer::stop()` 请求。监听端口随即关闭，存量连接在 `--stop-timeout` 期限内排空已缓冲的回声并发送 FIN，到期则强关剩余连接。`--stop-timeout 0` 直接强关。等待期间收到第二个停止信号会请求退出主循环，在事件分发之外同步强制清理。两条退出路径均在清理后刷新 `STOPPED` 并返回 0。完整约定见 [design.md](design.md)。

示例按字节回显；中文验证使用普通 TCP 客户端或 nc。Telnet 的本地控制字符和协议处理可能改变发送字节，本机普通模式及 `-8` 都曾复现中文异常。

| 专项 | 覆盖重点 |
|---|---|
| [TcpConnection](../tests/test_tcpconnection.cpp)，含 NDEBUG 与 peer 翻译单元 | 缓冲收发、错误与关闭；EOF 排空、本端先 shutdown、FIN 去重、拒绝新发送及 forceClose/EPIPE 中止 |
| [echo 支持测试](../tests/test_echo_support.cpp)，含 NDEBUG | 复用示例类，覆盖 0/1/3 工作线程、中文持续回声、4 MiB 慢读半关闭和首次信号排空、信号逐条回调、READY 刷新、资源与信号屏蔽字恢复、初始化失败清理 |
| [正式程序子进程测试](../tests/test_echo_process.cpp) | 实际 main、帮助与非法参数、实际线程数、连续中文和二进制分批回声、2 MiB 双向收发、8 客户端并发、8 MiB 慢读半关闭、首个信号排空和第二个信号强退、STOPPED 与 waitpid 回收 |
| [echo_client 支持测试](../tests/test_echo_client_support.cpp)，含 NDEBUG | 参数、空管道 HUP、分片 UTF-8 和二进制、2 MiB 真实发送背压、普通文件 EPERM 回退、输出短写及 EINTR、断线重连、信号停机及资源恢复 |
| [echo_client 双进程联调测试](../tests/test_echo_client_process.cpp) | 启动真实客户端和服务端，验证帮助和错误退出码、管道与两类重定向的 stdout 字节一致性、破损输出管道报错及服务端 STOPPED |
| [pingpong 支持测试](../tests/test_pingpong_support.cpp)，含 NDEBUG | 乒乓参数校验、0/2 客户端工作线程多连接往返与半关闭整块排空、对端提前停机退出、`--retry` 断线自动重连、停滞对端 `stop-timeout` 强关及 fd/线程零泄漏 |
| [pingpong 双进程联调测试](../tests/test_pingpong_process.cpp) | 启动真实 `echo_server` 与 `pingpong_client` 子进程，验证 `--help` 与非法参数退出码、真实多连接乒乓往返及 `SUMMARY` 字节对齐 |

支持测试限制真实内核发送缓冲，用短写或 EAGAIN 和收发计数确认待发输出。子进程驱动通过 posix_spawn 启动正式 echo_server，使用实际 TCP 队列确认请求已读入且回声仍有积压，再发首个信号，探测监听端口拒接后读取完整回声及 EOF。二次信号专项持有活动连接，等监听端口拒接后再次发送同种信号，并验证进程提前退出。

子进程测试只在测试与示例同时启用时登记，构建依赖及可执行路径由 CMake 传递。`test_echo_process` 的启动与退出各限 3 秒，每组收发限 6 秒，共享 20 秒总期限，CTest 外层限 30 秒。等待期间同步消费输出，stdout 限 8 KiB，stderr 仅保留末尾 64 KiB；失败报告场景和输出尾部，先 SIGTERM 等待最多 500 毫秒，再按需 SIGKILL 并 waitpid。驱动仅操作自己持有的子进程。

可单独以 Release 构建 `echo_server` 与 `test_echo_process` 验证；这不构成其他学习原型的 Release 回归。

`echo_client` 支持测试让回声服务端暂缓读取，并限制真实 TCP 发送缓冲。测试检查发送实际发生短写或 EAGAIN，以及写完当前块前未发起下一次输入读取。普通文件回退会经现有 Poller 在 stderr 记录一次 EPERM，客户端仍继续分块转发。双进程测试使用临时文件捕获二进制输出，以完整比对 `stdout`。

## 安装与独立使用方验证

```sh
scripts/test_install.sh -j 2
scripts/test_install.sh --keep
scripts/test_install.sh --help
```

[test_install.sh](../scripts/test_install.sh) 在 `TMPDIR`（默认 `/tmp`）创建独占临时目录，复制 [独立使用方](../tests/install_consumer/)，关闭库自身测试与示例后安装。脚本按相对路径递归比对 `include/netlib/` 下的公共头文件，并核对导出配置。随后迁移含空格的安装前缀，验证标准 `include/lib` 与自定义 `headers/lib64` 两种布局的 Debug/Release 构建运行。

标准布局用 `CMAKE_PREFIX_PATH`、自定义布局用 `netlib_DIR` 查找包。使用方仅链接 `netlib::netlib`，通过两个翻译单元验证 C++17 和线程依赖传递、共享 EventLoop 状态、二进制 Buffer、`HttpRequest`、`HttpContext` 分片解析、`HttpResponse` 序列化和真实工作线程任务。`HttpServer` 消费验证跨翻译单元配置路由，在回环地址验证请求、响应和异步停机，因此运行安装脚本也需要本地 TCP 监听和连接权限。关键检查在 NDEBUG 下有效。这些独立测试不增加主项目 CTest 数量，Release 结果仅覆盖其所用接口。

每项使用方测试默认超时 10 秒，可用 `--timeout N` 修改；并行数规则与日常脚本一致。安装与接入命令见 [install.md](install.md)。

`examples/http_server.h` 属于示例支持代码，公共安装规则仅从 `include/netlib/` 收集头文件。安装后的 HTTP 服务端接口使用 `<netlib/http/httpServer.h>`。

## 失败与现场保留

- 脚本参数错误返回 2，配置、构建或测试失败返回非零状态；CTest 测试日志位于所选构建目录的 `Testing/Temporary/`。
- 安装脚本成功后删除自身临时目录；指定 `--keep` 或遇到失败时保留，打印路径及失败阶段。
- 安装脚本仅向临时前缀写入；日常脚本会更新所选构建目录的 Debug 配置。
