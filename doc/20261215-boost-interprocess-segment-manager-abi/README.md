# 固定 Boost.Interprocess segment_manager ABI 为旧版（pre-1.87）

**任务开始时间：** 2026-12-15  
**任务结束时间：** 2026-12-15  
**状态：** 完成  
**分支：** `fix/boost-interprocess-segment-manager-abi`（压缩为单个提交，以 `--no-ff` 合并到 develop，见 `Merge fix/boost-interprocess-segment-manager-abi into develop`）

## 背景

`lock_free_in_memory_shared_chain/LockFreeInBoostSharedMemoryChain.hpp` 基于
`boost::interprocess::managed_shared_memory` 实现跨进程共享链。

Boost 1.87 起，Boost.Interprocess 的 `segment_manager` 换成了新实现（支持 over-aligned 类型），
**ABI 破坏**：共享内存段里的 `segment_manager` 布局与 1.86 及之前不同。上游文档明确说明可以通过
定义 `BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=1` 拿回 pre-1.87 的 ABI（新 ABI 为默认值 2）。

我们已经使用 Boost 1.91，因此共享段默认是新 ABI。问题在于这是**跨进程契约**：只要有一个进程
（老版本二进制、或由第三方构建系统编译的下游程序）按 ABI 2 编译，而其他进程按 ABI 1 编译，
双方对同一共享内存段的解释就不一致，表现为静默的数据损坏或崩溃，且极难定位。

因此需要让 tm_kit 自身、以及所有依赖 tm_kit 的程序，都统一按 ABI 1 编译。

## 方案

1. `tm_transport/meson.build`：定义 `boost_interprocess_abi_cflags =
   ['-DBOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=1']`，并用 `add_global_arguments` 应用到本项目的
   所有目标（库、测试、工具）。
2. `tm_transport/src/meson.build`：把该 cflag 加入 `pkg.generate(..., extra_cflags: ...)`，
   使其写入 `tm_kit_transport.pc` / `tm_kit_transport_debug.pc` 的 `Cflags:`。这样通过
   pkg-config 拉取 tm_kit_transport 的下游程序（tm_examples、用户工程）会自动带上该宏 ——
   `Requires:` 传递链同样生效，所以只依赖 tm_kit_basic 而间接用不到该头文件的程序不受影响。
3. 头文件兜底：在 `LockFreeInBoostSharedMemoryChain.hpp` 顶部、包含任何 boost 头文件之前，
   `#ifndef BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI` 时 `#define ... 1`。这样不用 pkg-config
   （例如直接 `-I` 引用头文件的 CMake 工程）的消费方也拿到一致的 ABI，不会因漏掉宏而静默产生
   两种布局。显式传入 `=2` 的构建仍然会覆盖兜底值。
4. 头文件硬检查：在 boost interprocess 头包含之后、且 `BOOST_VERSION >= 108700` 时，
   若 `BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI != 1` 直接 `#error`。兜底 `#ifndef` 在
   “boost 头先被包含、宏已被 boost 定为 2”这种情况下无法生效，此时必须让编译失败，
   而不是留下跨进程静默错配的隐患。用 `BOOST_VERSION` 限定是为了不误伤 1.87 之前
   （根本没有该开关）的 Boost。

被放弃的方案：

- 只在 tm_transport 自己的构建里加宏：下游程序仍会用 ABI 2，跨进程依然可能错配，治不了根因。
- 修改 Boost 默认值（patch vcpkg 的 Boost 头文件）：违反“不改第三方库代码”的约定，
  且对其他使用 vcpkg Boost 的工程产生全局副作用。
- 在 tm_kit 内部序列化层规避 `segment_manager`：改动量极大，等于重写共享链，且仍依赖
  `find_or_construct` 的命名索引布局。

## 代码改动（按文件列出）

- `tm_transport/meson.build`
- `tm_transport/src/meson.build`
- `tm_transport/tm_kit/transport/lock_free_in_memory_shared_chain/LockFreeInBoostSharedMemoryChain.hpp`

## 测试与验证（命令、构建类型、结果）

### 1. Boost 头文件语义确认

`boost/interprocess/detail/segment_manager_helper.hpp:75-77` 在 Boost 1.91 中默认
`#define BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI 2`，`==1` 分支即 pre-1.87 布局。
`Boost.Interprocess` 是纯头文件库，改宏不需要重新编译 Boost 静态库。

### 2. tm_transport 自身编译（release，全量）

全局编译选项变化导致所有目标重编：

```bash
cd tm_transport
meson setup --reconfigure builddir_release --buildtype=release \
  --prefix=$INSTALL_PREFIX --cmake-prefix-path=$VCPKG_ROOT/installed/x64-linux
ninja -C builddir_release -j4
```

- 结果：exit 0；日志中 `error:` 计数为 0，无 `FAILED:` 目标。
- `grep -o "BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=1" builddir_release/build.ninja | wc -l` → 71
  （tm_transport 全部 71 个编译单元都带上该宏）。

### 3. pkg-config 传播

安装后：

```bash
pkg-config --variable=pcfiledir tm_kit_transport   # install/lib64/pkgconfig
pkg-config --cflags tm_kit_transport | tr ' ' '\n' | grep BOOST_INTERPROCESS
```

- 结果：`-DBOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=1`，与既有的 `-DTM_KIT_TRANSPORT_AERON_IPC=1`
  并列出现在 `Cflags:` 中。

### 4. 头文件兜底与硬检查（四种场景）

用同一个最小 TU（包含该头 + `main` 返回 `BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI-1`）编译：

| 场景 | 结果 |
|---|---|
| 命令行不给宏（依赖头文件兜底） | 编译通过，`BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI == 1` |
| 命令行给 `-DBOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=1`（pkg-config 路径） | 编译通过 |
| 命令行给 `-D...=2` | `#error "tm_kit shared memory chains require ...=1"`，编译失败 |
| 先 `#include <boost/interprocess/managed_shared_memory.hpp>` 再包含本头 | 同样 `#error`，编译失败 |

补充：`-D...=2` 时静态断言（`static_assert(BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI == 1)`）
也会失败，但 `#error` 的报错信息更直接，且不依赖调用方自己写断言。

### 5. 跨进程读写（真实共享段）

两个独立进程、同一套模板参数（`int` + `ByName` + `MutexProtected`），段名
`tm_kit_abi_check_chain`，4 MB：

| 进程 | 动作 | 结果 |
|---|---|---|
| writer | 创建段并 append 11 / 22 / 33 | `written: 11 22 33, ABI=1`，exit 0 |
| reader | attach 同一段，从 head 用 `fetchNext` 遍历 | `read (3): 11 22 33, ABI=1`、`ABI_CHECK_OK`，exit 0 |

### 6. 反向验证：ABI 不一致的实际表现

把 reader 换成 `-DBOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=2` 编译，attach 同一个 ABI 1 的段：

- 结果：`read (0):, ABI=2`、`ABI_CHECK_MISMATCH`，exit 3。
- 即**不崩溃、不报错，静默读到空链**——这正是必须在所有进程统一 ABI 的原因，也是本次改动
  相比“每个进程各自决定”的价值所在。

### 7. 未采用的验证路径

`tm_examples/shared_chain_test` 的 `sim` / `hist` 两个模式用的是不同链变体
（`sim` = ByOffset，`hist` = ByName），段内头部位置不同，不能配对做跨进程回归
（`hist` 在 `sim` 建的段上会抛 `FetchNext on nullptr`，与本次改动无关）。因此改用上面的
最小化 writer/reader 做验证。

## 兼容性与注意事项

- 宏只影响包含 Boost.Interprocess 头的翻译单元；不需要重新编译 Boost 静态库。
- **旧的共享段必须删除后重建**：宏把段内 `segment_manager` 布局改成 pre-1.87 版本，
  升级 tm_kit 后按旧布局创建的段（如 `/dev/shm/<chain-name>`）与新进程不兼容。
  建议升级时清掉相关段文件。
- 与按 ABI 2 编译的二进制不能共用同一个段（见第 6 项，表现为静默读到空链或数据错乱）。
- 若某个下游工程自行定义 `BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI=2`，或**先包含了 boost 的
  interprocess 头**再包含 tm_kit 头，现在会直接编译失败（`#error`）。修法：套用
  `tm_kit_transport.pc` 的 `Cflags`，或把 tm_kit 头放到 boost interprocess 头之前。这是
  有意为之——这两种写法的运行期结果是与其它 tm_kit 进程静默错配。
- 下游工程通过 pkg-config 拿 tm_kit_transport 时，Meson 需要 `--reconfigure` 才会重新读取
  更新后的 `.pc`（meson 在配置阶段缓存 pkg-config 结果），CMake 工程一般重新 configure 即可。

## 相关文档

- 组件源码：[LockFreeInBoostSharedMemoryChain.hpp](../../tm_kit/transport/lock_free_in_memory_shared_chain/LockFreeInBoostSharedMemoryChain.hpp)
- 上游说明（Boost 1.87 release notes）：Boost.Interprocess “ABI breaking: segment_manager now uses a
  new implementation that supports overaligned types…You can obtain the pre-Boost 1.87 ABI #defining
  `BOOST_INTERPROCESS_SEGMENT_MANAGER_ABI`”
