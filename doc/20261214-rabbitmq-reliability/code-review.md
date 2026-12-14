# RabbitMQ 可靠性修复：高力度代码评审

**评审日期：** 2026-12-14
**评审对象：** 分支 `fix/20261214-rabbitmq-reliability`（相对 `develop` 的 `4b44cc1`），代码提交 `83d4419`（投递与连接生命周期加固）、`22942ba`（广播消息 TTL 可配置）
**评审方式：** `/code-review high`，评审前先读本目录 [README.md](README.md) 及各阶段记录（`pressure/`、`pressure-refactored/`、`pressure-ten-minute/`、`local-publish-checks/`、`broadcast-ttl/`）
**评审原结论：** 7 项发现（5 项组件代码、2 项测试代码），均未修复；当时为静态阅读，既有测试未覆盖对应窗口。

**修复后状态：** F1–F7 已处理，定点真实 broker 回归、ASan/UBSan、功能、TTL、发送失败及短压测通过。以下“现状/触发路径/评审时状态”保留原评审描述；当前行为与验证见文末“修复结果与验证”。F1 的“连接无限期存活”推断已更正，F2 的坏消息拒绝策略明确保留。

## 发现汇总

| 编号 | 严重度 | 位置 | 问题 |
|---|---|---|---|
| F1 | 高 | `src/rabbitmq/RabbitMQComponent.cpp:788-796`、`850-861` | `remove*` 只 `stop()` 不等待消费线程退出，回调可能 UAF，连接/队列延迟释放 |
| F2 | 高 | `src/rabbitmq/RabbitMQComponent.cpp:125` | `EnvelopeGuard` 对未交付消息也 `reject(requeue=false)`，关闭竞态和回调异常会丢消息 |
| F3 | 中高 | `src/rabbitmq/RabbitMQComponent.cpp:678-686` | `sendReply` 跨锁盲删路由，同 correlation id 的新请求路由被误删，回复静默丢失 |
| F4 | 中 | `src/rabbitmq/RabbitMQComponent.cpp:568` | RPC 服务端在回调前插入 `replyQueueMap_`，异常路径不清理，长跑无界增长 |
| F5 | 中 | `src/rabbitmq/RabbitMQComponent.cpp:723` | 发布连接缓存以含 `ttl_ms` 的完整 properties 为 key，TTL 变化即新开永久连接 |
| F6 | 低 | `test/rabbitmq_test/RabbitMQBench.cpp:143-145` | 声明顺序使回调对象先于组件析构，与注释意图相反 |
| F7 | 低 | `test/rabbitmq_test/RabbitMQTest.cpp:24`、`38` | 同上：`reply` 晚于 `server` 声明，回调可能访问已析构对象 |

行号以评审时的当前工作区为准；修改代码后需重新定位。

---

## F1（高）移除客户端不等待消费线程退出

**位置：** `RabbitMQComponent.cpp:788-796`（`removeExchangeSubscriptionClient`）、`850-861`（`removeRPCQueueClient`）

**现状：** `stop()` 只把 `running_` 置为 false；对象被移入 `retiredSubscriptions_` / `retiredClients_` 后从活动 map 中移除，函数立刻返回。连接与 exclusive/auto-delete 队列要等下一次 `add*` / `set*` 调用顺带执行 `reap()`（`:701`），或组件析构（`:767-778`）才会真正释放。`reap()` 的判断依赖 `ConsumerExitGuard` 在消费线程退出时置位的 `finished_`（`:54-63`）。

**触发路径：**

- tm_kit 图调用 `rabbitmq_removeExchangeSubscriptionClient`（如 `MultiTransportBroadcastListenerRemoveAllSubscriptions`），或 `RabbitMQImporterExporter::LocalI::control("stop")` 在 detached 线程里执行；上层随后销毁 importer 节点。
- 此时消费线程可能仍在 `callback_` 内，lambda 对已析构节点执行 `this->publish(...)`，构成 use-after-free。
- 即使不崩：旧连接和独占队列在无后续 `add*` 时无限期存活；`rabbitmq_threadHandles()`（`:885`）只遍历活动 map，退休线程对绑核/诊断不可见。

**建议：** 让移除成为同步操作——`stop()` 后在锁外等待 `finished_`（条件变量，或带上限的轮询）再返回/回收；若保留异步回收，至少把退休线程继续报告给 `threadHandles()`，并在文档中明确"移除返回后回调可能仍在执行"。注意不能在持有 `mutex_` 时 join：回调内调用 publish 会再去取 `mutex_`，会死锁。

**评审时状态：** 未修复。改动前 map erase 即析构即 join，是硬停止语义；本次"退休列表"设计改变了这一点，但任务记录只写了"退休连接保留到消费线程退出再回收"，没有说明移除返回时机。

---

## F2（高）未交付消息被 `reject(requeue=false)` 丢弃

**位置：** `RabbitMQComponent.cpp:125`（`EnvelopeGuard::~EnvelopeGuard`）；guard 构造点 `:180`（订阅）、`:384`（RPC 客户端）、`:562`（RPC 服务端）

**现状：** 消费循环 `while (running_)`（`:171`、`:375`、`:553`）阻塞在 `amqp_consume_message`（1 秒超时）。收到投递后先构造 `EnvelopeGuard`，只有在 `if (running_)` 成立并执行完回调时才 `ack()`；其余情况析构函数一律 `amqp_basic_reject(..., false)`。

**触发路径：**

1. **关闭竞态：** `remove*`/析构把 `running_` 置 false，消费线程仍在 `amqp_consume_message` 中；此时到达的消息 `hasDelivery()` 为真，guard 构造成功，但 `if (running_)` 为假，消息未交给回调就被 `requeue=false` 拒绝。改动前不发 ack，靠 channel/connection close 让 broker 重投，因此优雅重启时每个 consumer 丢一条在途消息；RPC 服务端则丢一个在途请求，客户端等到超时。
2. **回调异常：** `Throw`/记录策略下回调抛异常，被 `handleConsumerException` 捕获；guard 析构同样 `requeue=false`，消息丢弃。若这是有意的"毒消息防重投"，需要在文档中写明并限定只对已交付消息生效。
3. **ack 失败：** `ack()` 在 `amqp_basic_ack` 失败时抛异常，`settled` 仍为 false，析构随后对同一条投递执行 `reject(requeue=false)`，消息同样丢失。

**建议：** 给 guard 增加"是否已交付给回调"的标志，析构时 `requeue = !handedToCallback`；或按状态区分：未交付 → `requeue=true`，回调成功 → ack，回调异常 → 由策略决定是否 `requeue=false`。ack 失败路径不应再 reject。

**评审时状态：** 未修复。现有 22 组压测的停止阶段恰好没有在途消息，功能回归也没有覆盖"停止瞬间有消息到达"。

---

## F3（中高）`sendReply` 在锁外发布后按 id 盲删路由

**位置：** `RabbitMQComponent.cpp:678-686`

**现状：** `sendReply` 在 `mutex_` 下查找 `replyQueueMap_[data.id]`，释放锁后调用 `publishOnQueue`；成功且为 final 时再重新加锁 `replyQueueMap_.erase(data.id)`。查找与删除不在同一临界区。

**触发路径：** 服务端正在为 id `X` 发布最终回复，客户端重试/推进后发出同 id `X` 的第二个请求（tm_kit 的 correlation id 由调用方提供，允许重复），`run()` 在 `:568` 注册了新路由。`sendReply` 随后照 id 删除，把新路由删掉；第二个请求的回复找不到路由，静默不发送，调用方阻塞到 5 秒过期。

**建议：** 把 erase 放回与查找相同的临界区（先取出路由再发布，发布失败时不删），删除前比较存储的队列名是否仍是本次要回复的队列（或引入代次号），避免误删后来注册的路由。

**评审时状态：** 未修复。原有实现查找和 erase 在同一临界区，本次为"final 回复只在发送成功后删除路由"把两者拆开，引入了窗口。

---

## F4（中）RPC 服务端路由表在异常路径泄漏

**位置：** `RabbitMQComponent.cpp:568`（插入），`:573`（hook 返回 nullopt 时删除），`:684`（final 回复成功时删除）

**现状：** 服务端在调用 `wireToUserHook_` 和 `callback_` **之前**就写入 `replyQueueMap_[corrID]`，只有两个显式分支会删除：hook 返回 `nullopt`，以及 final 回复发送成功。hook、反序列化或用户回调抛出的任何异常都经 `handleConsumerException` 处理后继续消费，条目永久残留。

**触发路径：** 客户端发送畸形 body → hook 或 tm_kit 反序列化在 `run()` 内抛异常 → `Ignore` 策略下记录/忽略并继续。每个失败请求泄漏一个 map 条目和一个过期的 reply 队列名；长跑服务遇到间歇性坏输入时 `replyQueueMap_` 无界增长。

**建议：** 用作用域守卫管理条目（构造时插入，析构时若未交付则删除），或把插入移到 hook 成功之后——注意 `wireToUserHook_` 的异常同样要覆盖。

**评审时状态：** 未修复。失败注入测试只覆盖发布侧本地失败，不覆盖消费侧 hook/反序列化异常。

---

## F5（中）发布连接缓存被 `ttl_ms` 等逐消息属性分裂

**位置：** `RabbitMQComponent.cpp:723`

**现状：** `publishingConnectionNoLock` 以 `l.copyOfBasicPortionWithProperties()` 为 key。该函数（`src/ConnectionLocator.cpp:98-106`）复制 host/port/user/password 和**全部 properties**。`getExchangePublisher` 在建连接前从 locator 解析 `ttl_ms`（`broadcast-ttl` 阶段新增），于是每个不同的 `ttl_ms` 都成为新的连接身份；`publishingConnections_` 只增不减，直到组件析构。

**触发路径：** exporter 的 TTL 按消息或按组变化（例如每条消息重建 locator，或按 slow-consumer 分组配置不同 TTL）→ 每个 TTL 值新建 `OnePublishingConnection`，各自一条 socket、一次 AMQP 握手；动态 TTL 会持续耗尽 FD 和 broker 连接数。TTL 本身是逐消息属性（`props.expiration`），不参与连接参数。

**建议：** 连接 key 只取连接相关字段（host/port/user/password/vhost 及 TLS 配置），从 key 中排除 `ttl_ms` 这类逐消息属性；TTL 继续通过 `publishOnExchange` 的 `expiration` 参数传递。`copyOfBasicPortionWithoutProperties()` 会连 `vhost` 一起丢掉，需显式挑选连接相关属性，或新增一个只保留连接参数的拷贝方法。

**评审时状态：** 未修复。该问题是 TTL 配置进入 locator 后的副作用，与 `broadcast-ttl` 阶段的功能测试无关（测试只用了少量固定 TTL 值）。

---

## F6（低）压测程序回调对象先于组件析构

**位置：** `test/rabbitmq_test/RabbitMQBench.cpp:143-145`

**现状：** 第 142 行注释写"Components die before captured callback state"，但声明顺序是 `Component receivers, senders, server;`（`:143`）→ `requesters`（`:144`）→ `replier`（`:145`）。局部变量按声明逆序析构，因此 `replier`、`requesters` 先于 `server` 销毁，与注释相反。

**触发路径：** teardown 期间仍有请求投递（drain 超时前发出的掉队请求、重投、慢回包）→ `server` 的消费线程解引用已析构的 `std::function` → UB/退出崩溃。

**建议：** 把 `replier` 和 `requesters` 的声明移到 `Component` 之前（它们只捕获提前声明的局部状态），使组件最后析构；或把回调容纳在一个先于组件销毁的作用域对象里。改完确认注释与顺序一致。

**评审时状态：** 未修复。测试通常能正常退出，问题只在退出窗口有残留投递时出现。

---

## F7（低）功能测试同类的析构顺序问题

**位置：** `test/rabbitmq_test/RabbitMQTest.cpp:24`（`C subscriber, publisher, server, client;`）、`:38`（`std::function<void(bool, ByteDataWithID &&)> reply;`）、`:40`（`request`）

**现状：** `reply` 声明在 `server` 之后，析构时先于 `server`/`client` 销毁；`request` 同理晚于 `client`/`server`。

**触发路径：** `main` 返回时 `prefix.rpc` 队列里仍有请求（例如 `invalid` 请求，或同一 prefix 上次运行的残留），`server` 的消费线程执行 `reply(true, ...)`，访问已析构的 `std::function`。

**建议：** 调整声明顺序，让 `std::function` 与其它被捕获状态先于组件声明，或给组件单独包一层作用域。

**评审时状态：** 未修复。属于测试退出路径，不影响被测组件结论。

---

## 与既有设计决策的关系

- **退休连接**是本次为避免"回调执行中被析构"引入的设计，方向正确；F1 指出的是"移除返回时线程可能仍在回调"这一语义缺口，以及退休线程不可见，不是要回到"锁内析构"。
- **ACK 语义**已在任务 README 中写明"ACK 仅表示交入数据流"；F2 关注的是**未交入数据流**的消息被 `requeue=false` 丢弃，与上述语义不冲突。
- **不自动重连、发布仅检查本地返回值**是用户明确要求，本次评审没有提出异议；F3/F4 属于路由簿记，与 confirm 移除无关。
- **TTL 默认不设置**是 `broadcast-ttl` 的需求；F5 是该配置进入 locator 后对发布连接缓存的副作用。

## 评审范围与限制

- 评审为静态阅读加源码行号核对，未运行 ASan/UBSan，也未构造并发移除、回调抛异常、同 id 重发的复现程序。
- 既有 10/20 分钟压测、TTL 回归、失败注入均通过，但它们不覆盖上述窗口，不能据此认为这些问题不存在。
- F1、F2 涉及"移除即硬停止""关闭时重投"的语义取舍，修复前应与任务负责人确认期望行为；F6、F7 是测试代码，改动成本低。

## 修复顺序建议

1. F1、F2——生命周期与消息丢失，直接影响上层使用。
2. F3、F4——RPC 路由竞态与泄漏，影响长跑服务。
3. F5——连接缓存按连接参数收敛，避免 FD 增长。
4. F6、F7——测试声明顺序，顺手修正。

修复后需要重跑 `test/rabbitmq_test/run_tests.py`（功能回归）、`run_bench.py --quick`（短压测）；F1、F2 改动后建议补两个用例：移除后立即销毁节点、回调抛异常后消息被重投。

## 相关文档

- [任务记录 README](README.md)
- [完整压测报告](pressure/REPORT.md)
- [重构后压测报告](pressure-refactored/REPORT.md)
- [10 分钟全矩阵报告](pressure-ten-minute/REPORT.md)
- [广播 TTL 结果](broadcast-ttl/TTL.json)
- [传输参考：RabbitMQ](../../../tm_kit_reference/tm_transport/03-transports/rabbitmq.md)


## 修复结果与验证（2026-12-14）

| 编号 | 修复结果 | 验证证据 |
|---|---|---|
| F1 | 外部订阅移除在锁外等待线程；共享RPC移除等待该客户端回调，最后一个客户端再等待线程。自身移除避免自等待，退休线程在完成前参与threadHandles诊断。普通/typed importer的control stop不再detached，等待期间释放其自身mutex。 | 阻塞回调验证remove/stop未提前返回；回调重入组件API不死锁；移除后销毁节点；共享连接剩余客户端继续工作；订阅/RPC自身移除无死锁且诊断可见。 |
| F2 | guard默认未交付为requeue=true；进入hook/回调后明确按防毒消息约定discard；成功回调即使已stop仍ACK；ACK发送失败强制结束消费连接，不再追加reject。 | 截留consume返回制造stop窗口：回调次数0、捕获requeue=true；注入ACK失败，在Ignore下仍关闭连接且没有reject。hook空值/异常、callback异常显式不重投。 |
| F3 | 每次请求持有独立shared route对象；final发送成功后仅删除同代次条目，避免同队列同id也被误删。 | 先发送旧final，阻塞其publish返回；旧回复已到达后同回复队列复用id，注册新请求；再释放旧publish，新final仍被正确投递。 |
| F4 | hook成功后才登记路由；callback任意异常清理本次代次，保护后来的路由；保留正常未final的业务路由。 | 24个hook异常/过滤/callback异常请求结算后，对各id尝试回复，捕获实际publish调用数为0。 |
| F5 | key规范化为host/port/user/password及vhost（缺省等同/），TTL与其他非连接属性不再分裂发布连接。TLS仍由同一环境组件按host/port选择。 | 100个TTL及显式默认vhost共用1条新发布连接；不同vhost不会错误复用；原TTL回归继续验证同连接下每个发布函数的expiration。 |
| F6 | requesters/replier先声明，组件后声明，因此组件先析构；注释与实际一致。 | 压测worker普通及ASan/UBSan短矩阵通过，退出无诊断。 |
| F7 | reply/request回调对象先于组件声明。 | 功能程序普通及ASan/UBSan真实broker回归通过，退出无诊断。 |

### 对原结论的更正与边界

- F1：原实现的ConsumerExitGuard已经在线程退出时关闭连接并释放exclusive队列，不必等待reap。原“无后续add时连接无限期存活”推断不准确；退休C++对象及joinable线程句柄可能保留，真正高风险是remove返回时callback仍执行。现已恢复普通调用的同步边界。
- 自身回调移除仍是明确例外：当前回调必须返回后才能销毁其捕获对象；不等待自身线程。threadHandles沿用每locator一个handle的既有类型，相同locator同时存在时活跃条目优先，不能将其视为无去重的完整线程列表。
- F2不是“所有异常都重投”：继续保留既有坏消息策略。hook拒绝/抛异常和callback异常会reject(requeue=false)，Ignore下不会毒消息循环；关闭前未处理消息才重入队，ACK失败仅通过连接关闭处理不确定投递。未更改公开ExceptionPolicy值。
- requeue不保证exclusive队列关闭后仍保留消息，临时广播订阅依旧没有离线补发保证。ACK仍表示交入数据流，不能覆盖后续异步业务处理失败。
- F3防止新路由被旧final清除，不意味着协议可以区分任意并发的同id独立请求。测试复用发生在旧回复已经抵达后，且复用了同一个回复队列。
- F4原文中的持续消费/无界增长主要适用于Ignore，其他读策略会停止消费。修复清理组件可见的同步hook/callback异常，不给业务正常未final的路由增加任意超时；下游异步拒绝/无回复仍需上层结束请求。
- 本轮没有重跑10/20分钟长压测，不把既有压力报告当成本次修改后的全量验证。

### 构建与测试

加载build-common/build-env-setting.sh后，以ninja -j4构建以下release目标：

- rabbitmq_review_test、rabbitmq_review_sanitized；sanitizer仅直接编译本项目组件和ConnectionLocator，不修改第三方库。
- rabbitmq_test、rabbitmq_ttl_test、rabbitmq_publish_failure_test、rabbitmq_bench。
- rabbitmq_test_sanitized、rabbitmq_bench_sanitized。

本机RabbitMQ 3.13.7，AMQP guest；管理账户从环境变量读取。ASAN_OPTIONS=detect_leaks=1:halt_on_error=1，UBSAN_OPTIONS=halt_on_error=1。执行命令及用例说明见[test README](../../test/rabbitmq_test/README.md#code-review-regressions)。

8项运行全部通过：定点评审回归（普通/sanitized）、功能（普通/sanitized）、TTL、发送失败、短压测（普通/sanitized）。原始结果位于[review-fixes/](review-fixes/)。这里的sanitizer通过是所执行用例的结果，不是对所有可能退出交错的穷尽证明。

## 后续10分钟全矩阵验证（2026-12-14）

在修复版本565d280上执行release完整10分钟档位：21:24:27–21:34:35，10分8秒，22/22通过。总发送9,660,720条、投递18,075,690次，损坏/重复/序号缺口0，完整作用域排空及队列退出清理通过。4分钟混合稳定性进程FD/线程及末分钟RSS稳定。

这是修复后对上节短压测的补充，不改变既有定点回归及sanitizer的范围说明；未重新执行20分钟档位。[报告与原始结果](review-ten-minute/REPORT.md)。
