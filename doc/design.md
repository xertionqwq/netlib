# 当前实现约定

本文记录当前 netlib 的接口、线程与生命周期契约，修改相关模块时与源码一同核对。模块状态和待办见 [progress.md](progress.md)，原理与源码阅读过程见 [学习笔记](learning-log/mymuduo.md)。

项目保持 header-only；类外函数及共享状态按需使用 C++17 inline，避免多翻译单元重复定义。CMake 接入方式见 [install.md](install.md)。

## Timestamp、Timer 与 TimerQueue

源码：[timestamp.h](../include/netlib/timestamp.h)、[timer.h](../include/netlib/timer.h)、[timerId.h](../include/netlib/timerId.h)、[timerQueue.h](../include/netlib/timerQueue.h)。

- Timestamp 构造参数和内部存储均为自 Unix epoch 起的 `int64_t` 微秒数；默认值及 invalid 为 0。now 使用 gettimeofday 获取墙上时间，microSecondsSinceEpoch 返回完整微秒值，secondsSinceEpoch 返回去掉小数部分的整秒值。
- timeDifference 返回 double 秒，保留微秒差值；addTime 接受 double 秒，先换算为整数微秒，不足一微秒的部分向零截断。toString 输出 `秒.六位微秒`，Logger 也采用该格式。
- Timer 的 when 是首次绝对到期时间，interval 是后续重复的 double 秒间隔；正间隔表示重复，默认 0 表示单次。restart(now) 将重复定时器设为 now + interval，单次定时器设为 invalid；run 直接调用必需的非空回调，构造与 restart 不执行回调。
- Timer 的序列号由跨翻译单元共享的 inline 原子计数器分配，重启不改变序列号。TimerId 由借用指针和序列号组成，可复制并交回原队列取消。
- EventLoop 构造时创建自己的 TimerQueue，在 Poller 仍可用时析构它。显式构造的 TimerQueue 同样要求在所属 loop 线程构造并在事件分发之外析构，且 EventLoop 必须存活更久。addTimer 和 cancel 支持跨线程调用，调用方须保证队列与 loop 在调用期间存活。跨线程添加先由待入队表持有，loop 可在插入前取消。析构释放待入队 Timer，已排队的操作通过弱引用判断队列是否存活。
- TimerQueue 使用一个相对单次 timerfd 和 Channel。最早到期时间的剩余微秒换算为秒和纳秒，读取完整到期计数后在所属 loop 线程执行到期回调。正常处理时，已取入本批的任务仍会执行，取消只阻止它再次入队。
- 回调抛异常时中断本批，在退出回调阶段时复位 `callingExpiredTimers_`。失败的 Timer 释放，已完成且未取消的重复任务正常续期，尚未执行且未取消的任务保留原到期点。队列重新设置 timerfd 后向 `EventLoop::loop()` 的调用者传播原异常。调用者捕获异常后，若 loop 未收到退出请求，可以再次进入 `loop()`。

## EventLoop、Channel 与 Poller

源码：[eventloop.h](../include/netlib/eventloop.h)、[channel.h](../include/netlib/channel.h)、[poller.h](../include/netlib/poller.h)。

- 每个线程至多存在一个 EventLoop。Channel 的注册、更新与移除在所属 loop 线程执行；跨线程通过 runInLoop 或 queueInLoop 提交任务，并保证对象及目标 loop 存活。
- checkLoop 和 checkLoopInThread 是定义在 EventLoop 完整定义之后的 inline 自由函数。前者仅验证非空，空指针抛 std::invalid_argument；后者额外检查所属线程，错误线程在 NDEBUG 下仍终止。
- runInLoop 在所属线程可立即执行，queueInLoop 始终排队。quit 请求结束循环，不承诺排空全部待办任务；对象清理不能依赖循环退出后继续执行队列。
- runAt 在给定的 Timestamp 调度单次任务，runAfter 按 double 秒延迟调度单次任务，runEvery 按正的 double 秒间隔调度重复任务。三个接口返回 TimerId，交回同一个 EventLoop 的 cancel 取消。调度与取消支持跨线程调用，回调在所属 loop 线程执行。
- Channel::tie 保存弱引用，在整个事件回调分发期间取得强引用保护；禁用事件后仍需移除 Channel，再销毁它。Poller 仅借用 Channel 指针，不释放对象或关闭 fd。
- Channel 按 `EPOLLHUP`（无 `EPOLLIN` 且已配置关闭回调时接管并返回）、`EPOLLERR`、`EPOLLIN/EPOLLPRI/EPOLLRDHUP`、`EPOLLOUT` 顺序分发；若前序回调取消全部关注，后续回调跳过，未配置关闭回调时 `EPOLLHUP` 继续向后分发。
- EPollPoller 与 Poller 基类分离，当前默认工厂只提供 epoll；请求不支持的后端会报告错误。

## 线程封装

源码：[thread.h](../include/netlib/thread.h)、[eventloopthread.h](../include/netlib/eventloopthread.h)、[eventloopthreadpool.h](../include/netlib/eventloopthreadpool.h)。

### Thread

- 构造即启动，空回调在启动和计数前抛 std::invalid_argument；构造等待 TID 发布，不代表 EventLoop 已就绪。
- 默认名称在启动前确定，并与工作线程 TLS 名称一致；numCreated 是累计创建计数。join 状态由 std::thread 管理，不另设启动或运行标志。
- 析构回收仍可 join 的线程，不能在自身工作线程销毁 Thread。入口异常和名称并发修改问题见 progress 的暂缓事项。

### EventLoopThread 与线程池

- EventLoopThread 在 startLoop 中创建 Thread；工作线程在栈上创建 EventLoop，执行可选初始化回调后，经互斥锁与条件变量发布借用指针。循环快速退出被启动方观察到时，startLoop 抛 std::runtime_error。
- EventLoopThread 只允许启动一次，重复启动抛 std::logic_error；启动与销毁由同一控制线程串行执行。析构持锁检查 loop 并请求 quit，解锁后 join，即使循环已退出也回收线程。
- EventLoopThreadPool 的构造、配置、启动、查询与析构均在 baseLoop 线程执行。负线程数抛 std::invalid_argument；首次启动尝试后不可重试或重新配置，重复及重入启动抛 std::logic_error。
- 线程池等待各工作循环初始化完成；零工作线程时在 baseLoop 执行初始化回调，分配也回退到 baseLoop，否则仅在工作循环之间轮询。
- `startAttempted_` 在执行回调前设置，`started_` 仅在全部初始化成功后设置。控制线程中的启动异常会清理已创建线程并传播；失败后 started() 为 false，不能获取循环。工作线程内部异常仍遵循暂缓策略。
- 所有返回的 EventLoop 指针均为借用，仅在对应循环存活时有效；使用期间工作循环不得自行退出。baseLoop 必须比线程池存活更久，线程池析构仅停止并回收工作线程。

## Buffer

源码：[buffer.h](../include/netlib/buffer.h)。

- `vector<char>` 划分预留区、可读区和可写区，支持初始容量为 0 及独立复制。容量计算防止回绕，超大请求抛 std::length_error；retrieve、retrieveAsString、hasWritten 的长度约束使用 NETLIB_ASSERT，在 NDEBUG 下生效。
- retrieveAllAsString 提取全部可读数据并复位索引。append 支持外部数据及可读区自追加，长度为 0 时允许空指针；搬移或扩容前保护自追加源数据。数据搬移或重新分配会使旧 peek 指针失效。
- `findCRLF()` 从 `peek()` 查找首个 `\r\n`，`findCRLF(start)` 从指定位置查找。找到时返回指向 `\r` 的指针，找不到时返回 `nullptr`。查找限于可读区并保留全部字节，行内的 NUL 或单独的 CR、LF 按普通字节处理。
- `retrieveUntil(end)` 消费 `[peek(), end)`。例如，用 `retrieveUntil(crlf + 2)` 消费一整行及其分隔符。`start` 和 `end` 必须来自当前缓冲区的 `[peek(), beginWrite()]`，两端均可取，范围检查在 NDEBUG 下仍有效。
- readFd 与 writeFd 都在系统调用前检查 savedErrno 非空；仅失败时写回立即保存的 errno。失败和 EOF 不消费原有数据，成功及零字节操作不改写错误码输出。
- readFd 使用 readv，返回 0 表示 EOF；writeFd 使用通用 write，成功时仅消费实际写出字节。重试与 fd 生命周期由调用方管理，writeFd 的 SIGPIPE 策略也由调用方负责；TcpConnection 使用 send(MSG_NOSIGNAL)。

## Socket 与 Acceptor

源码：[socket.h](../include/netlib/socket.h)、[acceptor.h](../include/netlib/acceptor.h)。

- Socket 独占传入的非负 fd，析构统一 close；外部不能再次关闭。已有 fd 的 NONBLOCK/CLOEXEC 标志由创建方设置。
- Socket::adopt 在构造 Socket 前的分配失败路径也回收 fd。将裸 fd 直接交给 `make_shared<TcpConnection>` 时，连接构造之前的分配失败仍由调用方负责；接入路径推荐先 adopt，再移动 Socket 所有权，TcpServer 已采用此方式。
- `getLocalAddr` 和 `getPeerAddr` 分别通过 `getsockname` 和 `getpeername` 查询地址。失败时抛带原始 errno 与 fd 上下文的 `std::system_error`。`isSelfConnect` 在两端均为 IPv4 且地址和端口均相同时返回 true，地址查询错误向调用者传播。
- 绑定与监听失败记录原始错误后 FATAL 终止；写端关闭与选项设置保持 void，失败记日志而不抛异常，选项值使用 int。
- Socket::accept 要求非空地址指针，成功返回 NONBLOCK/CLOEXEC fd；失败返回 -1、保留 errno，不修改对端地址。shutdownWrite 仅关闭内核写端，用户态缓冲排空由连接层组织。
- Acceptor 在所属线程检查 loop 后创建、配置并绑定监听 socket，reuseport 默认 false。构造不监听、不注册读事件；配置、监听、查询与析构同样要求所属线程，loop 必须比 Acceptor 存活更久，回调期间不能销毁 Acceptor。
- listen 在内核监听与 Channel 注册均成功后置位，重复调用直接返回；注册失败可重试或销毁，此时内核 socket 可能已监听。
- 当前 LT 模式每次读就绪接收一个连接。EINTR、EAGAIN/EWOULDBLOCK 直接返回，其他错误记日志。
- Acceptor 构造时尝试以 `O_CLOEXEC` 打开 `/dev/null` 作为预留 fd，打开失败记录警告并继续。缺少预留 fd 时，成功接入和冷却到期都会尝试补回。
- 遇到 `EMFILE` 时，若有预留 fd，则释放该 fd 并重试一次 `accept4`。成功时立即关闭接出的连接，再尝试补回预留 fd。重试未成功时也尝试补回，重试错误为 `EMFILE` 或 `ENFILE` 才进入冷却。
- `EMFILE` 时缺少预留 fd，或首次接入即遇到 `ENFILE`，停用监听 Channel 的读事件 50 ms，再由所属 EventLoop 恢复。`ENFILE` 路径保留现有预留 fd。冷却期间内核 socket 继续监听，`listening()` 仍为真，已排队连接可在恢复后接入。
- 调用新连接回调时转交 fd 所有权，回调负责接管及异常清理；对端地址引用仅在本次调用有效。Acceptor 不在回调抛异常后无条件 close，未设置回调时直接关闭 fd。
- 析构时先标记并取消冷却恢复任务，再禁用和移除监听 Channel，随后释放预留 fd，监听 fd 由 Socket 关闭。已取入定时批次的恢复回调通过取消标记跳过对已销毁 Acceptor 的访问。
- listenAddress 在所属监听 loop（Server 的 baseLoop）线程查询实际绑定地址，支持端口 0；TcpServer::ipPort 保留构造配置字符串。

## Connector

源码见 [connector.h](../include/netlib/connector.h)。

- `Connector` 可在任意线程构造，要求 EventLoop 非空且比 Connector 存活更久。使用 `ConnectorPtr` 管理实例后再调用控制接口。在首次 `start()` 或 `restart()` 前串行配置新连接回调，之后在所属 loop 线程配置。`serverAddress()` 返回构造时保存的地址引用。
- `start()` 通过 `runInLoop()` 发起拨号，`stop()` 立即清除拨号意愿并把清理排入所属 loop。两个接口均支持跨线程。停机清理取消退避并关闭在途 fd；已经交接的 fd 由回调接管。一条更晚的 `start()` 或 `restart()` 请求可以覆盖尚在排队的停机清理。
- 临时 Channel 等待写就绪、错误或挂断。检查 `SO_ERROR` 及自连接后，成功 fd 在所属 loop 交给新连接回调，由回调负责接管及异常清理。若未配置回调或停机请求已生效，则关闭 fd。交接前移除临时 Channel，延迟到本批分发结束后销毁，回调可用同一个 fd 注册新的 Channel。
- 拒绝连接等可重试错误、自连接、对端地址查询失败，以及创建 socket 时遇到 `EMFILE` 或 `ENFILE`，均在关闭当前 fd 后退避。首次延迟 500 ms，后续翻倍至 30 s。同步拨号遇到硬错误时记日志并关闭 fd。退避定时器弱引用 Connector，并用取消标记跳过已进入到期批次的旧回调。
- `restart()` 在所属 loop 立即替换在途拨号、取消旧退避并将间隔恢复为 500 ms。一次成功拨号后如需重新拨号，使用 `restart()`。在其他 Channel 的事件回调中替换在途拨号时，通过 `queueInLoop()` 投递 `restart()`，留到本批事件分发后摘除临时 Channel。
- 析构取消退避定时器。若仍有临时 Channel，须在所属 loop 线程安全摘除它，再关闭在途 fd。跨线程释放在途 Connector 时先调用 `stop()`，由排队任务持有实例至清理，销毁 loop 前须让它处理待办。退避中释放最后一个引用可立即析构。
- `TcpClient` 析构时在所属 loop 线程、事件分发之外同步停止内部 Connector。已进入待办队列的 Connector 任务仍可释放其引用，在途 fd 和退避定时器由同步停机当场清理。

## TcpConnection

源码：[tcpConnection.h](../include/netlib/tcpConnection.h)、[Callbacks.h](../include/netlib/Callbacks.h)。

### 建立、读取与回调

- 活动连接由 shared_ptr 管理，fd 始终由内部 Socket 持有。支持裸 fd 与 `unique_ptr<Socket>` 构造；进入构造后的检查、名称复制或 Channel 分配失败由资源拥有者清理，构造前的分配窗口见 Socket 约定。
- 构造只要求 loop 非空，允许在其他线程创建；Connecting 状态尚未注册 Channel，可直接取消并析构。connectEstablished 在所属 I/O 线程设置状态、Channel tie 和读事件。
- 连接与回调别名统一在 Callbacks.h；MessageCallback 参数为 `const TcpConnectionPtr&`、`Buffer*`、`Timestamp`。回调在发布连接前或所属 I/O 线程配置，不支持并发修改；连接上线、下线等可选回调先判空。
- LT 读取遇到 EINTR、EAGAIN/EWOULDBLOCK 保留连接和读事件；其他错误使用 readFd 保存的原始 errno 记录并关闭，不用 SO_ERROR 替代该错误。正常数据及时间戳交给消息回调，EOF 按下述关闭约定处理。

### 连接上下文

- 每个连接带有默认空的 `std::any`，可存放可复制构造的协议状态。`setContext()` 移入新的值，传入 `std::any{}` 清空。`getContext()` 返回只读引用，`getMutableContext()` 返回指向 `std::any` 的指针。指针版 `std::any_cast<T>()` 可原地访问匹配的值，类型不匹配或上下文为空时返回 `nullptr`。覆盖或清空会使之前取得的值指针失效。
- 上下文可在连接发布前串行配置，建立后及下线回调中只在所属 I/O loop 线程访问。关闭路径保留上下文供下线回调读取，最终随连接析构释放。上下文中的连接反向引用使用 `std::weak_ptr<TcpConnection>`，避免持有自身的 `TcpConnectionPtr` 形成循环引用。

### 发送

- 原始内存、string 和 Buffer 重载共用按地址与长度发送的实现，保留二进制数据。空消息不发送、不触发写完成；Buffer 指针必须非空，调用时观察到 Connected 才接管可读数据并在调用线程清空，Buffer 对象仍属于调用方。
- 所属线程直接尝试发送，跨线程复制消息并持有连接的 shared_ptr。任务执行时重新检查状态；shutdown、forceClose 或 EOF 开始关闭后拒绝新发送，已排队但尚未进入输出缓冲的请求也可能被放弃。
- 有积压时追加到输出缓冲尾部，按 I/O loop 实际执行请求的顺序发送。首发与续发均使用 send(MSG_NOSIGNAL)，EINTR 重试，部分写入和 EAGAIN/EWOULDBLOCK 保留余量并通过写事件继续；其他错误记录原始 errno 并关闭。
- 写完成表示本轮用户态输出已交给内核，不代表对端已收到。写完成及高水位通知排队执行，持有连接与入队时的回调副本；高水位默认 64 MiB，仅在从阈值以下跨到阈值及以上时通知。

### 关闭与最终清理

| 触发方式 | 输出与读取行为 |
|---|---|
| 本端 shutdown | 停止接受新发送，已有输出排空后关闭写端，继续读取对端数据 |
| 对端 EOF | 取消读事件并拒绝新发送，排空已有输出后关闭写端并通知关闭 |
| forceClose / 致命读写与套接字错误 | 不等待输出排空，直接进入关闭流程（不调用 `shutdownWrite()`） |
| forceCloseWithDelay | 正延迟保留当前状态，到期后按 forceClose 处理 |

- `handleError()` 通过 `SO_ERROR` 记录底层套接字错误；当 `SO_ERROR != 0`（如对端发送 TCP `RST` 触发 `ECONNRESET`）时直接调用 `handleClose()` 结束连接，避免已被清除错误的 socket 在后续读事件中返回 `0` 而误走 EOF 排空与 `shutdownWrite()`。

- shutdown 用 CAS 将 Connected 转为 Disconnecting，避免覆盖 Disconnected；跨线程任务持有连接，执行时重新检查状态。shutdownInLoop 在输出为空且无写事件时最多请求一次 shutdownWrite；本端先 shutdown 后再收到 EOF 也不会重复请求。
- EOF 后停止重复读取；输出排空时先请求 FIN，再调用 handleClose，即使外部仍持有连接也能观察到 FIN。
- forceClose 支持 Connected 和 Disconnecting，即使在所属线程也排队，避免同步移除本批其他活跃 Channel；过期任务与重复关闭被忽略。
- `forceCloseWithDelay(double seconds)` 支持 Connected 和 Disconnecting，其他状态直接返回。非正延迟直接调用 `forceClose()`。正延迟按秒调度，连接在到期前仍可按原状态发送或执行 `shutdown()`。
- 定时回调只保存连接的弱引用，到期时若连接仍存活则调用 `forceClose()` 排队关闭。提前断开后，回调到期时跳过关闭。本接口支持跨线程调用，调用期间需保证连接和所属 EventLoop 存活。
- handleClose 禁用并移除 Channel、设置 Disconnected，再通知下线和关闭。写完成回调仍在队列中，可能晚于这两个同步通知。
- connectDestroyed 在所属线程执行，允许取消未建立连接或重复清理；主动销毁已建立连接发出一次下线通知，不额外调用关闭回调。当前 Poller 允许重复 remove，保留两个清理入口的移除行为。
- connectDestroyed 全程持有连接，Channel tie 保护事件分发，任务强引用保护排队执行；最后一个连接引用释放时才关闭 fd。逻辑关闭不等于立即释放 fd，外部引用也不能延长所属工作 loop 的有效期。

### 输出排空写停滞超时

- `TcpConnection::setWriteDrainTimeout(double seconds)` 默认为 `0.0`，表示禁用，负数抛 `std::invalid_argument`。可在连接发布前的 Connecting 阶段或所属 I/O loop 线程配置。连接正在排空且尚无检查时，启用后立即开始计时。已有检查按原调度时间唤醒，并使用最新的超时值。
- 本端 `shutdown()` 或对端 EOF 使连接开始关闭时，若仍有待发输出，计时从 `shutdownInLoop()` 首次启动检查时开始。写出部分数据且仍有积压时更新最后进展时间。弱引用定时任务到期后按最后进展计算剩余时间，持续写停滞达到期限时排队强制关闭。
- 关闭任务执行前再次确认仍有待排空输出。同批写事件排空缓冲并发出 FIN 后，连接仍可继续读取，直至对端 EOF。
- 连接空闲超时和协议心跳由上层协议或应用负责。

## TcpServer

源码：[tcpServer.h](../include/netlib/tcpServer.h)。

- 构造、配置、启动与析构均在 baseLoop 线程执行。首次尝试 `start()` 或请求 `stop()` 后，配置及后续 `start()` 均抛 `std::logic_error`。start 传递初始化回调，工作线程就绪后再监听；失败回收线程池，不支持重试。
- `TcpServer::setWriteDrainTimeout(double seconds)` 使用相同的秒数、默认值和负数校验。Server 在发布每个新连接前将该配置传给连接。
- 接入先 adopt fd，再查询地址、生成名称、构造并配置连接、入表。异常回滚未建立连接；建立任务在 I/O loop 排队并检查 Server 存活标志，注册失败清理 Channel 后通知 baseLoop 移表，后续连接仍可接入。
- connections_ 仅在 baseLoop 修改。关闭通知排队到 baseLoop，捕获 Server 存活标志及连接弱引用，确认存活后才访问 Server；移表后按值持有连接，交给所属 I/O loop 执行 connectDestroyed。
- 连接、写完成回调可为空；默认消息回调消费输入，显式清空该回调时也采用此策略。用户回调应不抛异常，工作线程回调不得同步等待正在析构的 baseLoop。

### 异步停机

- `stop(cb)` 可从任意线程请求，调用期间须保证 Server 和 baseLoop 存活。首次有效请求生效，后续请求直接返回。监听 Channel 始终在 baseLoop 待办任务中摘除，停机请求后的残留接入直接丢弃。监听摘除后查询 `listenAddress()` 抛 `std::logic_error`。
- 存量连接的停机动作在各自 I/O loop 排队，已入表的在途连接先完成建立。`setConnectionStopCallback(cb)` 在首次 `start()` 或 `stop()` 前配置，在连接仍为 Connected 时调用。缺省和空回调都执行 `conn->shutdown()`。自定义回调可继续处理协议请求、发送最终响应，再关闭写端。
- `stop(cb)` 等待连接关闭归零，无总死线。`stop(seconds, cb)` 的正数参数为 baseLoop 发起停机后的总等待秒数，到期时向剩余连接的 I/O loop 排队强关。`0.0` 直接排队强关并跳过单连接停机动作。负数在调用线程抛 `std::invalid_argument`，重复请求也先做参数校验。
- 最后一条连接移表并排入 `connectDestroyed()` 后，取消总死线并将完成回调排队到 baseLoop。零工作线程时，完成回调排在这次连接清理之后。工作 loop 继续运行，线程池由 Server 析构回收。
- 析构在 baseLoop 线程执行，通常安排在事件分发之外。停接后、没有归 baseLoop 的连接时，也可在 baseLoop 的定时回调中析构。析构使存活标志失效，取消总死线并阻止同批已取出的死线回调访问 Server，尚未执行的停机完成回调随之失效。
- 析构按原有同步屏障强制清理。先停止接入并清理 baseLoop 连接，再等待各工作 loop 的清理及下一轮任务确认，最后回收线程池。工作 loop 不得自行退出。外部引用可能延后 fd 关闭，Server 销毁后不能继续使用其工作 loop 指针，或对保留连接调用需要该 loop 的方法。

## TcpClient

- 构造与析构均在所属 EventLoop 线程，析构安排在事件分发之外。EventLoop 必须比客户端存活更久。`connect()`、`disconnect()`、`stop()` 和 `connection()` 支持跨线程，调用期间须保证客户端与 EventLoop 存活。
- `connect()` 在所属 loop 发起拨号。已有 Connected 连接时沿用该连接，旧连接正在关闭时等待它移除后重拨。每条新连接在上线回调执行前发布，因此回调内 `connection()` 可取得连接副本。连接名称包含客户端名、对端地址和递增序号。
- `disconnect()` 取消拨号及重连，并对已建立的连接执行 `shutdown()`。此前进入输出缓冲的数据继续排空，客户端仍能读取对端回包直到对端 EOF。`stop()` 取消拨号及重连，保留已建立连接的数据收发。
- 首次拨号中的可恢复错误由 Connector 按退避策略重试。`enableRetry()` 默认关闭，启用后，已交接连接意外断开且连接意愿仍有效时自动重拨。关闭期间显式调用 `connect()` 也可在旧连接移除后重拨。`retry()` 和 `enableRetry()` 支持跨线程。
- 三类回调在首次请求 `connect()` 前串行配置，之后在所属 loop 线程配置，并应用于此后建立的连接。默认或空消息回调消费全部可读输入，连接与写完成回调可为空。`setWriteDrainTimeout(seconds)` 默认为 `0.0`，负数抛 `std::invalid_argument`。配置应用于新连接，在所属 loop 线程设置时也同步更新活动连接。
- 客户端接管 fd 后查询两端地址并构造连接。建立失败时撤回发布的连接、移除 Channel 并记录错误，启用重连时检查连接意愿后重拨。正常关闭先完成下线回调，再从客户端移除并排队执行 `connectDestroyed()`。
- 客户端析构使排队的拨号请求失效，同步取消退避、关闭在途 fd 并摘除活动连接的 Channel。保留的 `TcpConnectionPtr` 可延长已交接 fd 的寿命，最后一个引用释放时关闭 fd。EventLoop 销毁后，这些引用仅可用于查询无需访问 loop 的状态或释放。

源码见 [tcpClient.h](../include/netlib/tcpClient.h)。

## HTTP

### HttpRequest

`netlib::http::HttpRequest` 是拥有自身数据的值类型，支持拷贝和移动。跨线程共享同一对象时由调用方同步。`swap()` 交换所有字段，`reset()` 恢复默认值，供 Keep-Alive 连接解析下一条请求时复用。源码见 [httpRequest.h](../include/netlib/http/httpRequest.h)。

- `Method` 与 `Version` 可通过命名空间或 `HttpRequest` 访问。默认方法为 `kInvalid`，版本为 `kUnknown`。`setMethod()` 区分大小写，识别 GET、POST、HEAD、PUT、DELETE，设置失败时将方法恢复为 `kInvalid`。版本字符串对应 HTTP/1.0、HTTP/1.1 和 `UNKNOWN`。
- 路径和查询串分别保存，`setQuery()` 去掉一个可选的前导 `?`，其余字节原样存储。接收时间默认无效。消息体按 `std::string`、`std::string_view` 或显式地址与长度传递时保留内嵌 `\0`，单参数 C 字符串重载以 NUL 为结束符。`appendBody()` 按收到的字节追加消息体，长度为零时允许空指针。
- 指针区间采用 `[start, end)`，调用方须保证指针来自同一有效字符区间。`addHeader(start, colon, end)` 的分隔位置须位于区间内。`NETLIB_ASSERT` 在 NDEBUG 下也检查区间顺序，分隔位置的字符不是 `:` 时返回 `false`。
- 字段名须为非空 HTTP token。头值裁剪首尾空格和 Tab，保留内部 Tab 与 `0x80..0xFF`，拒绝其余 ASCII 控制字节和 `0x7F`。校验失败时原字典保持不变。ASCII 大小写无关的透明比较器允许使用 `std::string_view` 直接查找，`getHeader()` 返回值副本，`hasHeader()` 区分缺失和空值。字段名保留首次插入时的拼写。同名值按添加顺序拼接，`Cookie` 使用 `; `，其余字段使用 `, `。`HttpContext` 负责请求定界及字段的语义与重复限制。字段语法与普通字段合并规则见 [RFC 9110 §5](https://www.rfc-editor.org/rfc/rfc9110.html#section-5)。

### HttpContext

`netlib::http::HttpContext` 持有一条请求的解析状态，可拷贝并存入 `TcpConnection` 的 `std::any`。调用方在所属 I/O loop 中传入连接的输入 `Buffer` 和消息回调时间戳。未收齐的行保留在同一个缓冲区，解析期间由 `HttpContext` 决定消费位置。完成后可用 `request()` 读取或修改结果。源码见 [httpContext.h](../include/netlib/http/httpContext.h)。

- `parseRequest(buf, receiveTime)` 依次推进请求行、头部、定长消息体和完成状态。返回 `true` 表示输入有效，`gotAll()` 表示当前请求已完整解析。请求时间戳取自请求行完成的那次调用。语法或限制违规返回 `false`，错误状态保留至 `reset()`。调用方应结束出错的请求流。
- 请求行以单个 ASCII 空格分隔方法、以 `/` 开头的目标和 HTTP/1.0 或 HTTP/1.1 版本。目标按第一个 `?` 分出路径和查询串。HTTP/1.1 要求恰好一个非空 `Host`，HTTP/1.0 允许省略，两种版本均拒绝重复 `Host`。
- `Transfer-Encoding` 当前一律拒绝。缺少 `Content-Length` 时消息体长度为零。存在时须是可表示为 `std::size_t` 的纯十进制数字，借此拒绝合并后的重复值。消息体按实际到达的字节追加，声明长度只用于校验和计算剩余字节。
- `HttpContext::Limits` 默认限制单行 8192 字节（不含 CRLF）、头部 128 个非空行、消息体 64 MiB。行完整时核对 CRLF 前的字节数，未见 CRLF 时为可能待配对的 CR 保留一个额外字节。`maxBodySize` 为零时只接受空消息体。
- 每次解析只消费一条请求，流水线中的后续字节留在 `Buffer`。处理当前请求后调用 `reset()` 清空请求、计数及错误状态，保留配置上限，再用同一个 `Buffer` 解析下一条。

### HttpResponse

`netlib::http::HttpResponse` 是可拷贝、可移动的 HTTP/1.1 响应值类型。`swap()` 交换全部字段，`reset(close)` 清空状态码、短语、头字段及消息体，并重新设置连接关闭标记。连接关闭标记默认为 `false`，由调用方据此安排实际连接收尾。源码见 [httpResponse.h](../include/netlib/http/httpResponse.h)。

- 初始状态码为 `kUnknown`。`setStatusCode()` 同步恢复该状态码的默认短语，自定义短语可通过 `setStatusMessage()` 设置。短语允许空值、Tab 和 obs-text，遇到其他 ASCII 控制字节或 `0x7F` 时返回 `false` 并保留原值。状态行语法见 [RFC 9112 §4](https://www.rfc-editor.org/rfc/rfc9112.html#section-4)。
- 响应头与请求头共用字段名校验、OWS 裁剪和控制字节检查。`setHeader()` 大小写无关地替换所有同名条目，`addHeader()` 按添加顺序保留同名条目，例如多行 `Set-Cookie`。`getHeader()` 返回第一条，`getHeaders()` 返回全部，`removeHeader()` 删除全部并返回条数。`Connection`、`Content-Length` 和 `Transfer-Encoding` 由序列化规则管理，手动设置或追加这些头会返回 `false`。
- `appendToBuffer()` 要求非空 `Buffer` 及 `100..599` 的状态码，检查在 NDEBUG 下也生效。输出追加到现有数据之后，包含状态行、`Connection`、按需生成的 `Content-Length`、用户头和空行。消息体接口按字节存储，保留内嵌 `\0`。
- 对有正文的状态，`Content-Length` 始终取 `body().size()`，包括空正文和 `Connection: close`。`headOnly` 为 `true` 时保留正常响应的长度并省略正文。`1xx`、`204` 和 `304` 均省略自动长度和正文，仍输出用户头。定界规则见 [RFC 9112 §6.3](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3)。

### HttpServer

`netlib::http::HttpServer` 组合 `TcpServer`。连接建立时把带配置上限的 `HttpContext` 放入连接上下文，请求解析和业务回调在各连接所属 I/O loop 执行。零工作线程时由 baseLoop 处理。业务回调接收本次请求及响应的借用引用和指针，有效期到回调返回为止。多个工作线程可同时调用同一个 handler，由应用同步其共享的可变状态。源码见 [httpServer.h](../include/netlib/http/httpServer.h)。

- 构造、配置、`start()` 和析构均在 baseLoop 线程进行。路由、兜底回调与 `setContextLimits()` 复用 `TcpServer` 的配置检查，首次尝试启动或请求停机后冻结配置，后续配置和启动抛 `std::logic_error`。底层 `TcpServer` 最先析构，完成工作循环清理后再释放路由和回调。`listenAddress()` 返回实际绑定地址，支持端口 `0`。`ipPort()` 保留构造时的配置地址。
- `addRoute(method, path, cb)` 要求有效方法、以 `/` 开头的路径和非空回调，重复注册同一方法和路径会覆盖已有回调。`get`、`post`、`head`、`put`、`del` 提供便捷注册。匹配以请求路径为准，查询串交给 handler。`HEAD` 优先使用显式路由，也可复用同路径的 `GET`，响应保留长度并省略正文。已匹配路径的未注册方法返回 `405`，`Allow` 按 GET、HEAD、POST、PUT、DELETE 排序，有 GET 即包含 HEAD。路径未匹配时调用 `setHttpCallback()` 配置的回调，缺省返回 `404`。 [RFC 9110 §15.5.6](https://www.rfc-editor.org/rfc/rfc9110.html#section-15.5.6)
- HTTP/1.1 初始策略为 Keep-Alive，HTTP/1.0 须显式请求 `keep-alive`。`Connection` 按逗号分词、裁剪空白并忽略大小写，出现 `close` 时初始策略为关闭。响应字段 `closeConnection()` 决定发送后是否半关闭写端。保留连接时按缓冲顺序继续解析，半关闭时丢弃未处理和随后到达的请求字节。 [RFC 9112 §9.3](https://www.rfc-editor.org/rfc/rfc9112.html#section-9.3)
- 语法或解析上限错误返回 `400` 并半关闭写端。业务回调抛异常时记录错误并返回空 `500`，强制设置关闭标记。回调漏设状态码或设置了 `100..599` 之外的状态码时，记录错误并返回空 `500`，保留回调结束时的关闭标记。
- `setThreadNum()`、`setThreadInitCallback()`、`setWriteDrainTimeout()` 与两种 `stop()` 转发到 `TcpServer`。停机请求可跨线程发起，完成回调在 baseLoop 执行。带时限的停机回收仍未关闭的连接，负数时限抛 `std::invalid_argument`。
