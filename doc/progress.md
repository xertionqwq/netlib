# 项目进度

更新日期：2026-12-04。

## 当前状态

项目为 C++17、Linux、header-only 网络库，无第三方库依赖。当前沿 muduo 路线完善 Reactor；客户端和服务端已形成最小的双端收发闭环，回声示例、CMake 安装和自动回归入口已接通。

muduo 整体回顾已完成，见 [学习笔记](learning-log/mymuduo.md)。文档已按职责整理；跨端与回环压测阶段已完成：3 Mbps 时公网 5 B ping-pong 平台约 6.2k QPS，50 Mbps 时约 29k；本机回环约 70k–105k QPS，客户端与服务端共享 2 vCPU。已记录当前环境下的吞吐，尚未测得独立服务端极限，公网小包平台的具体限制位置仍待验证。[README](../README.md) 已补齐项目介绍、快速运行、文档导航与定时任务示例。协程仍为学习原型，后续单独讨论工程化与整合。

定时器采用 muduo 的 Timer / TimerId / TimerQueue 路线。EventLoop 持有 TimerQueue 并通过 Channel 接收计时事件，提供 runAt、runAfter、runEvery 和 cancel。旧 TimerManager 原型的学习过程保留在学习笔记中。

## 模块状态

| 模块 | 状态 | 当前能力与边界 |
|---|---|---|
| Noncopyable | 已实现 | 禁止资源类拷贝 |
| Logger / Timestamp | 已实现 | 同步流式日志、级别过滤、errno 保存、FATAL、项目断言与微秒时间戳格式化 |
| CurrentThread / Thread | 基本实现完成 | Linux TID、构造即启动、线程命名及 join 回收 |
| Channel | 核心实现完成 | 事件关注与分发、时间戳传递、tie 生命周期保护 |
| Poller / EPollPoller | 核心实现完成 | 抽象接口、epoll 后端与注册状态管理；默认工厂仅支持 epoll |
| EventLoop | 基本实现完成 | 单线程事件循环、任务队列、eventfd 跨线程唤醒和退出、定时任务接口 |
| EventLoopThread | 最小实现 | 延迟启动、初始化就绪同步、循环退出与线程回收 |
| EventLoopThreadPool | 最小实现 | 工作循环管理、零线程回退、轮询分配和启动失败清理 |
| Buffer | 最小实现 | 读写索引、自追加、容量检查、fd 读写、CRLF 查找与按指针消费 |
| InetAddress | 已有实现 | IPv4 地址封装 |
| Socket | 最小实现 | 独占 fd、绑定接入、本端及对端地址查询、自连接检查、写端关闭和常用选项 |
| Acceptor | 最小实现 | 监听与接入、fd 交接、EMFILE 预留 fd 快速恢复及 EMFILE/ENFILE 冷却恢复 |
| Connector | 最小实现 | IPv4 非阻塞拨号、fd 交接、退避重试、跨线程启停及所属 loop 重拨 |
| TcpConnection | 最小实现 | 缓冲读写、跨线程发送、EOF 后输出排空、可选排空写停滞超时、半关闭、强制关闭与延迟强制关闭、连接上下文 |
| TcpClient | 最小实现 | 管理单条客户端连接、跨线程控制、半关闭、可选断线重连及同步析构清理 |
| TcpServer | 最小实现 | 接入分发、连接管理、回调和排空超时配置转交、异步停机与同步析构清理 |
| HttpRequest | 已实现 | HTTP 请求值类型、方法与版本、头字段校验与合并、二进制消息体和对象复用 |
| HttpContext | 最小实现 | HTTP/1.0 和 HTTP/1.1 增量请求解析、定长二进制消息体、配置上限、错误闩锁及流水线复用 |
| HttpResponse | 已实现 | HTTP/1.1 响应值类型、多行同名头、定长二进制序列化、HEAD 和无正文状态处理 |
| HttpServer | 最小实现 | 精确路由与兜底回调、HEAD/405、Keep-Alive 与流水线、400/500 容错、异步停机 |
| HTTP Server 示例 | 最小示例 | 浏览器首页、`/ping`、健康检查、二进制回显、ETag 与 Cookie 演示、两段式信号停机 |
| EchoServer 示例 | 最小示例 | 持续字节回声、端口与线程配置、READY/STOPPED 通知、可配置的两段式信号停机 |
| EchoClient 示例 | 最小示例 | 单连接终端和流式回声、单块发送背压、普通文件输入、EOF 半关闭、可选重连和两段式信号停机 |
| PingPongClient 示例 | 最小示例 | 配套回声服务器的多线程多连接字节流乒乓客户端、半关闭整块排空、可选断线重连与吞吐汇总 |
| 构建与验证 | 已接通 | CMake 安装导出、日常回归和独立使用方安装验证 |
| Timer / TimerQueue | 最小实现 | 支持单次和重复任务、基于 timerfd 的事件分发及通过 TimerId 取消，已接入 EventLoop |
| Fiber / Scheduler | 已有学习原型 | 尚未与 Reactor 整合，跨翻译单元和 NDEBUG 适配待审查 |
| IOManager / Hook / Stream / ByteArray | 后续方向 | 尚未实现，引入方式届时再定 |

接口、线程归属和生命周期约定集中在 [design.md](design.md)；测试覆盖与运行方式见 [testing.md](testing.md)。

## 下一步

1. 根据实际使用评估 Reactor 的收尾需求。
2. HTTP 示例已接通服务端，后续可结合实际应用和 HTTP 压测回顾接口边界。
3. 压测阶段结束；如需继续测服务端公网能力，改用云上同地域客户端，并按 [压测计划与结果](benchmark-plan.md) 收尾临时安全组规则。
4. 后续再回顾协程原型，确定与网络层的整合方向。

上述路线不表示已授权直接实现全部后续模块。

## 已知限制与待办

- TcpServer 支持异步 `stop()`。应用通过单连接停机回调安排协议收尾，并选择是否设置总死线。析构仍按强制清理处理。
- 回声示例首次收到停止信号后关闭监听，并在 `--stop-timeout` 期限内排空已有回声，默认 `0.5` 秒。再次收到停止信号时立即进入强制清理。
- 连接空闲超时和协议心跳由上层协议或应用负责。应用可通过 `forceCloseWithDelay()` 为连接设置兜底关闭期限。
- 当前仅支持 IPv4，默认 Poller 工厂仅提供 epoll 后端。
- 公网小包吞吐平台的具体限制位置尚未定位；原始压测产物与临时客户端位于仓库外，独立服务端极限及同地域客户端对照尚未验证。

## 暂缓事项

- Thread 入口、EventLoopThread 初始化及循环异常的传播与恢复策略。
- Thread::SetName 修改名称与其他线程读取之间的同步问题。
- 协程原型的工程化审查及 Reactor 整合。

暂缓事项除非用户明确要求，不主动扩展处理。

## 最近验证

2026-12-04 HTTP 演示服务端验证

- `./scripts/test.sh -j 4` 全量回归 56/56 通过。两个进程内专项和真实 `http_server` 子进程专项各连续通过 5 次，覆盖七条路由、条件缓存、二进制回显、Keep-Alive 和两阶段信号停机。
- 在临时端口用 curl 验证首页 HEAD、健康检查 JSON、弱 ETag 命中 304 及二进制回显。
- `./scripts/test_install.sh -j 4` 两种安装布局迁移后的四组 Debug/Release 消费者均通过。另对启用示例的构建进行临时安装，核对公共 `httpServer.h` 已安装，示例 `http_server.h` 和可执行程序均在安装前缀之外。

2026-12-04 HttpServer 回环与停机验证

- `./scripts/test.sh -j 4` 全量回归 53/53 通过。HttpServer 常规和 NDEBUG 专项覆盖路由和 HEAD/405、分片与流水线、长短连接、400/500 容错、配置冻结及两工作线程的带期限停机。
- 两个 HttpServer 专项各连续通过 5 次，NDEBUG 专项通过 Clang ASan/UBSan 验证。
- `./scripts/test_install.sh -j 4` 通过，两种安装布局迁移后的四组 Debug/Release 独立使用方均完成跨翻译单元配置、真实回环请求与异步停机。

2026-12-04 HttpResponse 序列化验证

- `./scripts/test.sh -j 4` 全量回归 51/51 通过。HttpResponse 常规和 NDEBUG 多翻译单元专项覆盖状态短语、同名头、非法字段拒绝、二进制正文、HEAD、无正文状态及断言检查。
- HttpResponse 专项通过严格 C++17 编译以及 NDEBUG 下的 ASan/UBSan 验证。
- `./scripts/test_install.sh -j 4` 通过，两种安装布局迁移后的四组 Debug/Release 独立使用方均完成 HttpResponse 跨翻译单元构造和序列化。

2026-12-03 HttpContext 增量请求解析验证

- `./scripts/test.sh -j 4` 全量回归 49/49 通过。常规和 NDEBUG 多翻译单元专项覆盖逐字节输入、定长二进制消息体、流水线边界、限制校验与失败复位。
- HttpContext 专项通过严格 C++17 编译以及 NDEBUG 下的 ASan/UBSan 验证。
- `./scripts/test_install.sh -j 4` 通过，两种安装布局迁移后的四组 Debug/Release 独立使用方均完成 HttpContext 跨翻译单元分片解析。

2026-11-29 HttpRequest 与递归安装验证

- `./scripts/test.sh -j 4` 全量回归 47/47 通过，新增 HttpRequest 常规和 NDEBUG 多翻译单元测试，验证请求字段、头字段校验与合并、值语义及非法指针区间断言。
- HttpRequest 专项通过严格 C++17 编译及 NDEBUG 下的 ASan/UBSan 验证。
- `./scripts/test_install.sh -j 4` 递归比对公共头文件，确认 `http/httpRequest.h` 在两种布局中均按相对路径安装。安装前缀迁移后的四组 Debug/Release 独立使用方构建与运行均通过。

2026-11-29 Buffer 行处理与 TcpConnection 上下文验证

- `./scripts/test.sh -j 4` 全量回归 45/45 通过，含常规和 NDEBUG 多翻译单元专项。覆盖 CRLF 跨追加查找、逐行消费及指针越界检查，以及连接上下文的分片累加、下线读取、最后引用释放和错误线程断言。
- Buffer 的常规和 NDEBUG 专项均以显式 `-O0` 编译、链接并运行通过，验证 `Buffer::kCRLF` 在不同翻译单元取址一致。
- `./scripts/test_install.sh -j 4` 两种布局迁移后的四组 Debug/Release 独立使用方验证通过。

2026-11-29 EchoClient 终端与流式回声验证

- `./scripts/test.sh -j 4` 全量回归 45/45 通过。新增 EchoClient 常规与 NDEBUG 支持测试及真实双进程测试，覆盖空管道、分片 UTF-8 和二进制、2 MiB 真实发送背压、文件回退、EOF 半关闭、重连和信号停机。三个新目标各连续通过 5 次，NDEBUG 支持测试通过 ASan/UBSan。
- 伪终端验证同一 fd 用于 stdin 和 stdout 时的交互回显、Ctrl+D 退出及文件状态标志保留。
- `./scripts/test_install.sh -j 4` 两种布局迁移后的四组 Debug/Release 独立使用方验证通过。

2026-11-28 PingPongClient 双端回归

- `./scripts/test.sh -j 4` 全量回归 42/42 通过。新增 `pingpong_client` 示例及进程内支持测试（含 NDEBUG）与 `echo_server` 双进程联调黑盒测试。
- `./scripts/test_install.sh -j 4` 确认 `tcpClient.h` 安装到两种布局，迁移后的四组 Debug/Release 独立使用方均通过。

2026-11-28 TcpClient 与 TcpServer 双端回归

- `./scripts/test.sh -j 4` 全量回归 39/39 通过。新增 TcpClient 常规和 NDEBUG 多翻译单元专项，验证双端收发、半关闭、重连、真实 TCP 写停滞超时、建立失败回滚及同步析构。两个专项目标各连续通过 5 次，NDEBUG 专项也通过 Clang ASan/UBSan。
- `./scripts/test_install.sh -j 4` 确认 `tcpClient.h` 安装到两种布局，迁移后的四组 Debug/Release 独立使用方均通过。

2026-11-27 Connector 与 Socket 客户端第一阶段验证

- `./scripts/test.sh -j 4` 全量回归 37/37 通过，新增两个 Connector 多翻译单元测试，覆盖常规和 NDEBUG、回环拨号与 fd 交接、退避恢复、同批事件停机及析构。Socket 专项新增对端地址、自连接和异常错误码验证。
- `./scripts/test_install.sh -j 4` 确认 `connector.h` 安装到两种布局，迁移后的四组 Debug/Release 独立使用方均通过。
- Connector 的 NDEBUG 多翻译单元专项通过 Clang ASan/UBSan 检查。

2026-11-26 回声示例两段式信号停机验证

- `./scripts/test.sh -j 4` 全量回归 35/35 通过，含 NDEBUG 专项。回声支持测试的两个版本及正式子进程测试各连续通过 5 次。覆盖 `--stop-timeout` 参数、首个信号后拒接与完整排空 8 MiB 回声，以及确认监听关闭后二次信号提前退出。
- `./scripts/test_install.sh -j 4` 两种布局迁移后的四组 Debug/Release 独立使用方验证通过。

2026-11-26 TcpServer 异步停机验证

- `./scripts/test.sh -j 4` 全量回归 35/35 通过，含 NDEBUG 专项。覆盖默认排空、自定义协议收尾、在途建立、限时和立即强关、同批就绪、幂等及析构边界。TcpServer 常规和 NDEBUG 专项各重复通过 5 次，析构相关场景通过 ASan/UBSan。
- `./scripts/test_install.sh -j 4` 两种布局迁移后的四组 Debug/Release 独立使用方验证通过。

2026-11-26 输出排空写停滞超时验证

- `./scripts/test.sh -j 4` 全量回归 35/35 通过，含 NDEBUG 专项。覆盖对端 EOF 后停滞超时、部分写进展续期、FIN 后继续读、默认禁用和 Server 配置转交。
- `./scripts/test_install.sh -j 4` 两种布局迁移后的四组 Debug/Release 独立使用方验证通过。

2026-11-26 Acceptor fd 耗尽恢复验证

- `./scripts/test.sh -j 4` 全量回归 35/35 通过，包含 NDEBUG 专项。通过真实回环连接和故障注入验证快速拒绝、预留 fd 补回、50 ms 冷却后接入及析构取消。同批定时回调的析构场景通过 ASan/UBSan。

2026-11-24 TcpConnection 延迟强制关闭验证

- `scripts/test.sh` 全量回归 35/35 通过，包含常规和 NDEBUG 专项。覆盖到期前发送与半关闭、到期丢弃积压、提前断开与 fd 释放、参数和状态边界、跨线程唤醒及多翻译单元链接。

2026-11-20 EventLoop 定时接口接入验证：

- 完整回归 35/35 通过，覆盖四个定时接口、跨线程取消、无限等待下的定时唤醒，以及 timerfd、eventfd 注册失败后的清理。
- GCC 和 Clang 均通过两种头文件包含顺序的多翻译单元严格编译和运行。两种安装布局下的四组 Debug/Release 独立使用方验证通过。

2026-11-19 TimerQueue 验证：

- 完整 Debug 回归 35/35 通过。新增 TimerQueue 常规和 NDEBUG 专项覆盖待入队取消、析构后待办处理、timerfd 单位换算及注册与读取失败。
- TimerQueue 回调异常向上传播，新增批次恢复和剩余任务重新唤醒验证。专项通过 GCC、Clang 的 C++17 多翻译单元严格警告构建，以及 ASan/UBSan 运行。

2026-11-16 时间单位调整验证：

- 完整 Debug 构建成功；在允许本地网络的环境中 33/33 项 CTest 通过，包含 Timer、Channel、EPollPoller 的 NDEBUG 专项与真实回声程序子进程回归。
- 新版 Timer 测试覆盖 Timestamp 亚秒换算、64 位格式化、Timer 重启与单次失效，以及多翻译单元共享序列号；另以 `-O2 -DNDEBUG -Wall -Wextra -Wpedantic -Werror` 编译运行通过。
- 两种安装布局迁移后的四组 Debug/Release 独立使用方验证通过；不代表协程原型已通过完整 Release 回归。

2026-11-05 的代码验证：

- 完整 Debug 构建与 32/32 项 CTest 通过，包含 NDEBUG 专项及正式回声程序子进程回归。
- 两种安装布局迁移后的四组 Debug/Release 独立使用方验证通过。
- Release 验证范围为独立使用方与回声程序专项，不代表协程原型已通过 Release 回归。

2026-11-06 首轮压测（Release + WARN 日志补丁，`--threads 1`）：

- 跨端：EIP 固定带宽 3 Mbps，JMeter 5.6.3 长连接 5 字节 ping-pong；200 并发 5,607 QPS（约 2.65 Mbps），500/1000 并发稳定在 6.0–6.3k QPS；1000 并发时服务端约 8% CPU、系统 idle 88–93%，表现与出向带宽限制一致。
- 回环：临时 epoll 客户端与服务端共享 2 vCPU，单 IO 线程配置下最高观测值为 105,495 QPS（2 客户端 × 64 连接），CPU 占用较高；连接数增加后回落到 6.6–7.8 万 QPS，尚未隔离客户端与服务端各自的容量。
- 延迟、带宽实测、误差口径和后续建议见 [benchmark-plan.md](benchmark-plan.md)。

2026-11-07 第二轮压测（EIP 峰值 50 Mbps）：

- 家宽 JMeter 5 B：1000 并发 27,510.5 QPS（0 错误，p95 41 ms），2000 并发 28,682.4 QPS（8 错误，按总 samples 约 0.0005%，p95 96 ms）；WSL loopclient 在 1000/2000/3000 连接下约 2.7–2.9 万 QPS，形成吞吐平台，未定位具体限制点。
- payload 扫描（2000 连接）：5/64 B 约 29.3k QPS，256/1024 B 降到 19.3k/5.3k QPS，含协议开销的带宽估算约 48–49/45 Mbps，与 50 Mbps 限制接近；转折位于已测的 64–256 B 区间。
- 手机热点约 4.6k QPS；该对照同时改变客户端网络与服务端端口，说明路径和条件影响结果，尚不能定位家宽平台或排除云侧网络限制。
- 服务端 3000 连接时约 30–34% CPU（按单核 100% 口径）、系统 idle 67–72.5%；本机回环 71.5k QPS（1000 连接），`--threads 2` 78.1k。访问自身 EIP 未完成回声事务，原因未验证。详细表格、统计边界与收尾事项见 [benchmark-plan.md](benchmark-plan.md)。

2026-11-07 文档同步：示例已提交 WARN 设置，Windows JMeter 5.6.3 / JDK 17 与客户端测试计划已就绪；同步准备流程和压测结论，保留原始测量值。本次仅核对文档与源码，未重算仓库外原始数据或复跑压测。

历次排查与阶段验证保留在 Git 历史中；复跑入口与覆盖边界见 [testing.md](testing.md)。

## 文档入口

- [README](../README.md)：项目介绍、快速运行与文档导航。
- [实现约定](design.md)：当前接口、线程和生命周期契约。
- [压测计划与结果](benchmark-plan.md)：多轮跨端与回环结果及 50 Mbps/手机热点对比。
- [安装与接入](install.md)、[构建与测试](testing.md)：使用步骤与验证入口。
- [学习笔记](learning-log/)、[协作约定](../AGENTS.md)：原理记录与仓库协作规则。
