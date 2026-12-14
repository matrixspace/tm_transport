# RabbitMQ ACK、发布错误与生命周期修复

**任务开始时间：** 2026-12-14
**任务结束时间：** 2026-12-14
**状态：** 完成
**分支：** `fix/20261214-rabbitmq-reliability`

## 背景
消费端漏 ACK、匿名队列残留、异步发布错误判断不正确及退出生命周期风险。
## 方案
回调返回后 ACK；发布仅检查 amqp_basic_publish 本地返回值，不使用 confirm/mandatory；致命消费错误停止报告；临时队列 exclusive/auto-delete；锁外回调和停止、失效 requester。
## 代码改动
组件实现及头文件、RabbitMQ 功能/失败注入/压力测试程序与脚本；具体变更和验证见各阶段记录。
## 测试与验证
本机管理接口初步探测被沙箱 Operation not permitted 拒绝；不得将环境阻塞报告为通过。
## 兼容性与注意事项
ACK 仅表示交入数据流。发布成功仅表示本地发送未报错，不保证 broker 接收或路由成功；遵循原有 ExceptionPolicy，不自动重连。
## 相关文档
[传输参考](../../../tm_kit_reference/tm_transport/03-transports/rabbitmq.md)

## 2026-12-14 实施进度（未验收）
- 已实现消费 ACK/拒绝、envelope/构造失败清理、致命消费错误停止、匿名 exclusive/auto-delete 队列。
- 发布连接启用 confirms，检查 publish 返回值，RPC mandatory，处理 return/NACK/超时；请求发送失败回滚，final 回复确认后删除路由。
- 回调移到客户端锁外；客户端 requester 使用 weak_ptr；退休连接保留到消费线程退出再回收；析构先停止消费端再销毁发布连接。
- release 库构建通过（`source build-common/build-env-setting.sh` 后 `ninja -j4 -C tm_transport/builddir_release src/libtm_kit_transport.a`）。
- 直接 API 测试程序以 GCC 15、C++17、-O2 编译链接通过；Python runner 语法检查通过；git diff --check 通过。
- 真实 AMQP 测试无法连接 127.0.0.1:5672；HTTP 管理接口返回 Operation not permitted。runner 结果为 blocked，未运行压力测试，未确认本机 broker 版本或状态。
- 初始测试覆盖二进制广播、RPC final、停止 requester、mandatory 不可路由；stress 目前仅为重复 smoke 测试，不替代计划的完整压测矩阵。

## 尚未完成与风险
- 尚未开发完整上层图/多线程/回调内移除、故障协议桩和 ASan/UBSan 验证。
- 尚未完成 broker unacked/匿名队列/RSS/FD 指标验收及约20分钟完整压力测试。
- 历史 confirm 实现的 basic.return 同步读取截止时间问题：该路径已随用户要求移除 confirm 一并删除。
- 组件析构与外部管理 API 并发调用仍要求调用方停止使用组件；不支持在组件自身回调内析构。
- 未合并、未推送、未同步参考文档；需要完成上述工作后才能标记完成。

## 管理账户补充验证
- 用户确认本机已开启 management 插件，并提供独立管理账户；AMQP 测试仍使用 guest。
- runner 支持从 RABBITMQ_MANAGEMENT_USER / RABBITMQ_MANAGEMENT_PASSWORD 读取管理账户，不将账户值写入仓库。
- 使用用户提供的管理账户再次只读探测 /api/overview，仍返回 Operation not permitted；请求尚未进入 HTTP 认证阶段，当前阻塞不是账户密码错误。

## 网络恢复后的真实 broker 回归
- 当前会话网络已启用；127.0.0.1:5672 TCP 连接成功，管理接口认证成功，broker 为 RabbitMQ 3.13.7。
- 加载 workspace build environment 后执行 `ninja -j4 -C tm_transport/builddir_release test/rabbitmq_test/rabbitmq_test`，当前分支 release 测试目标构建通过。
- 运行 `test/rabbitmq_test/run_tests.py builddir_release/test/rabbitmq_test/rabbitmq_test`，管理凭据通过环境变量传入，AMQP 使用 guest。
- 当前源码真实回归 PASS：广播 100 条、RPC 回复 100 条；包含停止 requester 和 mandatory 不可路由断言。runner 完成临时订阅队列检查及本轮 RPC 队列清理；进程运行约 2.09 秒。
- 本次只解除网络阻塞并重试现有回归；完整测试矩阵和约20分钟压力测试仍待完成，任务状态保持进行中。

## 完整压测实施开始
- 用户要求执行完整压测；原 stress 仅重复 smoke，先新增参数化负载 worker 与资源监测脚本。
- 计划 release：64B/1KiB/64KiB，广播 1/4 发送线程和 1/4 订阅者，RPC 1/4 发送线程和 1/16 客户端、在途窗口1/64；短矩阵、阶梯/饱和、10分钟双进程混合稳定性，总约20分钟。
- 单调时钟测量发送到回调的延迟；验证序号、路由ID及二进制内容；记录采样延迟与/proc进程资源、broker队列指标。只操作唯一前缀资源。
- 压测预检发现 RPC 逻辑客户端共用 locator 回复队列；修正监测预期为请求/回复两个队列，并让生产者轮转使用全部逻辑客户端。初轮功能计数已零丢失，脚本将错误的队列数量预期判为失败，未将该次记录标记通过。

## 完整压测完成（2026-12-14）
- release目标 `test/rabbitmq_test/rabbitmq_bench` 构建通过；真实broker 20分21秒，22/22组PASS。
- 总发送5,178,307条，总接收/投递11,093,713条，损坏/重复/序号缺口全0；完整作用域排空审计22/22通过，无观察到的匿名队列残留。
- 10分钟双进程混合稳定性：广播2738条/s、RPC3939次/s；worker FD/线程稳定，末一分钟RSS稳定。宿主broker /proc不可见，CPU缺失，末段通过management补采资源，限制详见报告。
- [完整报告与复现命令](pressure/REPORT.md)，含原始JSON、broker补采和逐组日志。
- 这完成了本轮压力测试交付；主任务中上层图/故障注入/sanitizer验证等未完成项仍保留，不据此将整个修复标记完成。
- 压测实现与结果提交：`f8a989c`（分支 `fix/20261214-rabbitmq-reliability`）；提交后补充运行日志及本条commit关联。
- 管理资源fallback及严格排空采样规则更新后，额外执行 `run_bench.py --quick`，广播/RPC两组均PASS（该预检不计入22组正式结果）。

## 可读性整理开始
- 用户要求优化程序易读性；追加到同一任务，不改变公开API、消息协议或测试判定标准。
- 重点：发布确认状态机拆分、重复RAII/异常处理具名化；压测worker的payload/延迟采样分离；Python压测脚本按启动/采样/验收/编排拆分并使用main入口。
- 验证采用release重建、真实broker功能回归和短压测预检；原20分钟压测历史结果保留，不当作重构后重新执行的结果。

### 可读性整理完成（2026-12-14）
- `RabbitMQComponent.cpp`：具名的 ConnectionGuard / ConsumerExitGuard 替代重复的void指针deleter；集中消费异常策略；发布确认拆为发送、退回消息体清理和确认等待，注释说明协议同步及失效边界。使用仓库.clang-format格式化。
- 压测C++：分离参数解析、payload生成/校验及有界延迟采样，保持命令行、结果JSON和采样策略不变；功能测试按仓库格式整理。
- Python：管理认证集中到ManagementClient；负载矩阵、worker启动/监测/验收/编排分离，脚本都有main入口，移除导入时执行测试的副作用；汇总脚本按报告章节拆分。
- release验证：加载build-common环境，`ninja -j4 -C tm_transport/builddir_release test/rabbitmq_test/rabbitmq_test test/rabbitmq_test/rabbitmq_bench`通过。
- 真broker功能回归：`run_tests.py` PASS，广播100/100、RPC100/100；包含停止requester与不可路由检查。
- 短压测：`run_bench.py --quick`两组PASS；广播8182发送/32728投递、RPC11625请求/回复，损坏/重复/序号缺口全0，排空unacked=0且队列清理通过。
- 对照正式历史RESULTS.json，重构后的workload_groups生成的22组阶段/参数逐项一致；历史JSON重生成Markdown使用cmp逐字一致。所有Python文件语法检查及git diff --check通过。
- 本次仅可读性重构，未重跑20分钟完整压测；此前完整压测原始结果未改动。公开API、发送确认策略、ACK边界、负载窗口及验收条件保持不变。主任务其余验证缺口仍保留。
- 可读性整理提交：`50b427d`，分支 `fix/20261214-rabbitmq-reliability`；本条记录以紧随其后的doc提交关联。

## 重构后完整压测重跑开始
- 用户要求重跑完整压测，目标为可读性重构后的当前分支（代码提交50b427d、记录提交b8b7d4e）。
- 加载build-common环境，以ninja -j4确认release worker为最新；使用与首轮相同22组配置，保留独立结果并比较吞吐、采样延迟和资源变化。
- 本轮runner全程按完整作用域判断排空，并在宿主broker /proc不可见时通过management采集节点资源；不覆盖或改写首轮压力测试历史结果。

### 重构后完整压测重跑完成（2026-12-14）
- 19:25:23–19:45:45，20分22秒，release真实broker，22/22组PASS；5,179,165发送/11,090,293投递，损坏/重复/序号缺口全0。
- 所有组完整队列作用域排空有效，unacked=0，匿名队列无残留；结束后二次检查所有已观察测试队列均已清理。
- 混合稳定性10分钟：广播2738.75条/s、RPC3943.66次/s，与首轮分别相差+0.024%/+0.121%；FD/线程及末分钟RSS稳定。部分短矩阵p99升高，报告保留差异，不将单次运行作为统计显著性结论。
- 本轮未修改源代码；历史首轮结果保留。[本轮报告](pressure-refactored/REPORT.md)、[逐组对比](pressure-refactored/COMPARISON.md)及原始JSON/版本信息/日志均已保存。
- 本次重跑需求完成；主修复任务其他尚未覆盖的验证项保持原记录状态。

## 移除publisher confirm开始
- 用户要求在当前自行格式化的代码基础上移除confirm，仅在amqp_basic_publish返回失败时报告。当前git工作区干净，保留现有排版，不整体格式化。
- 删除confirm.select、序列号/等待/超时和basic.return配套处理，RPC也改为mandatory=false；按现有ExceptionPolicy抛出/记录/忽略本地发送错误。不以异步路由失败作为本地publish失败。
- 公开API不变；移除本任务新增的publish_confirm_timeout_ms配置说明。历史确认模式压力测试记录保留为历史，不套用于新模式。
- 调整真实broker回归断言；新增链接包装注入本地发送失败，验证pub/sub、RPC请求/回复各异常策略及后续发送。验证后更新结果。
- 失败注入runner初次将4个按策略命名的RPC队列误判成订阅队列残留（binary本身PASS）；修正runner的具名队列作用域和清理规则后复测，不修改组件来规避测试。

### 移除publisher confirm完成（2026-12-14）
- 在用户当前格式化版本上定点修改，无整文件格式化、无撤销用户改动。发布只检查amqp_basic_publish返回值；失败消息包含amqp_error_string2原因，继续遵循Throw/记录/Ignore策略，不因一次本地失败额外设置永久停止标记。
- 删除confirm.select、序号、ACK/NACK等待、确认超时属性解析及basic.return消息体读取；广播和RPC都使用mandatory=false。RPC请求本地发送失败仍回滚映射，final回复本地发送失败保留路由供调用方再次发送；本地发送成功不代表broker已接收或路由成功。
- release构建：加载build-common环境后，ninja -j4构建rabbitmq_test、rabbitmq_bench及rabbitmq_publish_failure_test均通过。nm确认组件object不再引用amqp_confirm_select、amqp_read_message、amqp_simple_wait_frame相关函数。
- 本机RabbitMQ 3.13.7、AMQP guest：run_tests.py功能回归100广播/100RPC PASS，缺失目的队列本地发送不再抛不可路由异常。
- run_tests.py --publish-failure PASS：4种策略×广播/请求/回复，共12个失败注入场景，均验证后续真实发送成功；两种记录错误策略合计6条错误日志，Ignore无日志，Throw带本地错误原因。runner正确区分本轮4个命名RPC队列并清理。
- run_bench.py --quick 两组PASS：广播27320发送/109280投递、RPC74245请求/回复，损坏/重复/缺口全0，完整作用域排空和队列清理通过。这是3秒短预检，不是20分钟完整压测，不以此宣称稳定性能。
- [功能结果](local-publish-checks/FUNCTIONAL.json)、[失败注入结果](local-publish-checks/FAILURES.json)、[短压测结果](local-publish-checks/QUICK.json)已归档。先前confirm模式完整压测历史保持不变，不能作为当前模式的完整压力验证。
- 公开函数签名不变。新的失败测试和runner调用方式见test/rabbitmq_test/README.md；本轮移除需求完成，主任务其他验证缺口仍沿用原记录。
- 移除publisher confirm的实现和测试提交：`edc9247`，分支 `fix/20261214-rabbitmq-reliability`；后续doc提交仅关联该commit。

## 分支历史整理与10分钟快速全矩阵验证开始
- 用户要求把当前分支相对develop的提交整理为一个简洁提交，同时构建并执行内容与20分钟一致的10分钟压测。
- 起点55fb226，base为develop的4b44cc1，共10个提交，工作区干净。已建本地备份分支backup/20261214-rabbitmq-before-squash，保留用户既有格式与所有历史结果。
- 新增10分钟时长档位：仍22组、相同消息大小/并发/窗口/阶梯速率；warmup每组2s、matrix每组8s、step每组12s、双进程soak240s，其余排空/采样/队列清理标准不变。计入固定清理开销约10分钟。
- 验证完成并更新文档后，再把当前功能分支合并为base上的单个提交；不修改develop/master，不向远程强推。
- 第一轮10分钟档位运行结束，消息校验22/22通过，但整体21/22：混合广播最终完整作用域management采样仍为unacked=2（243s/245s），之后关闭队列时计数归零。未把关闭后的零值当通过，保留失败原始数据。
- 组件无ACK错误日志、worker完整投递且所有队列仍存活；正在验证6秒固定观察窗口是否不足以覆盖management统计刷新。计划仅延长混合阶段停载观察到15秒，不改变实际负载或通过条件；验证后重跑全矩阵。
- 延长观察的并行20秒探针通过：广播180980发送/723920投递、RPC472342次，全部完整；所有队列存活时22.5s后unacked持续0至34.7s。此探针不足以直接证明首轮2条计数的原因，继续完整重跑，不把首轮判定改为通过。

### 历史整理与10分钟全矩阵验证完成（2026-12-14）
- release构建通过；保留相同22组参数的10分钟档位，实际10分6秒（20:13:51–20:23:57），22/22 PASS。9,544,171发送/17,682,268投递，损坏/重复/缺口0，完整作用域排空、队列清理均通过。
- 第一轮21/22的原始记录未覆盖；混合阶段观察从6秒延长到15秒后先短探针复核、再完整重跑通过。未据此确证第一轮的根因为管理缓存，未把队列关闭当作排空成功。
- [完整报告](pressure-ten-minute/REPORT.md)含第一次失败、探针和最终结果；新参数和复现命令见测试README。两种完整档位只改变负载时长，均保留所有场景和判定标准。
- 当前功能分支将相对develop基线4b44cc1保留一个最终提交，包含本次代码、测试和记录；最终提交号通过当前分支git log -1获取，避免在提交内容内自引用hash。生产组件源码与用户原版本完全一致。
- 历史记录中的旧commit号作为阶段标识保留，可在本地备份分支backup/20261214-rabbitmq-before-squash追溯。没有修改develop/master，也未远程强推。主任务未覆盖的其他验证项仍保持原记录状态。

## 广播TTL优化开始
- 用户希望降低因慢消费者导致的消息过期；移除广播固定1秒TTL，新增发布端locator属性ttl_ms，默认/0不设置expiration，正整数指定毫秒数。RPC请求5000ms不变，函数签名不变，不新增confirm。
- 与本机RabbitMQ 3.13.7官方rabbit_misc:check_expiry一致，正数上限315360000000ms（10年）；拒绝负数、空串、非纯数字、溢出和超范围。解析在建立发布连接之前进行，避免非法配置留下连接。
- 官方TTL语义：expiration=0表示尽量立即投递，不是永不过期，因此ttl_ms=0通过不发送expiration属性实现；队列/策略TTL依然生效。来源：https://www.rabbitmq.com/docs/ttl 及 rabbitmq-server v3.13.7 rabbit_misc.erl / rabbit_basic.erl。
- context7未找到rabbitmq-c，按仓库fallback要求由只读子agent核对官方basic_get/read_message调用顺序。验证将使用真实无消费者队列持有消息，覆盖快/慢队列、默认不失效、显式过期、hook、参数边界及队列TTL仍生效。

### 广播TTL优化完成（2026-12-14）
- `ttl_ms`只在getExchangePublisher创建发布函数时解析，默认/0不发送expiration，正数设置毫秒TTL；范围0..315360000000，符合本机3.13的十年上限，非法配置在连接建立前拒绝。每个发布函数捕获自己的TTL，支持hook；RPC请求TTL5000ms原样保留。
- 默认语义从固定1秒改为不设置发布端TTL；需要旧行为应显式ttl_ms=1000。队列/策略TTL仍有效，不提供离线补发或持久订阅保证。
- 生产代码定点修改，保留用户现有格式；公开签名、无confirm策略、ACK/线程生命周期不变。
- release构建：source build-common/build-env-setting.sh后，ninja -j4构建rabbitmq_ttl_test、rabbitmq_test、rabbitmq_bench、rabbitmq_publish_failure_test均通过。
- 真RabbitMQ 3.13.7（AMQP guest）TTL回归PASS：8个非法参数；快订阅者6/6；两个无消费者broker队列先ready=6，再等待2.2秒，各保留默认、零TTL、5000ms、最大值和hook消息，1000ms消息过期；检查expiration属性省略/内容/标准化；独立1000ms队列TTL仍让全部消息过期。
- 功能回归100广播/100RPC PASS；发送失败注入4策略×3路径PASS；短压测两组PASS，广播27172发送/108688投递，RPC72408请求/回复，损坏/重复/缺口0，完整作用域unacked=0且队列清理通过。
- [TTL结果](broadcast-ttl/TTL.json)、[功能结果](broadcast-ttl/FUNCTIONAL.json)、[失败注入](broadcast-ttl/FAILURES.json)、[短压测](broadcast-ttl/QUICK.json)归档。Python语法及git diff --check通过。本次未重跑10/20分钟完整压力测试，历史报告不改写为新TTL模式结果。
- 使用说明和可复现命令在test/rabbitmq_test/README.md“Broadcast message TTL”；官方语义：https://www.rabbitmq.com/docs/ttl 。参考仓库待整体任务验证/推送流程后同步，本次在tm_transport头文件和测试README提供最新配置说明。
- 本轮代码、测试和记录一起提交；分支fix/20261214-rabbitmq-reliability，提交通过git log -1 --grep='fix: make RabbitMQ broadcast TTL configurable'查找，避免为记录自引用hash额外拆分提交。

## 代码评审（2026-12-14）
- 用户要求用 `/code-review high` 评审当前分支提交，评审前先阅读本任务记录；评审对象为 `fix/20261214-rabbitmq-reliability` 的 `83d4419`、`22942ba`。
- 共 7 项发现：5 项组件代码、2 项测试代码，均未修复。高严重度两项为消费端移除不等待线程退出（回调可能 use-after-free）和未交付消息被 `reject(requeue=false)` 丢弃；其余为 RPC 路由删除竞态、异常路径路由表泄漏、发布连接缓存被 `ttl_ms` 分裂，以及两处测试回调对象先于组件析构。
- 评审结论来自代码阅读与行号核对；现有功能回归、失败注入和 10/20 分钟压测没有覆盖这些窗口，未构造复现用例。逐项触发路径、修复方向与顺序见 [code-review.md](code-review.md)。
- 本任务状态仍为进行中；上述问题修复并验证前，不将本次修复视为可合并。

## 评审问题修复开始
- 用户要求解决code-review.md的F1–F7，基于当前未提交评审记录追加，保留原内容。
- F1恢复普通移除的同步语义，锁外等待；自身回调移除不等待自身，保留退出回收。共享RPC连接也等待被移除客户端正在执行的回调。
- F2采用明确结算状态：未交付关闭竞态requeue=true；已进入hook/回调的坏消息仍按既有防毒消息约定不重投并记录；ACK发送失败关闭连接且不追加reject。不承诺exclusive队列关闭后可保留消息。
- F3/F4以每次请求的独立路由对象区分同id代次，成功final或异常清理仅删除对应代次；hook成功后再登记。
- F5发布连接key只保留host/port/user/password/vhost；TLS仍由host/port对应的配置组件决定。F6/F7先声明回调对象、后声明组件。
- 将新增确定性竞态/结算回归及真实broker资源检查，之后运行既有功能、TTL、发布失败及短压测。

### 评审F1–F7修复与验证完成（2026-12-14）
- 普通外部remove在组件锁外等待；共享RPC客户端以独立回调gate等待，最后一个等待线程，自身移除不自等待。普通/typed importer control stop去掉detached线程，在释放自身mutex后同步remove。退休线程完成前纳入诊断。
- guard显式区分未交付requeue、处理坏消息discard、ACK已尝试；成功回调在stop后仍ACK，ACK失败关闭连接且不再reject。保留已有hook/回调异常不重投策略，避免Ignore毒消息循环。
- RPC路由使用每请求独立代次对象，final成功/异常清理均比较代次；hook成功后登记，callback异常清理，不误删新请求。发布连接只按连接字段/vhost缓存，TTL不再分裂连接。
- 两处测试先声明回调对象后声明组件，修复析构顺序。保留用户未提交评审文档及README/INDEX改动，报告附加修复结论并更正F1连接关闭的原推断，原评审文字按“评审时”保存。
- release相关9个目标构建通过；新评审回归普通/ASan+UBSan、功能普通/sanitized、TTL、发布失败、短压测普通/sanitized共8项全部通过，sanitizer启用leak检测且stderr无诊断。配置为本机3.13.7 / guest，管理凭据通过环境传入。
- 定点覆盖：阻塞回调下外部移除、共享RPC剩余客户端、回调重入、raw/typed importer stop、订阅/RPC自身移除、暂停consume后的关闭竞态、ACK失败、同回复队列的同id代次替换、24个失败路由、100个TTL连接身份。
- [逐项修复与限制](code-review.md#修复结果与验证2026-12-14)、[原始结果](review-fixes/)；本轮未重跑10/20分钟完整压测，未认定原任务所有其他未覆盖场景已穷尽。
- 本轮代码/测试/评审记录同一提交，分支fix/20261214-rabbitmq-reliability；提交通过git log -1 --grep='fix: address RabbitMQ reliability review findings'查找。

## 评审修复后的10分钟快速全矩阵开始
- 用户要求对当前评审修复版本565d280跑快速十分钟压测，工作区干净。
- release worker构建检查通过，使用--duration-minutes 10全22组（不是--quick两组），默认无广播TTL、无confirm；混合阶段240秒，停载观察15秒，其他组观察6秒。
- 将独立保存本轮结果，检查消息、有效作用域排空、退出清理和资源趋势；不覆盖此前TTL/评审修复前数据。

### 评审修复后10分钟全矩阵完成（2026-12-14）
- 版本565d280，21:24:27–21:34:35，实际10分8秒，22/22 PASS；9,660,720发送/18,075,690投递，损坏/重复/序号缺口均0。
- 完整作用域排空unacked=0，匿名队列与命名RPC队列清理通过；退出后二次查询所有观察队列及本轮prefix均无残留。
- 4分钟混合稳定性：广播9758条/s、RPC23847次/s；FD/线程稳定，末分钟RSS分别4944/5216KiB不变。本轮是当前评审修复后的release验证，无代码改动；broker CPU不可见限制与历史相同。
- [本轮报告与复现](review-ten-minute/REPORT.md)、原始指标/日志/版本及清理复查已归档。补充了上节所缺的10分钟模式验证，未重跑20分钟档位或增加新故障注入。
- 本轮测试记录同一提交，提交通过git log -1 --grep='test: record ten-minute RabbitMQ load after review fixes'定位。

## 合并与发布（2026-12-14）
- 用户明确要求合并到develop并推送；工作区干净、origin/develop同步后仍为4b44cc1。使用Git Flow的非快进合并保留功能分支记录，不修改master，不强推。
- 最终代码含本地发布错误检查、默认无TTL/ttl_ms配置及F1–F7修复；修复后10分8秒全22组压测通过，相关定点回归、ASan/UBSan证据见上述记录。合并仅改变git历史和本段记录，不改被测代码。
- 功能分支fix/20261214-rabbitmq-reliability，目标develop；合并提交可用git log --merges --grep='Merge fix/20261214-rabbitmq-reliability into develop' -1定位。主代码修复565d280，最终压测记录e017919。
- 代码推送后按规范同步tm_kit_reference的RabbitMQ配置、可靠性/生命周期边界和验证链接。原始未覆盖场景按各报告保留为验证范围限制，不宣称穷尽所有运行环境。
- 清理补充：代码已合并并推送origin/develop（合并d1e92a6）；用户随后要求删除开发及临时backup分支，已删除本地fix/20261214-rabbitmq-reliability和backup/20261214-rabbitmq-before-squash。远程核对没有这两个分支，无需删除远程ref。旧分支名/commit号仅作为上述阶段历史，不再承诺备份分支可访问。
