# tm_transport 任务文档索引

## 任务列表

- [ShmSeqlockComponent 系统测试](20261113-shm-seqlock-system-test/README.md) — 2026-11-13 起，功能/异常验收完成：core 778/778、夜间重复 15,560/15,560、图 192/192、Heartbeat 30 PASS+3 风险探测、基线 4/4；资源 18/19（DEF-1 已知限制，不修复）。性能完成 staged 基线、饱和、50%/90% 和全量 1200 配置矩阵（零丢失）。2026-11-14 09:09 至 11-16 09:50 完成 10 lane 多路稳定性（48.7h，用户确认时长足够后停止）：10/10 PASS，总发送 37.67B 条，corrupt/dup/ooo 全 0，资源无增长（ΔRSS/FD/线程/映射=0）。跨 NUMA 补充：性能 80 轮全部 PASS（跨节点 spin p50 +36–52%、饱和吞吐 −34%），1h 稳定性 4/4 lane PASS、零丢失、资源零增长。图/MultiTransport 性能 60 轮全部 PASS：10k 条/s 零丢失，饱和时 1 监听端 0.52–0.59M 条/s、4 监听端有损（按设计）。单配置 2h/24h soak、推送与参考文档同步未执行。**测试报告：** [REPORT.md](20261113-shm-seqlock-system-test/REPORT.md)（功能、效率、稳定性，含未覆盖场景清单）。

- [ShmSeqlockComponent 默认参数调整](20261116-shm-seqlock-defaults/README.md) — 2026-11-16 完成：基于上述系统测试报告把默认 `slotSize` 1000→2048、`layout` inline→inline-premark、`writerLock` false→true（显式 `writerLock=false` 仍可强制关锁）。新增 `shm_seqlock_test defaults` 回归验证默认值；并发测试"无锁"探针改为显式关锁，保住未加锁路径的覆盖。

- [ShmSeqlockComponent 读端 join 默认改为 next](20261116-shm-seqlock-join-default/README.md) — 2026-11-16 起：默认 `join` latest→next（只交付加入之后发布的消息），fetch-first/心跳发现随默认变 next；`defaults` 回归新增 join=next 校验。

- [IPC Transport 并发测试](20261103-ipc-concurrency-test/README.md) — 2026-11-03，为 shm_seqlock、shm_cursor、aeron_ipc、shared_memory_broadcast 四种 IPC transport 新增系统性并发测试程序，覆盖进程内多线程读写、多进程读写、graph 场景等 10 类测试。

- [IPC Transport 并发 Bug 修复](20261103-ipc-concurrency-bugfix/README.md) — 2026-11-03 至 2026-11-04，基于并发测试结果修复三类 bug：shm_seqlock 计数器数据竞争、shared_memory_broadcast publisher 侧 SIGSEGV、aeron_ipc untethered 读端 term 重用导致数据损坏。

- [ZeroMQ 通过 ConnectionLocator 配置 HWM](20261105-zeromq-hwm-locator/README.md) — 2026-11-05，ZeroMQ 传输支持通过 locator 属性 `hwm`/`sndhwm`/`rcvhwm` 配置高水位，非法值抛 `std::invalid_argument`。

- [IPC Transport 内部线程绑核](20261112-ipc-thread-affinity/README.md) — 2026-11-12 至 2026-11-13 完成：各 IPC transport 组件新增 `xxx_setThreadCpuLease` 注入接口，locator 属性 `cpu`/`senderCpu`/`driverCpu` 经 provider 复用 infra 的 `ThreadCpuLease` 绑核；新增 `test/ipc_thread_affinity_test`（287 项检查全通过），并顺带修复 singlecast/smb detach 后句柄失效与 smb 取消订阅的 use-after-free。

- [aeron_ipc untethered 超时默认值改回 10ms](20261113-aeron-untethered-defaults/README.md) — 2026-11-13 完成：`05962f6` 把 `untetheredWindowLimitTimeoutMs`/`untetheredLingerTimeoutMs` 默认值改为 2s，导致一个慢读者让发布者在 `backPressure=drop` 下周期性丢光所有读者的消息（aeron test3 失败）；默认值改回 10ms，正确性由既有的帧头复检（`overrun`）保证。

## 任务关系

并发测试任务（20261103-ipc-concurrency-test）发现了并发 Bug，由并发 Bug 修复任务（20261103-ipc-concurrency-bugfix）解决。两个任务文档互相关联。

- [RealTimeApp threaded handler 执行器优化（主记录在 tm_infra）](../../tm_infra/doc/20261105-realtime-threaded-executor/README.md) — 2026-11-05 起，进行中：第二阶段执行器抽象重构。tm_infra 的 ThreadedHandlerBase 改为可替换执行器；本仓库新增 `test/threaded_handler_transport_test`，以 JsonRESTClientFacility（直接继承 ThreadedHandler）在默认执行器与共享线程池执行器下做端到端回归。


- 2026-11-09：[执行器实现分层](../../tm_infra/doc/20261105-realtime-threaded-executor/executor-layering.md)：共享池接入测试切换到basic头文件和命名空间。

- [修复条件变量无谓词 1ms 轮询等待（主记录在 tm_basic）](../../tm_basic/doc/20261117-fix-cv-1ms-poll/README.md) — 2026-11-17 完成：`GrpcClientFacility::waitForStart` 从 `wait_for(lock, 1ms)` 改为带谓词阻塞 `wait`。

- 2026-11-18：[数据库轮询导入器停止评审修复](20261118-db-poll-stop/README.md)。重复导入器支持取消轮询等待，SQLite 验证首轮和实例隔离。

- [RabbitMQ ACK、发布确认与生命周期修复](20261214-rabbitmq-reliability/README.md) — 2026-12-14 起，进行中；初步实现及直接 API 测试已编译，实际 broker 测试受网络沙箱阻塞，完整压测和上层集成验证待完成。
- 2026-12-14：[RabbitMQ完整压测报告](20261214-rabbitmq-reliability/pressure/REPORT.md) — release本机broker运行20分21秒，22/22组通过，约518万发送/1109万投递，零损坏/重复/序号缺口；含10分钟双进程混合稳定性和资源观测。
- 2026-12-14：[RabbitMQ代码可读性整理](20261214-rabbitmq-reliability/README.md) — 拆分发布确认与压测编排，集中资源清理、管理认证和异常处理；release重建、真broker功能回归及短压测通过，历史负载配置与Markdown输出一致。
- 2026-12-14：[RabbitMQ重构后完整压测重跑](20261214-rabbitmq-reliability/pressure-refactored/REPORT.md) — 20分22秒、22/22组通过，约518万发送/1109万投递，零损坏/重复/序号缺口；10分钟广播/RPC吞吐与首轮接近，保留逐组尾延迟差异及完整资源数据。
- 2026-12-14：[RabbitMQ移除publisher confirm](20261214-rabbitmq-reliability/README.md) — 保留用户排版，发布仅检查本地返回值；删除确认等待/超时及不可路由检测。真broker功能回归、12场景本地发送失败注入和短压测通过。
- 2026-12-14：[RabbitMQ 10分钟全矩阵与提交历史整理](20261214-rabbitmq-reliability/pressure-ten-minute/REPORT.md) — release构建，最终10分6秒、22/22通过；保留首次21/22及复核记录；当前功能分支整理为develop之上的单个提交，原历史留本地备份。
- 2026-12-14：[RabbitMQ广播TTL优化](20261214-rabbitmq-reliability/README.md) — 默认不设置消息TTL，发布端ttl_ms可指定毫秒值，0禁用；真broker暂停消费2.2秒、多队列/显式过期/参数边界/hook/队列TTL及回归短压测通过。
- 2026-12-14：[RabbitMQ 可靠性修复代码评审](20261214-rabbitmq-reliability/code-review.md) — `/code-review high` 评审 83d4419、22942ba，7 项发现（现已修复，见同日后续记录）：消费端移除不等待线程退出（UAF）、未交付消息 requeue=false 丢弃、RPC 路由删除竞态与异常泄漏、发布连接缓存被 ttl_ms 分裂、两处测试析构顺序；现有压测未覆盖对应路径。
- 2026-12-14：[RabbitMQ评审F1–F7修复](20261214-rabbitmq-reliability/code-review.md#修复结果与验证2026-12-14) — 同步移除/importer stop、结算状态、RPC代次及异常清理、连接key和测试析构顺序；8项真实broker回归含ASan/UBSan通过，原始评审与验证限制保留。
- 2026-12-14：[RabbitMQ评审修复后10分钟压测](20261214-rabbitmq-reliability/review-ten-minute/REPORT.md) — 565d280 release，实际10分8秒、22/22通过，966万发送/1808万投递，零损坏/重复/序号缺口；排空、队列清理和混合稳定性资源检查通过。

- [固定 Boost.Interprocess segment_manager ABI](20261215-boost-interprocess-segment-manager-abi/README.md) — 2026-12-15 完成：Boost 1.87 起 `segment_manager` 换新实现（ABI 2，布局与 1.86 及更早不兼容），而共享内存链把 `segment_manager` 放在共享段里，跨进程必须统一。tm_transport 用 `add_global_arguments` 给自身全部目标加 `-DBOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=1`，并经 `pkg.generate(extra_cflags)` 写进 `tm_kit_transport.pc` 传播给下游；头文件另加 `#ifndef` 兜底，并在宏最终不为 1 时 `#error`（含"先包含 boost 头"的情况）。验证：release 全量重编 71/71 编译单元带宏、pkg-config 展开含宏、跨进程 writer/reader 读写一致；反向测试显示 ABI 2 读端 attach ABI 1 段时静默读到空链。**升级注意：旧共享段需删除重建。**
