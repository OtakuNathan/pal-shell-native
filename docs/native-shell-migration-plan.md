# Shell Native 第二阶段：Native 微内核迁移计划

状态：Phase 1–6 的 Linux 实现已接入实际本地、远端、Bunshin 与文件入口，此前安装包组合验收为 597 passed / 4 skipped；补齐同版本 Telegram provider 夹具后另有定向验证。最新模块拆分和提交前复核见文末。Windows 原型的新 Portal/uv 适配尚未完成，是否纳入本轮待用户确认；macOS、ARM 和其他 Python ABI 未在本机验证。Phase 7 未激活、未部署；Linux 迁移分支已有远端提交，完整跨平台 Phase 1–7 未完成。原始基线 Shell Native 0.9.1 commit 466dda61，与当时 Pal Native 79 / IR 21 配套。目标仍是减少 Python hot-path ownership，不扩大权限或改变业务语义。

当前默认构建已启用 generated Engine owner/clock、Lease 和 FF 本地输入/输出；旧 Engine 只作为显式 `PAL_SHELL_LEGACY_ORACLE=ON` oracle。本文保留迁移过程记录，早期待办和阶段性验收数据应结合文末的最新状态解读。

## 1. 现状盘点

当前 Shell Native 不是纯 Python shell：实际进程、PTY、IO、计时和输出文件已在 C++。但从 Pal 工具到 engine，再到观察/历史提交的很多 ownership 仍由 Python 维持。Remote worker 也是 Python 事件循环包住 C++ Runtime 与 C++ RPC extension。

| 源码范围 | 规模（含注释/空行） | 当前职责 |
|---|---:|---|
| 顶层 C++ .cpp/.h | 2,415 行 | Engine、platform process、native RPC、Python binding、local subprocess |
| pal_plugin/pal_shell_native | 5,184 行 | Pal facade、LocalEngine client、ShellRuntime/Router、交付与观察、文件路由、role |
| pal_plugin/pal_shell_remote | 1,067 行 | Hub、Slot、transport generation、ExecutionGate |
| pal_plugin/pal_shell_contracts | 727 行 | 配置、contracts、已生成的 remote transition table |
| python/pal_shell_worker | 5,720 行 | Worker 协议、operation、权限/管理适配、文件分发 |
| 其中 _file_core | 3,422 行 | **Pal 导出的共享文件引擎，不是 Shell 自己的另一份授权实现** |

Python 总计约 12.7k 行；这不是删除行数 KPI。目标是去掉 native business state 的 Python owner、重复 dispatch/serialization 和无意义分配，保留必要边界。

当前调用路径：

```text
Pal Native resident
 -> Python capability / ExecutionRuntime facade
 -> Python NativeShellOwner + ShellRouter (ticket / delivery)
    -> local: Python ShellRuntime + LocalEngine
               -> private inherited socket / typed Portal record
               -> C++ local_engine -> C++ Engine (FF/libuv)
    -> remote: Python HubPort -> 独立 Python Hub -> RemoteSlot
               -> C++ RPC extension + Python transport/MsgPack
               -> 独立 Python Worker -> C++ runtime extension -> C++ Engine
 <- Python observation / output / ACK / recovery
 <- Pal accepted tool result、L1、channel presentation
```

直接问题不是“Python 比 C++ 慢”，而是 **一个 command/session 的生存期被拆散到多份对象及多层 loop**：

- runtime.cpp 中 Session、timer、poll、awaitable、receiver 通过多个 shared_ptr 保活；需要重新推理真正的 owner 和 physical join。
- local_engine.cpp::Replies 有线程、mutex/CV、阻塞 socket transfer；rpc_transport.h 和 runtime.cpp 也分别管理线程、promise/future、admission mutex。它们是旧 FF 版本遗留，不是架构必要机制。
- adapter.py 持有 request futures、completion、session owner；router.py 又持有 remote operation/ticket/epoch/materialization；runtime.py 再持有 input/output lease、pending result、lifecycle gate；observation_owner.py 另有 revision、prepared/claim/coverage/ACK。每层必须同步证据，容易引入重复状态或提前释放。
- Hub 的 ExecutionGate 与 Worker operation journal 不应简单合并：它们属于不同进程及不同权威，各有独立提交/恢复义务。但状态、证据与转换契约可共享 domain vocabulary。
- SessionLifecycle 是纯 owner clock transition，仍用 bool 与 throwing API，并非 Jacquard 生成。已有 TLA+ 验证应保留并升级到 generated relation 一致性。
- Local wire 有 local_wire.json 生成的 typed record；remote protocol v3 经 rpc.def 的 string request/response 包装 MsgPack/map。统一 domain 不等于第一步就换 remote wire。
- Pal 控制/L1/工具元数据的适配继续遵守 Pal 公共契约；不能把 L1 owner 复制到 Shell。

## 2. 目标架构：一个 Shell Service、多个 backend

```text
Pal Native core
   │ Python plugin facade: register / schema / decorator / host receipts
   ▼
Shell Host Owner (native, 独立服务边界)
   │ typed Operation / Session / Output / Observation contracts
   │ FF owner lanes + Lease + Jacquard
   ├── LocalBackend  ── private local IPC ─┐
   └── RemoteBackend ─ authenticated RPC ─┤
                                          ▼
                           Common Shell Worker Service (C++)
                                    │ one command/session domain
                                    ▼
                           Process engine + platform IO
```

**Local 和 Remote 不再是两套业务实现。** Local 仍可以是独立进程，只是 transport 不同；Remote 使用同一 worker domain，但连接、generation、admission 来自既有认证边界。Role/Bunshin 仍使用分离的最小权限 local owner，不获取 resident remote target 权限。Shell sidecar 不能进入 Pal 常驻模块，两个进程不能直接共享指针。

语言分工以用户确认的“C++ 做主角、Python 做配角”为准：C++ 主导核心业务状态、执行流程、资源生命周期与并发控制；Python 保留工具声明、配置、宿主 callback、必要的平台/受保护边界适配。Phase 6 验收仍覆盖本文全部对应要求，Python 文件清零不作为完成条件。

用户进一步明确基础设施约束：尽可能由 FF 建立单 owner，使用 `FF + via + awaitable` 组织非阻塞并发，Portal 统一 FFI/RPC，Lease 表达真实访问权限；自有协调实现不使用 mutex、CV、Future。已有 Python Future/asyncio 协调、手写 CPython 类型、未收口的裸引用及 legacy/Windows 协调锁仍要清账，不能以“状态已搬入 C++”代替最终验收。必要 OS/宿主 ABI 路由指针只在明确 scope/physical join 下保留；不拿 lifetime pin 冒充 Lease。基础库自身的检查元数据实现单独记录，不宣称整个依赖进程没有内部锁。当前不引入 Capstan。

2026-12-07 用户明确：新插件与新内核成套交付，不要求旧插件/新内核、新插件/旧内核的交叉兼容或滚动混用。版本不匹配必须显式拒绝；旧版本仅保留为离线行为 oracle。本文原有新旧组合兼容矩阵不再是本轮验收项。配套新版本的真实生产调用接线、行为保持、权限边界及联合验收仍属 Phase 6 完成条件。

管理员授权 capability 维持独立受保护边界，沿当前已验证的授权/helper 合同；普通 engine 不获得它，本轮不修改 OS 授权配置、不扩大受批准操作范围。0.9.1 的 target-0 提权已只委托明确配置且同机认证的 worker，未配置则拒绝，无直接 sudo fallback。

### 工程约束

1. 一套 .def 作为 Shell Service 语义方法清单，Portal 生成 import/export/typed adapter。当前 local wire 与 remote v3 是显式 codec/translation adapter，而非两份业务方法表。
2. 边界使用 type erasure（Transport/Backend/HostPort），内部保留强类型。FF 用 constexpr blueprint 描述流程、awaitable 交还执行权、via/thread affinity 保证 owner。
3. 一个可变对象只有一个 owner lane。默认 value/unique_ptr；访问权限用 Lease（owner-local bare，跨线程用相应 decorated）。只有 physical join 后可销毁。真实跨代 lifetime pin 与 access authority 分开；不拿 Lease 假装延长生命周期。
4. 业务状态机必须 Jacquard 生成，加 guarded TLA+；compile-time topology 不证明动态 guard。不得用 bool 堆、字符串状态、异常或隐式 fallback 规避状态机。
5. Native business logic 用 typed outcomes，明确 failure/submission extent，面向实际 exception-disabled build。CPython/OS/library 边界显式翻译。可能已提交的请求只 reconcile 原 ticket，不自动重发或换 backend。
6. 保持可观察行为等价：session scope、wait/watch/extend/unwatch、terminal 与 ACK、预算、权限、错误提示、原始 delivery route、插件生命周期、Bunshin 权限。状态不确定就诚实保留。

## 3. Phase 0：冻结基线、升级基础库

- 0.9.1 作为行为 oracle：独立 worker 143 passed / 1 skipped，Pal host 266 passed / 1 skipped；实际 NativeCoreHost + packaged plugin 的普通命令、后台 session、未配置权限拒绝均通过。线上有 6 个 configured remote target，不代表各设备已装新版 worker。
- 建独立 development branch/worktree；保留现有上线 artifact。收集 local/remote 相同的 benign workload trace，标准化非因果随机 ID/时间，但不弱化状态、effect、输出、错误及 receipt 顺序。仅使用测试 fixture。
- 建 benchmark baseline：短命令、后台 session create/read/release、固定 stdout/stderr、并发独立 session、p50/p95/p99、CPU/RSS、allocation、跨语言次数。分别测冷启动/热路径；不要让 OS 进程启动时间掩盖框架延迟。
- Shell 当前 C++17、FF pin a93d2469、Portal pin 0839bd77，下载带 SHA256；尚无 CMake 的 Lease/Jacquard pin。Pal 当前 C++20、FF eedb15cf、Portal 7ae55b01、Lease f99738a7、Jacquard d5296bb0。先确认 exact revision/header/GIL/DSO/平台支持，不盲目复制。支持显式 pinned local dependency roots 离线构建，保留 checksum/source provenance。
- 切 C++20、Release/noexceptions、Lease checked profiles。适用时单独隔离依赖边界；沿用 compact development -> human release 格式化流程。先验收依赖升级，不同时改变业务义务。

验收：原有 worker/host/lifecycle 回归通过，原协议保持相容；记录 Linux/macOS/ARM、Windows 实验支持的真实验证/跳过范围。

## 4. 施工顺序

### Phase 1 — Shared typed domain + generated machine

已建立 native/contract、native/domain；新的 TLA spec 仍归原 spec/session。先写独立构建/测试模块，不接实际 spawn/network。

- 强类型 RequestId、OperationId、SessionId、OutputId、WorkerEpoch、Generation、WatchGeneration、EventSequence、DeliveryReceipt、Failure/Extent，避免混用。
- 一份 Shell Service 方法 inventory：提交、查询/观察、已存在 session controls、输出读取/交付/释放、join/close。特殊管理员授权 capability 保持独立适配。
- command/receipt 为 closed typed variants，admission 校验范围/组合；local wire/remote v3 后续由契约投影。
- 保留 spec/session 下 SessionLifecycle、LocalAdmission、HostObservation、OutputCleanup 和 spec/remote 下 RemoteOperation、RemoteExecution、RemoteEventDelivery 的现有规范。将有限 topology 转成 Jacquard DSL；动态 guards/identity/effects 显式。
- _remote_transitions.py 已是 TLC 生成物；新 C++ reducer 先跟现有导出逐项对拍（已有 1,440 组合），再统一生成源。保留 exact epoch、monotone completion、retired identity、UNKNOWN、late receipt、stale restore、unsigned/signed settlement。

验收：pure domain tests、generated relation、TLC safe configs、既有 mutants/witness、新旧 trace 对拍。本期不上线 worker。

### Phase 2 — Modern C++ Engine + Local transport

路径：runtime.cpp、session_lifecycle.h、process_posix.cpp、process_windows.cpp、local_engine.cpp。

- Engine 成为一个 owner-lane registry。Session 明确 ownership；poll/timer/awaitable/receiver 传 typed ID + scoped Lease 或确实必要的保活 token，先设计 callback/physical join 的退役顺序，不机械替换 shared_ptr。
- FF constexpr blueprint 编排 launch、capture、wait/timeout、cancel、reap、completion、close。平台必须的 blocking wait 放独立 lane/awaitable，回执回原 owner；不能损害 PTY、child reap、process-group cleanup 或 Windows/macOS 行为来追求“无锁”。
- Replies 等 frame queue 改 bounded owner-lane async IO/backpressure，代替 mutex/CV writer；与后续 remote 共用 transport 机制。保持 frame limits/request boundary/unknown outcome。
- Typed failure/noexception build；CPython binding 若阶段需要，留薄适配。GIL 不作为 native ownership，不在 owner loop 等 Python callback。
- 保留私有本地 socket 进程边界，role 不继承 resident privilege route。

验收：session lifecycle、process/PTY/stdin/out/resize/kill/watch/extend/unwatch/release、output cap、backpressure/close/race、callback join、Valgrind/ASan/UBSan，原 Python facade 仍能跑全本地回归。

### Phase 3 — Common Worker Service（local/remote 共用）

路径：Worker 的普通 operation journal、output reservations、event sequence、native command bridge。

- standalone local worker 与 standalone remote worker 链同一业务 library，不复制 session state 或 codec。不同进程仍各自拥有权威，不共享 native 内存。
- 保持 admitted operation identity、epoch、dedup、一次执行、read-only query、cancel/settlement、output retirement。
- 先实现现有 remote v3 的显式兼容 adapter，把现有 worker 作为 oracle。若新协议收益被证明，再显式协商版本；未识别版本拒绝，不猜测/重发。
- 认证/授权及管理员 helper 合同不变，保持独立最小可信边界；不将鉴权降级为普通 engine bool、不自动授权。这里不迁移受保护 helper 的授权逻辑。
- 不新增网络能力；测试使用私有 loopback/fixture。

验收：独立 worker（不需 Pal resident/LLM）、v3 wire oracle、lost/failed reply、stale epoch/unknown effect、capacity/ACK/close；旧 host/new worker、new host/旧 worker、声明的 capability 矩阵。

### Phase 4 — Native Hub / Slot / Router

路径：pal_shell_remote/{hub,slot,execution_gate,admission}.py、pal_shell_native/router.py、rpc_transport.h。

- 提取 TargetBinding / TransportEpoch / OperationLedger，C++ owner lane 独立 slot/registry/generation pin。保留确切 target identity，不偷偷重新选择接口。
- 将 ExecutionGate（TLA-derived reducer）、ShellRouter ticket/operation context、epoch frontier、reconcile/poll、session ID translation 搬到 native host owner；本地/远端使用一致 typed receipt。
- Transport 无业务判断，仅 frame/连接/异步交付，保留现有认证、网络边界、错误。read-only probe/reconcile 才按既有 policy 重试。
- rpc_transport.h 的旧 thread+future+mutex+shared_ptr Pending 逐项用 FF/Lease/ exactly-once awaitable 收；先验收 generic transport，再替 Slot。Hub 作为独立 native sidecar，不进入 Pal resident。

验收：remote gate/conformance、late event/read/restore/ACK/epoch changes、v3 integration、aliases、连接失败/teardown、独立并发 sessions、join、故障下保留原 ticket、模块 lifecycle。

### Phase 5 — Observation / Output / Host receipts

路径：adapter.py、observation_owner.py、snapshot_delivery.py、runtime.py::NativeShellOwner。此阶段对减少 Python 热路径 materialization/分配非常关键，但必须等 worker/host typed identity 稳定。

- 一个 native owner 管 revision、completion/event、claim/prepared、coverage frontier、output retention/failure/ACK。区分 revision、event seq、watch generation、byte cursor；state refresh 不等于 LLM wakeup。
- Pal 实际交付返回 DeliveryReceipt 后才释放/ACK。save/read failure 保留 output，绝不改变真实 exit/effect；native 不自己安装 L1、不重复发送。
- Input snapshot lease 必须随 operation/input-use 生命周期。在未知提交、已签名未确定操作时保持 pin（0.9.1 已有回归）；transient/Bunshin scope 按现有权限退役/join。
- Output bytes/chunks、预算、metadata、delivery receipt 分离。跨 Python 边界仅传实际需要的 owning value/handle，避免 deepcopy raw dict、重复物化 stdout/stderr。复用 Pal snapshot/pager/history 权威。
- events.py 剩下 typed host callback glue：将 ready observation 交给 Pal offer_background_observation，native 决定 readiness，Python adapter 做 channel/工具边界。

验收：output_cleanup、observations、production、tool_contract、Bunshin transient/delivery、native package integration；保存失败、ACK 失败、late receipt/cancel、无权 wake、输出释放、compact 后 input pin、Valgrind/checked reclamation。

### Phase 6 — File engine 与残余 Worker

_file_core 由 Pal 的 scripts/export_file_core.py 生成，有 source hash check 与共享授权语义。先确定单一 Native File Service contract/ownership，再与 Pal 主线共同切换，不在 Shell 复制一份 remote file edit 授权。

- 先把 WorkerFiles transfer retention/operation receipts、host files.py 的 typed boundary 收归服务，保持原文件引擎及 authority。
- 如进一步 native 化 read/write/edit，单一 authoritative 实现同时供 Pal 和 worker；验证 scope/revision、原子写入、错误/unknown、结果退役、并发修改。
- Python 保留真正必要的工具声明/装饰器、配置/manifest、Pal plugin lifecycle 与 delivery callback、平台 setup/既有受保护 helper 等冷边界。Worker 可变原生 executable，不牺牲鉴权。

验收：file-core export conformance、Pal file contract、standalone file worker parity、错误/恢复/权限负例，同 Pal 发版。

### Phase 7 — Release & ownership 清账

- 逐项删除无业务 ownership 的 Python adapter、重复状态、无意义反射、unused raw refs/shared_ptr/locks/futures。OS/CPython/其他 ABI 边界留明确理由，不为数字换裸指针。
- 0.9.1 保留独立 oracle/显式 legacy profile；生产不 silent fallback。
- 统一 package、standalone worker、Pal ABI、版本协商、local reload / remote rollout 顺序。旧/新 worker 矩阵必须有证据；不能替换 active session、undelivered output、pending approval 或 unknown submission 的 owner。
- 全测通过且宿主/plugin idle 后按授权激活。Remote worker 独立逐设备验收，不自动升级其他设备或改其权限。保存旧配置、artifact 和 recovery state。

## 5. 验收方法

| Gate | 要求 |
|---|---|
| Build | C++20、独立 native service、准确 pin、Release noexception、Lease checked、平台/后端能力矩阵 |
| Contract | Portal/schema generated consistency；local/remote/v3 对拍，typed error/extent 一致 |
| Formal | 原 spec + Jacquard generated relation/guard conformance；TLC safe/mutant/witness，不以 inventory-only 替代 |
| Native | CTest process/session/transport/domain/worker、Valgrind/ASan/UBSan、checked owner、late callback、shutdown join |
| Host/Worker | 现有 worker profile、全部 tests/pal_host、file-core export、实际 NativeCoreHost 包装载、Bunshin role lifecycle |
| Lifecycle | lost reply、旧 epoch、重复提交、stale restore、cancel before/after submit、ACK 后不能 resurrection；不自动重发 |
| Authorization | 原有授权/拒绝、local helper 缺失/identity mismatch、未授权普通 execution；用 stub/隔离 fixture，不在用户设备做真实提升权限测试 |
| Performance | 同 workload 同机器同版本，p50/p95/p99、alloc/RSS、CPU、跨语言与上下文切换、owner queue；实际测量 |
| Packaging | wheel/.palpkg/standalone artifact hashes、动态库、ABI、实际加载 owner；不可覆盖 mapped binary，不破坏配置 |

已有入口（路径占位符根据 pinned build 替换）：

```sh
cmake -S . -B build/check -DBUILD_TESTING=ON -DPython3_EXECUTABLE=/path/to/python
cmake --build build/check --parallel 4
ctest --test-dir build/check --output-on-failure

PYTHONPATH=pal_plugin:tests/pal_host_support:<shell-wheel-dir>:<pal-native-build>:<pal-checkout>/src \
  python -m pytest -q tests/pal_host

# Existing worker tests: test_backend.py, test_execution_gate.py,
# test_remote.py, test_remote_admission.py, test_file_worker.py,
# test_session_lifecycle.py, management/installer mocks, transport, worker_environment.

scripts/check_session_tla.sh /path/to/tla2tools.jar
python scripts/check_remote_tla.py /path/to/tla2tools.jar --output-dir <private-dir>
```

测试使用短的独立临时目录（避免 AF_UNIX path too long），结束清理自有 scratch。不把 GitHub push、paid model request 当自动验收的一部分。CI 的 Pal host pin 等对应 revision 实际发布再更新。

## 6. 第一批开工交付项

1. Phase 0 + 1：独立 worktree、依赖/build profiles、typed Shell Service contract、pure domain 与 formal tests。
2. Phase 2：Engine/Session ownership 与 FF 生命周期现代化，清理 local worker 实际阻塞。
3. Phase 3：common worker service + 原 v3 相容。
4. Phase 4 + 5：逐个替换 Hub/Router/Observation Python 热路径。
5. Phase 6/7：单一文件契约、薄 facade、完整发布验收。

**先统一语义和所有权，再换 transport 与语言，最后清理兼容层。** 第一阶段不改线上；每个段落都可独立构建、验证、对拍、回退。


## 当前施工记录

分支 `experiment/native-shell-service`，基线 `710cd25`（0.9.2 的
Facade 描述修正；业务与 0.9.1 的 native engine 相同）。本次未激活线上：

- C++20，FF `eedb15cf` / Portal `7ae55b01`，仍采用下载归档 SHA256。
- 可离线使用 CMake 的 `FETCHCONTENT_SOURCE_DIR_FF`、`_PORTAL`、
  `_LIBUV` 指向对应 pin 的本地源码，不隐式选 sibling HEAD。Jacquard/Lease
  对应 commit 未能从公开归档获取，故 domain profile 显式要求本地 exact root。
- `native/contract/identity.hpp` 使用互不可转换的 value IDs；
  SessionClock 是纯值 owner，不捕获进程、指针或 remote 权限。
- `native/domain/session_clock.inc` 是唯一有限 topology；TLA relation
  由 Jacquard emitter 再生、逐字节检查。Guarded TLA 模型另外验证时钟、
  watch generation、deadline、一次性 wake；删除 generation/deadline guard
  的负例分别得到 NoStale/NoLate witness。
- C++ 在真实 `-fno-exceptions` 构建样本中检查错误不修改 clock、边界溢出；
  对旧 clock 1,000 个固定种子的 48 步 trace（48,000 次转换）逐项对拍。
  旧 throwing oracle 在单独测试 TU 中，非新业务逻辑。
- 基础升级验收：原 worker 143 passed / 1 skipped；Pal host 267 passed /
  1 skipped；当前 Linux x86_64 / CPython 3.13；未验证 macOS、ARM、Windows。
  SessionClock 的生成关系与 TLC safe/mutant checks 均通过。

本地显式 profile：

```sh
cmake -S . -B build/modern -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DPAL_SHELL_NATIVE_DOMAIN=ON -DPAL_SHELL_GENERATED_CLOCK=ON -DPAL_SHELL_LEASE_CHECKING=ON \
  -DPAL_SHELL_JACQUARD_ROOT=/exact/jacquard-d5296bb0 \
  -DPAL_SHELL_LEASE_ROOT=/exact/lease-f99738a7 \
  -DPAL_SHELL_TLA_JAR=/path/to/tla2tools.jar
cmake --build build/modern --parallel 4
ctest --test-dir build/modern --output-on-failure
```

domain profile 的 `-fno-exceptions` 是独立纯领域目标，不代表现有
process/Portal/Python/worker 已没有 exception 或 shared_ptr 债务。
开发分支使用 `.clang-format.compact` 对实际修改的 C++ 文件原地格式化；
人类发布分支待验收后从 exact development commit 派生，不合回逻辑。


### Engine 第一条实际迁移路线

`PAL_SHELL_GENERATED_CLOCK=ON` 将上述生成 clock 接入共用
`pal-shell-engine`，故本地 worker 与原 remote extension 使用同一 clock。
Engine 自己只取 value snapshot；stop、extend、watch、unwatch、fire
及 spawn 前失败均由同一个 owner reducer 决定。新的 domain 不存另一份
旧 clock，也不在运行期 fallback。现有 Engine/Python 抛出错误的 ABI
尚未改迁移，临时 `EngineClock` bridge 只做 typed code 到既有诊断翻译。
显式 pre-migration 编译 profile 留作 legacy oracle 和现有打包入口。
实际 generated-clock profile 完成两套 worker/host 回归（143 + 267 项通过，
各 1 个跳过），CTest 6/6（包括生成关系、TLC 正例及负例）。
显式 pre-migration profile CTest 3/3；旧四个 session TLA+ 模型也实际通过。

### 第一轮本机性能基线（2026-12-05）

Debian Linux x86_64，CPython 3.13，同机独立进程串行运行
`benchmarks/native_phase0.py --rounds 150`。只执行本地无权限提升的
固定 fixture；baseline 为已归档的 0.9.2 原 wheel；modern 是上述
generated-clock 仓库构建，middle 是升级库但未切 clock 的对照。

| Metric | baseline | middle | modern |
|---|---:|---:|---:|
| foreground p50 / p95 / p99 ms | 4.691 / 5.549 / 5.750 | 4.634 / 5.561 / 5.727 | 4.621 / 5.631 / 5.727 |
| background handoff p50 / p95 / p99 ms | 1.371 / 1.558 / 1.593 | 1.329 / 1.611 / 1.664 | 1.341 / 1.530 / 1.559 |
| background read p50 ms | 15.030 | 14.725 | 14.842 |
| concurrent 8 p50 / p95 / p99 ms | 5.595 / 7.160 / 7.688 | 5.620 / 7.221 / 7.700 | 5.462 / 7.213 / 7.470 |
| peak Python process RSS KiB | 14892 | 14968 | 14812 |
| own CPU seconds | 0.2310 | 0.2313 | 0.2251 |

单次小样本、OS spawn/sleep 支配成本，**不能据此声明速度或内存有实质
提升**。下轮依然需要 lane/internal 延迟、allocation 计数、完整 local/remote
trace 对拍。原始 JSON 在本地 `build/benchmarks/`；脚本可重跑。

### Phase 1 第二批：离线契约与状态验证

本批没有安装新的服务路由、改变实际命令执行/鉴权，也未改生产 wire。
`shell_service.def` 是新增内部观察、查询、交付与释放契约的第一批
方法清单；Portal Import/Export 与 typed wire descriptor 由同一清单展开。
已经通过真实无异常的 in-memory codec/dispatch fixture。它还不是完整
Shell Service，不能替代现有 Remote v3 或 local engine。

- OperationId、WorkerEpoch、OutputToken 是不同的有界不透明值；
  LocalOutputId、SessionId、PublicSessionId 与 revision/cursor 互不转换。
- 独立 LocalAdmission 和 OutputCleanup 使用 Jacquard；生成关系与
  guarded TLC 模型通过，cleanup 缺省证据的负例被预期拒绝。
- Local admission 144 组、observation 24 组事实与原 guard 对拍一致。
- RemoteOperation 的 1,440 组合法转换经独立 Jacquard audit driver
  逐项对照。该 audit 是测试投影，仅验证现有 TLC oracle，不是远端
  权威、路由器或执行实现；原 14 项 remote TLC 正例/负例/witness
  均重新跑过，现有 Python 表仍与其原模型一致。
- CTest 14/14，worker pytest 143 passed / 1 skipped。现有 runtime
  没有切换到新增 domain。下一批仍需补齐领域/业务方法、其他状态
  模型和 converter；Phase 1 尚未宣告验收完成。

### Phase 1 第三批：Observation 与结果发布守卫

- 现有 Local wire 的生成 `LocalEvent` 经过原 codec roundtrip，再投影为
  owning passive snapshot；本地数字 output 和远端 opaque token 分离。
  前台终态没有公开 Session ID 是合法结果；非终态没有 Session 则拒绝。
  普通控制回执不伪装成进程 observation。
- 目标绑定、WorkerEpoch、SessionId 同时相等才允许替换 retained snapshot；
  相同数值的跨目标/跨绑定事件不得被采用。Query 区别 pending、完整结果、
  错误，不把等待或无 session 的前台结果混为一谈。
- 纯 `observation_is_current` 648 组输入与现有 Python 源函数对拍；
  deadline/wake 语义时钟检查剩余时间变化及 overflow，不用每次时钟读数
  改写 semantic revision。
- Jacquard `ShellObservationDelivery` 明确一次事件的 prepare / claim /
  abandon / durable commit / ack / retire。迟到的旧 claim 不可提交；
  失败覆盖事件 frontier，但不增加已交付字节。生成关系与 guarded TLC
  safe/mutant 测试通过。这是单事件 reducer，不是完整 HostObservation
  owner；Pal 实际交付证明仍必须来自现有 host。
- Jacquard `ShellSessionResultGate` 对拍结算的两个条件：进程结果结算
  与 FF flow 结束。普通进程路径需要 exit 及输出 drain；spawn 失败
  是独立路径。结果最多发布一次。该状态机**不证明物理 callback join
  或允许 session 内存销毁**。生成关系与 guarded TLC safe/mutant 通过。
- 本批 CTest 21/21；运行中的 Shell、工具/权限、v3 wire 未改变。
  新 contract 仍是离线开发接口；未替换实际 Owner。

### Phase 1 第四批：旧 v3 元数据与普通方法清单

- 在 staged domain 的独立测试目标固定 nlohmann_json 3.11.3；新增已解码
  v3 observation 到同一 passive snapshot 的转换。不解析网络帧，不接
  transport，不处理命令、实际输出访问或受保护授权。旧 v3 snapshot
  的 opaque proof 保留在原所有者侧，不由新 converter 解释或生成。
- v3 进程状态、事件/观察序号、两路输出计数、deadline/wake 语义、
  null returncode 和不同类型的 output ID 明确区分。拒绝旧 epoch、
  非整数序号、非布尔 flags 和不合法字段组合。
- 54 组 fixture 直接调用现有 Worker._snapshot 形成旧数据形状，和
  Python semantic_state 对拍；没有创建实际 worker、连接或执行命令。
  加上原 LocalEvent codec roundtrip，两个适配投影共享同一纯领域类型。
- 单一 `shell_service.def` 扩至 15 个普通方法的**声明**，含既有
  session controls 及普通进程请求形状。所有方法生成一致的 Portal
  import/export/typed descriptor，检查方法 ID 唯一性；不注册新的
  执行路由。Query 的 Pending、Failure、Snapshot、Control receipt
  独立分支。Backend 自身原有授权、能力和资源限制始终是额外条件。
  Close/join、Host 管理和受保护 helper 不在公开远端方法组中。
- CTest 23/23。当前只完成本阶段的编译/投影/离线检查；不能将这些
  声明当作已经迁移的实际服务，尚未完成 Phase 1 全部 gate。

### 已验收的本地 Engine 生命周期迁移切片

在实验 build profile 接入已经通过独立契约和形式化验证的本地
`SessionResultGate`。Session 的 exit/settlement/flow/publication 不再由
四个业务 bool 各自决定；spawn failure 的 provenance 与有进程的收尾路径
保持不同。Legacy profile 仍为明确的编译时兼容构建。

- 新 Jacquard `PhysicalJoin` 与 guarded TLC 模型将逻辑退役和 OS
  handle close 分开；错误地在 outstanding pins 下允许 Join 的 mutant
  得到预期反例。
- 实际 Poll/Timer 不再持有 `shared_ptr<Session>`；它们保留 owner 与
  unrecycled Session ID。成功注册 UV handle 才加 pin，close callback
  才确认对应义务完成。Owner 将已退役而仍待关闭的 registry 节点
  移到独立的退役区，最后一张 close receipt 到达才销毁。
- FF ProcessAwaitable、Receiver 与进程 wait 线程也不再携带 Session
  所有权；跨线程只传 owner 的稳定身份、ID 与必要的值。调用者的
  Session 初始数据由 unique_ptr 转交 reactor。当前仍使用 owner 内部
  的 shared registry/临时局部 pin，**并未完成 unique_ptr + Lease
  的最终改造**；后续需重构它们及 legacy exception、startup/ingress
  路径。没有改变进程权限、remote wire 或增加服务路由。
- 直接 native Engine fixture 覆盖容量一连续 48 次启动/释放、后台
  wait/watch/收尾及尚有 session 时关闭；最后检查 close ledger 清空。
  Valgrind：1,444 alloc / 1,444 free、0 bytes at exit、0 memory errors
  （子进程有 Valgrind 保留 fd 的 close 警告）；ASan/UBSan fixture
  通过。TLC 和整个 CTest 26/26；worker 143 passed / 1 skipped、
  host 267 passed / 1 skipped；pre-migration build CTest 3/3。
  未声称全仓库 leak-free 或 macOS/ARM/Windows 验收。

### 实际 Session Owner：unique_ptr + Lease（本地 Engine）

- live/retired registry 的唯一所有者均为 `unique_ptr<Session>`；迁移
  registry node 不移动 Session 或其唯一 Lease root。销毁顺序为先归还
  Lease，再销毁 Session。在实验 generated profile 使用 bare access
  Lease，Legacy profile 保留无新增依赖的编译时边界。
- 每次 owner 调用使用 move-only scope pin，退出时归还 PhysicalJoin
  义务；嵌套同步 continuation 可逻辑退役 Session，但物理销毁必须
  等待 scope 与 UV close receipts 全部归还。私有同步 view 不进入
  FF job、UV callback 数据或其他线程。Snapshot 只借用 read access，
  在调用外部 notifier 之前归还。
- 实际内部 Session、Request、LocalOutput 使用不同 typed identity；
  外部 ABI 保持不变。LocalOutput 的原有数字分配规则不变。
- `runtime.cpp` 中已无 `shared_ptr` / `make_shared`。这不代表其他
  translation unit、Python owner 或 FF 内部已经完全移除引用/共享所有权。
- Checked optimized profile 统一使用断言模式，避免跨 translation
  unit 的 header-only Lease/FF/Portal 配置不一致。CTest 26/26（含
  TLC 正/负例），worker 143 passed / 1 skipped，
  legacy CTest 3/3，ASan/UBSan 直接 native join fixture 通过。
- 同一 join fixture 的 Valgrind 检查模式 0 errors，0 definite /
  indirect / possible lost；200 bytes reachable 来自 Lease 检查池和
  provenance registry。Release（关闭 Lease 检查）：1,394 alloc /
  1,394 free，退出时 0 bytes，0 errors。子进程仍有 Valgrind 保留
  fd 的 close 警告；本结果不等于全系统 leak-free 证明。
- 剩余：startup/ingress、exception boundary、其他本地 owner 与
  FF runtime graph；Common Service 实际生产 dispatch、Hub、
  Observation host owner 及 File Engine 尚未完成。没有改变工具面、
  wire、受保护授权或线上运行版本。

### Engine 冷启动：一次性回执与资源归属

- `runtime.cpp` 移除启动用 `std::promise/std::future`；不再捕获
  构造器栈上的 promise。一次性回执属于 Engine 自身，`std::latch`
  只在原有同步构造边界等待，不进入 reactor 热路径。
- Loop init / executor init 的错误以两种 typed outcome 保留原始
  libuv code，原有 C++/CPython API 边界翻译为兼容错误。FF allocator
  等第三方抛出异常仍是显式的迁移债务；不会把运行期不变量失败当作
  可继续启动的结果。
- 成功初始化的 UV loop 有独立 scoped owner。FF executor 析构先要求
  关闭自身 handle，启动任一步失败时也必须 drain close callback，再
  完成 `uv_loop_close`，然后才向同步构造者交付失败并 join reactor。
- Linux linker fixture 不执行命令、不引入生产 fault hook，注入
  loop init 失败、executor init 失败、executor handle 已成功注册后
  blueprint allocator 失败；三条错误均到达调用者，所有成功初始化
  的 loop 都恰好关闭一次。另验证 32 次正常构造/关闭及重复 close。
- CTest 27/27（含此前 TLC）、worker 143 passed / 1 skipped，
  host 267 passed / 1 skipped，legacy profile 3/3；ASan/UBSan
  启动/Session join fixture 2/2。
  新 Release startup fixture Valgrind 退出时 0 bytes、0 errors。
  fault fixture 仅 Linux 实测，未声明其他平台通过。
- 此批只处理 cold startup；原 ingress mutex、local Reply writer、
  运行期异常以及业务 FF graph 仍需后续独立处理。没有更改命令、
  权限、工具 schema、remote protocol 或线上进程。

### Engine 热路径 ingress：generated publication gate + FF

- staged generated profile 不再在 Engine 的 bind/post/close 上使用
  mutex。绑定、打开、关闭、等待 bind 完成、drain、join 的 topology
  由 `ShellEngineIngress` Jacquard 生成。固定 Jacquard pin 尚未提供
  atomic runtime；实际 gate 将生成的 deterministic relation 和
  outstanding publisher count 一起 CAS，不维护第二份 topology。
- 一次已进入发布边界的调用必须先完成 FF handoff（或明确失败），
  再归还 scope receipt。host close 先禁止新发布，等 publisher
  归零，再排入同一 FF queue 的 shutdown；物理 join 仍由原
  Session/UV ledger 负责。同步 close 是唯一 wait 边界，owner loop
  与普通 publisher 不等待它；调用者仍负责 Engine 对象自身的外部
  生命周期（不能与正在调用成员函数的线程同时销毁对象）。
- 外部请求继续有 256 个 queued slots 上限，计数 CAS 保留原容量；
  FF continuation / close 的额外空间不转化为外部请求容量。
  普通 ingress 用 FF batch enqueue 的单元素路径，保证不在 notifier
  内递归 inline delivery。原有 unbound/closed/capacity 文案保持。
- TLC 生成关系、guarded safe、NoEarlyDrain mutant 通过。pure gate
  fixture 覆盖 bind/close overlap、8 个并行 publisher 的 drain
  barrier；实际 Engine fixture 只查询不存在的本地 session，
  覆盖 callback reentrancy、8 个 producer 共 400 次提交（256 接受，
  144 明确拒绝）、close drain 以及每轮 16 次发布/close race。
  实际 race fixture 连续 50 次通过；所有已接收请求恰好返回一次
  原错误回执，未增加执行方法或权限。
- Legacy profile 保留原显式编译时 mutex adapter。尚未声称所有
  target/transport 或全部基础库无锁。并未修改 local wire/protocol、
  remote service、工具 schema、受保护授权或上线代码。
- 最终本机 CTest 30/30（正式模型含预期 mutant），worker 143 passed /
  1 skipped，host 267 passed / 1 skipped，legacy CTest 3/3。
  ASan/UBSan 4/4；TSan pure/actual ingress 2/2，actual fixture
  另重复 20 次通过；Release Valgrind actual fixture 0 lost、
  0 bytes at exit、0 errors。均为 Linux 实测；其他平台未验收。

### Local Reply writer：FF wake + libuv writable owner

- 在 generated profile 的实际私有 local worker 中，reply frame 的
  写入由单独 owner lane 上的 FF uv executor + libuv poll 管理，
  不再运行原 blocking send/CV writer。FF wake coalescing 只投递一个
  pending notification；只有 owner 持有 active frame/offset，遇到
  EAGAIN 让出 lane，收到 writable 后继续原 offset。
- 保留 1 MiB wire frame 上限、8 MiB queued bytes（不含已取出的 active
  frame）、原 FIFO 出队和失败断开行为，未额外引入 frame-count cap。
  两个 build profile 使用同一 frame assembler，wire 没有改变。
  libuv 初始化现有 socket 会设为 nonblocking，因此私有 reader
  在 EAGAIN 时 poll/read，原同步 read 边界、帧检查和业务 routing
  不变。没有新增网络连接、方法、权限或重试。
- 新 Jacquard `ShellReplyWriter` 生成 Open / Stopping / HandleClosed /
  Joined topology。stop 只有一个 winner，关闭 admission 并 shutdown
  原 socket，FF 接受 close work 并 drain 先前 wake；实际 UV close
  callback 确认后 host 才能完成 join。初始化失败也先 drain 已创建
  的 executor handle。TLC generated relation + guarded budget /
  receipt 模型通过，缺失 receipt 的 mutant 被预期拒绝。
- 生产者之间目前仍有一个短 deque publication mutex；仅用于字节
  reservation/移动 frame，不持锁做 OS IO。它是下一步需清理的明确
  债务，不宣称本阶段全部无锁。Legacy profile 保留明确旧 writer。
- Socketpair fixture 不提交命令、不连接远端，覆盖 partial send、
  EAGAIN 后续写、精确 queued byte cap、压力 disconnect、
  多 producer 逐帧一致性/顺序、重复 stop、peer failure 和 init failure。
- 本机最终 CTest 32/32，worker 143 passed / 1 skipped，host 267 passed /
  1 skipped，legacy CTest 3/3。Passive writer fixture ASan/UBSan
  重复 20 次通过、TSan 重复 20 次通过；Release Valgrind 317 alloc /
  317 free，退出时 0 bytes，0 errors。仍仅 Linux 实测。

### Local Reply mailbox：按字节预算的 MPSC 发布

- generated profile 的实际 Reply writer 去掉最后的 deque publication
  mutex。FF 仍负责 coalesced 唤醒与 owner executor；固定容量 ring
  无法表达原 8 MiB **字节**预算且不增加帧数限制，因此这里使用
  按需分配的单消费者 linked mailbox。不预分配超大 slot array。
- 每个 frame 独立一次 byte reservation CAS；分配失败归还 reservation
  并在现有连接级错误边界断开。Tail exchange 确定全局 FIFO 顺序，
  producer release predecessor link；唯一 consumer 只有见到 acquire
  link 才移动 frame 和释放旧 dummy node，pop 后归还 byte budget。
  未链接的 reservation 计入预算，active frame 仍不计。所有 producer
  和 writer join 后，唯一 queue owner 清理任何未交付 suffix。
- 前一个 producer 暂停于 exchange/link 之间时，后续 producer 可以
  完成发布，但 owner 不绕过 FIFO gap、不 spin。生产者在 link 后
  才 notify；owner 的 coalesced wake claim 改为 acq_rel exchange，
  acquire 所有此前合并的发布。这个算法无应用层 mutex，但不是
  wait-free：暂停的 producer 可延迟其后 FIFO；分配器仍可能有内部
  同步，不宣称整个进程或整个仓库 lock-free。
- `ShellReplyMailbox` TLC 低层协议验证 ByteAccount/FIFO/NoLostWake，
  缺失 visibility obligation 的 mutant 得到预期反例；writer 的业务
  topology 继续由 Jacquard `ShellReplyWriter` 生成。TLC 不是 C++
  memory model 或 OS delivery 证明。
- pure fixture 确定性暂停首个 exchange/link，验证后续链接不可越过、
  精确 byte capacity 和清理；另有 8 producer x 3,000 frames 的
  并发 FIFO 压力。真实 passive socketpair fixture 增加 owner/producer
  overlap、空队列 wake、并发 stop 与后缀清理。均不执行命令、不改变
  wire、remote 功能或授权。pure queue 可在 `-fno-exceptions` 下编译。
- 本机全量 CTest 34/34、worker 143 passed / 1 skipped、host
  267 passed / 1 skipped、legacy CTest 3/3；两个 passive fixture
  普通重复 50 次、ASan/UBSan 重复 20 次、TSan 重复 20 次均通过；
  Release Valgrind 两个 fixture 都 0 bytes at exit、0 errors。
  pure queue 另在关闭异常的 target 通过。其他平台未验收。
- 可重跑的 passive microbench 在 `benchmarks/reply_mailbox.cpp`：
  `g++ -O3 -DNDEBUG -std=c++20 -pthread -I. benchmarks/reply_mailbox.cpp -o build/benchmarks/reply_mailbox`。
  Ryzen 5 7640HS、2 producer / 1 consumer、20,000 x 256-byte frames，
  每次 11 个交替样本，回归结束后重复 5 次的 run-median 再取中位数，
  旧 mutex/deque 156.5 ns/frame，新 MPSC 109.1 ns/frame（约低 30%）。
  各 run median 范围分别为 142.8–173.4 / 100.8–121.1 ns/frame。
  仅合成 publication/copy/allocator 测量，不代表 socket、OS 或
  Pal 端到端延迟，也不表明该 allocator 的 RSS 已降低。

### Engine owner-mediated output capture：typed byte receipts

- POSIX / Windows pipe capture 回调不再分别做相同的 budget subtraction、
  exception-driven append。单一 `OutputCaptureBudget` 保存 immutable
  limit 和 typed ByteCursor；allowance 与当前 cursor 绑定，commit
  校验计划/实际写入，无 underflow/overflow 或过量提交。
  只统计 owner-mediated capture；子进程直接写入的文件仍以真实
  file metadata 为准，不把这个计数当作全部输出大小。
- `append_output` 是现有 owned descriptor 的非抛异常 IO 边界，返回
  实际写入 prefix 及 OS error，正确处理 EINTR / short write。
  两个平台的实际 owner 均提交 receipt.written，即便后续写失败；
  configured cap 仍用原截断/取消语义，IO failure 与 quota truncation
  分离。错误和 effect 不重写为 not_started。未改变权限、
  命令方法、wire 或输出交付/ACK 协议。
- constexpr/pure fixture 在 `-fno-exceptions` target 检查精确 cap、
  stale/forged allowance、partial commit 和计数上界；真实 passive
  pipe short-write/EAGAIN 及 invalid descriptor 的回执对拍。
  Linux 实际 Engine linker fixture 注入对其自有临时输出的
  4-byte short write + ENOSPC，验证终态失败仍保留实际 4 bytes 和
  returncode。另通过原 backend ABI 验证两个流合计 6-byte exact
  cap 和 5-byte truncation。实际 cap/failure 两条路径均未改变
  原 disposition。
- Windows owned file wrapper 禁止 copy，并修正 C++20 char8_t path
  字节适配；尚无 Windows 工具链可进行实测。Native 全体 noexception
  仍未达成：OutputFiles 创建/读取、allocator/library boundary、
  runtime 其他 expected rejection 和 snapshot publication 尚需收敛。
- 本机全量 CTest 36/36、worker 144 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；native capture + join ASan/UBSan
  3/3，Release pure/runtime capture 两个 Valgrind fixture 退出均
  0 bytes / 0 errors。最终 runtime fault/pure fixture 重复 20 次通过。
  此批未激活线上版本。

### Inline observation：非抛出 OS read receipt 与完整性

- `read_output` 返回实际读到的 prefix + OS error；EINTR/提前 EOF、
  size_t/off_t/string range 失败明确区分，不把补零当成真实输出。
  纯读取 helper 在 `-fno-exceptions` target 编译；string allocation
  策略仍是第三方/allocator 债务，不宣称整个 Engine 无异常。
- 实际 snapshot 只有两路 inline read 均完整才发布 inline bytes；
  其中一路失败时保留原 output identity、两个文件路径、已确认的
  file totals、process status 和真实 returncode，独立记录
  `observation_error`。直接 CPython adapter 仅在有此诊断时附加
  原有 host 语义字段，正常事件 shape 不变。local worker 本来只
  读 metadata（inline limit=0），原 wire 无该字段，若出现无法
  编码的诊断则显式断开，绝不默默丢弃；未新增协议或工具。
- POSIX 读使用原 owned descriptor positional read。Windows 对
  inline reader 单独打开只读、non-inherited descriptor（仍为
  同一 private output 文件），不再 seek 正在被 child/capture
  写入的 FD；inline limit=0 不创建额外 reader。Windows 代码
  未有平台工具链实测。
- Pure fixture 检查错误/实际 short prefix、地址范围、文件位置不变。
  Linux 实际 Engine fixture 对自身 benign output 注入 partial
  pread + EIO，stdout/先成功 stdout 后 stderr 两种情况均检查：
  退出码 0/7 不改写、inline bytes 不虚构、实际文件仍完整可读；
  正常 Python event 不增加字段。File size metadata failure 的
  representation 仍未收敛（旧 local/v3 proof 要求已知总量），
  不使用伪造的 0 bytes 解决此债务。
- 本机全量 CTest 38/38、worker 144 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；两个新 read fixture 重复
  30 次通过，ASan/UBSan read + join 3/3，Release Valgrind 两个
  read fixture 退出 0 bytes / 0 errors。未变更线上。

### Output resource acquisition：typed create outcome 与局部回滚

- 单一 owned-output factory 返回 `unique_ptr<OutputFiles>` 或
  `OutputCreateFailure`（明确 acquisition stage + OS error；
  Windows RNG native status 与 errno 分开）。真实 ProcessAwaitable
  对 factory 失败直接走既有 generated spawn-failure receipt，
  不需要抛异常；仅 allocator/其他未迁移 process library 边界仍
  catch。创建失败没有 child PID，不会伪造 exit status。
- POSIX 在 mkdtemp 前先取得字符串 buffer 所有权，成功后立即记录
  directory ownership，避免原目录创建成功、path string 分配失败
  而丢失清理路径的窗口。每个文件只在 O_EXCL 成功后进入 owner。
  Windows 同样区分取得的 writer/reader descriptor、directory，
  清理已取得的文件并尝试非递归移除 directory，不再 remove_all
  未知内容。未改变目录选择、权限、文件名或 command authority。
- Linux 实际 fixture：missing base 返回 directory/ENOENT，
  正常两文件创建与回收、stderr EACCES 后 stdout+目录回滚；
  模拟 stderr EEXIST 时保留非本次取得的文件，并清理本次 stdout。
  另在真实 Engine 注入目录失败，收到 failed 且无 returncode/
  output paths，保留 not_started 语义。重复 30 次通过。
- 这里验证 acquisition rollback；正常 release 的物理 unlink
  确认与失败重试仍是独立债务。没有宣称 destructor 可确认所有 OS
  清理成功或对外部路径替换提供原子身份保证。Windows 未实测。
- 本机全量 CTest 39/39、worker 144 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；create/join ASan/UBSan 2/2，
  Release Valgrind acquisition fixture 117 alloc / 117 free、
  0 bytes at exit、0 errors。未上线。

### 2026-12-05 Release 对拍（55678af）

用户询问新版速度后，对冻结的 pre-migration baseline artifact 与
Release generated profile（关闭 Lease debugging）按同一
`benchmarks/native_phase0.py --rounds 150` 交替运行三轮，取各轮
统计中位数。结果如下（直接 native Python ABI，非整个 Pal 或 sidecar）：

| 指标 | baseline | Release generated |
|---|---:|---:|
| startup ms | 0.255 | 0.244 |
| foreground p50 ms | 4.641 | 4.614 |
| foreground p95 ms | 5.554 | 5.523 |
| background handoff p50 ms | 1.336 | 1.361 |
| background read p50 ms | 14.714 | 14.637 |
| concurrent 8 p50 ms | 5.291 | 5.483 |
| own CPU seconds | 0.2288 | 0.2307 |
| peak RSS KiB | 15072 | 14904 |

同一 Ryzen 5 7640HS 上目前没有可确认的整体性能突破。前述
passive Reply mailbox microbench 有局部 ~30% improvement，不能
外推到 OS process spawn/reap 主导的 end-to-end workload。
用户决定不引入进程池，继续保留独立进程隔离。
原始 JSON 在 ignored `build/benchmarks/current-*.json`。

### Local owned output release：真实 cleanup receipt

- 新 `ShellOwnedOutputRelease` generated state machine 明确 Retained /
  Releasing / Released；与 host delivery coverage 的 OutputCleanup
  不混为一谈。实际 release/容量 eviction 先进入 Releasing，
  仅在清理回执完整时 Confirm 并退役 Session。TLC 正例、缺少
  receipt 的 mutant、generated relation 均验证。
- OutputFiles 区分已取得 pathname 与 fd ownership；正常 release
  逐项关闭/删除，只对已取得的路径操作。ENOENT/已确认 absence
  是合法幂等回执；部分 unlink 失败保留剩余 owner 与原 output ID，
  后续仅重试未确认的路径。出现 close error 不盲目重试可能已
  reuse 的整数 fd，也不伪造确认。Shutdown destructor 仍是
  best-effort，未确认时输出 stage/code 而非声称全部成功。
- explicit release 或 delivered-result capacity eviction 失败不
  丢弃 identity，也不把已关闭 FD 当作可读快照；正常 observation
  在 Releasing 明确拒绝，原 release/release_output 可继续按同一
  identity 重试。容量不足且旧 cleanup 未确认时如实拒绝新请求，
  不为腾出 slot 默默丢失未解决 owner。
- Linux fixture 在私有输出路径注入 stderr unlink EACCES：
  stdout 已清、stderr 仍存在，重复 release 仍失败；恢复后准确
  回执并幂等再释放。另在 delivered result capacity=1 时注入
  同一故障，验证不覆盖 owner、不能读取已关闭 FD、原 ID 可重试
  以及确认后恢复原容量。仅用 benign local output，
  不改工具面/授权/远端路由。Windows 未实测。
- 补充 close fault fixture：模拟 fd 实际已关闭但返回 EIO，随后
  同一数值 fd 由 unrelated descriptor 复用；重试仍报告原 close
  不确定性，不关闭新 fd。最终 fixture 连续 30 次通过。
  本机 CTest 42/42、worker 144 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；ASan/UBSan 2/2，最终
  Release Valgrind 161 alloc / 161 free、0 bytes at exit、0 errors。
  未上线。

### Output length receipts 与未知观察

- `size_output` 返回 typed ByteCursor 或明确 OS failure，
  unknown 与已确认的 0 字节不同；处理 EINTR、负 size、invalid
  descriptor。整个 owned OutputFiles header 的 create/size/append/
  read/release fixture 可用 `-fno-exceptions` 编译运行（不代表
  allocator 不会失败或整个 Engine 已 exception-disabled）。
- 实际 Event 的两路总量为 optional；如果 fstat 失败，snapshot
  保留已知的另一侧、路径、真实进程状态/returncode、独立诊断，
  不进行不完整 inline materialization，也不因 OS 查询错误从
  terminal callback 抛出。直连 Python ABI 在未知侧传 None；
  正常事件仍是原数值。
- 旧 local wire 没有 unknown count representation，明确断开而非
  伪造一个整数；现有 v3 snapshot proof 在任何 unknown/malformed
  length 时 fail-closed，在创建 output token/签发证明前拒绝，extent
  为 unknown。此处仅增加拒绝无效观察的防御检查，不增加远端
  执行、授权、重试或协议能力。未知观察跨旧 wire 的完整恢复
  仍未实现，不声称已交付。
- Pure fixture 区分 0/unknown、EINTR 后成功、EIO 和负 size；
  实际 local Engine fixture 对自身输出 fstat 注入 EIO，保留
  returncode 0、未知 stdout / 已知 stderr、完整原文件。
  v3 defensive guard 对 None、负数、bool、字符串、overflow
  不签发证明。Windows 未实测。
- 本机最终 CTest 45/45、worker 149 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；三个 output metadata
  fixture ASan/UBSan 3/3，Release Valgrind 均 0 bytes at exit /
  0 errors。未上线。

### Native process observation typed facts

- 实际 Session 不再保存 stop-reason string；`StopCause` 是既有
  stop lifecycle 上的 first-wins fact。由 generated result gate 的
  finished fact + execution error + StopCause 计算统一
  `ProcessState`，原 status 名称只在 ABI projection 处出现。
  未增加新 FSM 或执行策略，旧状态优先级不变。
- `ProcessState` parse/format 共用 constexpr name table；local/v3
  passive adapter 与实际 Engine projection 使用同一类型，不再
  各自硬编码字面量。EventSequence 和 finished-at 实际 Session
  字段现在分别为强类型 EventSequence/MonotonicTime；下一序号
  先检查 overflow，不允许 wrap 成旧观察。
- Pure constexpr fixture 对原 12 组 status facts、9 组 first-cause
  选择、所有 canonical names 及序号上界检查。既有 passive
  semantic state parity 与 local/v3 decoded observation fixture
  保持验证。实际外部 status/协议/授权没有变化。

### 当前阶段门禁复核（不把局部 CTest 通过等同整体迁移）

以 `experiment/native-shell-service` 的实际 owner 和 build config
为依据，仍保留完整 Phase 0–7 目标。当前 `PAL_SHELL_NATIVE_DOMAIN`
与 `PAL_SHELL_GENERATED_CLOCK` 默认均 OFF，实验 profile 必须显式
启用；没有生产 fallback，也没有线上切换。

| 原阶段 | 已有真实证据 | 仍未通过的原门禁 |
|---|---|---|
| 0 baseline | 固定依赖、C++20、Linux regression 与同机 Release 对拍 | 完整跨平台/端到端资源统计 |
| 1 typed domain | 契约、generated relations、守卫 TLC；local 实际 owner 有若干已集成 reducer | 统一 service production dispatch 与完整协议/owner 对拍 |
| 2 Engine | local unique Session owner/Lease、FF ingress、nonblocking reply writer、byte mailbox、typed file IO/retirement | 全 Engine exception-disabled build、完整 FF graph、macOS/Windows/ARM 验收 |
| 3 Worker | 实际 native reservation、operation identity/generation、generated journal state/result、事件 cursor/最新载荷、输出 token/归属 owner；v3/worker 回归 | task/receipt、query/event waiter、transport 与授权适配仍在 Python；尚非完整 standalone native worker |
| 4 Hub/Slot/Router | 实际 native ExecutionGate/epoch/evidence/tombstones、Slot busy/status、Router ticket/index/epoch/cursor owner；generated TLC facts | 现有生产 Hub/Slot/Router 和 RPC 生命周期仍未完成迁移 |
| 5 Observation/Output | 实际 local file capture/read/release，passive metadata contracts | Python ObservationOwner/NativeShellOwner 仍拥有 host receipts/claims/delivery |
| 6 File | native transfer retention/预算/分片/退役已接入；共享 File Core 和旧回归仍在 | 尚未建立并切换 Pal/worker 单一 Native File authority |
| 7 release | 实验提交、本机回归及 scoped sanitizer/Valgrind | 最终 package、完整平台/旧新版矩阵、线上激活均未完成；Jacquard pinned archive 许可待上游澄清 |

不将 detached state/codec fixture 当作实际生产所有权迁移。现有
远端命令执行、权限、授权和自动调度路径保持现状；防御性校验、
被动观察与本地资源生命周期可以独立检验。

本次实际 typed observation 验收：CTest 46/46、worker 149 passed /
1 skipped、host 267 passed / 1 skipped、legacy 3/3；
ASan/UBSan 2/2、Release native join Valgrind 1,242 alloc /
1,242 free，0 bytes at exit、0 errors。未上线。

### 实际 local wire output projection 契约

- 原 runtime 的 process status 与普通 control receipt 区分为
  `ProcessState` / `ControlStatus` 两个 closed enum，自同一
  constexpr name table 做 legacy name conversion。实际所有普通
  control 回执仍使用原字符串，未改变任何业务方法。
- `project_local_event` 是实际私有 local worker 的 outgoing
  projector，不再在 caller 做 unchecked optional dereference。
  unknown total / observation error、未知 status、非终态无
  session、非终态携带 returncode、semantic clock overflow 均
  返回 typed projection failure，拒绝输出不合法 wire record。
  与现有 decoded snapshot adapter 共用 passive identity guard
  和 semantic clock checks。终态 deadline 隐藏、原 control
  receipts 保持原契约，不误把 control 当成 process snapshot。
- 原 local wire schema 与编码不变；失败沿已有 fail-closed
  disconnect 路径，不伪造 snapshot 或新能力。这里没有更改
  dispatch/授权/远端 execution owner。实际 projector fixture
  检查 healthy roundtrip、全部现有 control names 与上述错误；
  原 local/v3 passive adapter 仍对拍。
- 本机 CTest 47/47、worker 149 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；projector/join ASan/UBSan
  2/2，Release projector Valgrind 5 alloc / 5 free、0 bytes
  at exit / 0 errors。未上线。

### 实际 Engine clock typed outcome

- 原 generated clock reducer 已无异常，但 EngineClock bridge 曾将
  每个 ClockCode 立即转成异常。现 bridge 返回 owning-by-value
  `EngineClockOutcome`，现代 profile 仅保存 typed code，
  diagnostic 在失败时由固定表投影；生成版本的整个 bridge 可在
  `-fno-exceptions` 下编译。
- 实际 owner 对 watch/extend/unwatch 的正常拒绝直接发送既有
  failure receipt，不再依赖 throw/catch；失败不修改原 clock 或
  取消/重装 timers。stop 是既有 Jacquard invariant，检查结果。
  start 的已提交进程 setup rollback 仍为显式旧 exception boundary，
  不宣称整个 process/Engine 已无异常。Legacy profile 保持原
  SessionLifecycle 与原 diagnostic 的适配。
- Pure actual bridge fixture 验证 invalid wait、no-deadline、
  expired and rejected transition 不更新原 clock；既有 Jacquard
  relation、TLC 和时钟 trace parity 不变。实际 native backend
  用 benign local session 检查无 deadline 的 extend/watch
  拒绝文案与原 watch generation/wake 未受影响。未增加命令、
  权限、wire 或远端编排。
- 本机 CTest 48/48、worker 150 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；ASan/UBSan actual bridge/join
  2/2，Release native join Valgrind 1,242 alloc / 1,242 free、
  0 bytes at exit / 0 errors。未上线。

### Local Session acquisition与普通拒绝

- 实际 owner 的 `lookup` 返回 move-only SessionScope 或
  SessionLookupFailure；调用者只在成功后取得 scoped Lease/access。
  LookupIntent 区分普通观察与既有 cleanup retry，不因失败拿到
  新 owner 或扩大权限。RO borrow 在 pin 之前归还；跨线程仍只传
  typed ID。未知/未暴露/已退役和 cleanup pending 不抛异常，
  按原 diagnostic 返回明确拒绝。没有改变任何 admission guard。
- 原普通本地状态拒绝（process exited、PTY unavailable、
  running output、无效 compatibility write token、result capacity）
  改用 closed LocalStateRejection 表并直接 emit 原 failure receipt。
  已有条件与原文案保持；容量清理失败仍保留真实 diagnostic，
  不启动新任务、不改变原 owner。Synchronous ABI validation、
  libuv/process/allocator setup 的 exception debt 仍在。
- Pure lookup truth table 验证 16 种 facts/intent 组合；原 Engine
  ingress 与 output cleanup fixture 覆盖真实未知/退役/cleanup
  pending/retry 边界。新增 backend benign fixture 验证 disallowed
  controls 只返回原拒绝、不改变进程结果，退役 ID 仍拒绝。
  无新增执行、权限、远端路由或工具面。
- 本机 CTest 49/49、worker 151 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；lookup/ingress/cleanup
  ASan/UBSan 3/3，Release ingress Valgrind 6,301 alloc /
  6,301 free、0 bytes at exit、0 errors。未上线。

### Native publication outcome 与 identity exhaustion

- 实际 Engine `post` 的 closed / unbound / capacity /
  executor_closed 均返回 typed `PostAdmission`，旧同步 ABI 仅在
  `post_compat` 将拒绝转成原异常文案。现有 FF publication guard
  和 admission budget 不变；allocation/执行内部异常债务仍保留。
- 全局及实例 identity source 使用 exclusive-end CAS 分配，耗尽
  后不再增加计数，永不回绕，保留零值和全局最大值。Session 在
  构造前取得 ID，失败发生于 submission 之前；兼容写 token 使用
  独立 `WriteLeaseId`，不新增任何权限或改变授权判断。
- 8 个并发 producer 对 2048 个 ID 检查 exactly-once，验证最大
  值边界、零值拒绝及实际 Engine 耗尽后的重复拒绝。三个相关
  Native fixtures 各重复 30 次通过。旧外部状态/文案保持一致；
  没有改变远端调度、命令行为、工具面或进程隔离。
- 本机 CTest 51/51、worker 151 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；相关 ASan/UBSan 3/3、
  TSan 2/2，ID fixture Valgrind 31 alloc / 31 free、0 bytes
  at exit、0 errors。未上线。

### 实际终态退出码 evidence

- 原 runtime 在 `reap_child` 异常后仍按 `pid > 0` 发布
  `has_returncode=true`，会将默认 0 冒充真实退出码。现 Session
  与 FF completion 的值类型使用 `optional<ExitStatus>`，只在取得
  明确 OS status 时产生 evidence；POSIX 非 terminal wait status
  也不投影为退出码。失败保留原 diagnostic，现有 wire 的
  `has_returncode=false` 能表示缺失，不需要改工具或协议。
- 未改变现有生成 lifecycle 的 transition、reap/cleanup 控制、
  权限或 remote dispatch。本次仅修正结果事实，不能据此宣称
  OS failure 下的 physical join 已全部验证。
- 在 Linux 的私有 benign fixture 中，真实 child 由测试 wrapper
  正常 reap，随后模拟 status 不可用；实际 Engine 发布 `failed`
  且没有退出码。对照 exit 7 保持原值。Portal local record 的
  encode/decode 同样保持 unknown flag。两个用例分别重复 30 次。
- 本机 CTest 52/52、worker 151 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；相关 ASan/UBSan 3/3，
  Release fixture Valgrind 主进程 68 alloc / 68 free、0 bytes
  at exit、0 errors（子进程有 invalid FD close warning）。未上线。

### POSIX exit observation typed boundary

- 将正常 POSIX `waitpid` status/errno 边界收敛成 `WaitStatusOutcome`，
  `EINTR` 语义不变，错误分支保留确切 errno。实际 Session settle
  直接消费该 typed outcome，并使用统一 `ExitStatus` value；不再通过
  throw/catch 解释正常 OS error。旧回滚调用使用同一收集函数并保留
  原 exception translation，不改变进程启动、信号、权限或回收顺序。
- 单独的 exception-disabled native fixture 验证 exit 0/nonzero、
  signal 和非 terminal status。实际 Linux fault fixture 增加 EINTR
  后成功取得事实，以及 ECHILD 后不虚构退出码的对照。这两个用例
  均分别重复 30 次。Windows OS boundary 本轮维持旧实现；macOS、
  ARM/Windows 实机未验证。
- 本机 CTest 53/53、worker 151 passed / 1 skipped、host
  267 passed / 1 skipped、legacy 3/3；相关 ASan/UBSan 3/3、
  Release fixture Valgrind 主进程 65 alloc / 65 free、0 bytes
  at exit、0 errors。未上线。

### Phase 5 — Resident passive observation projection

- `ObservationOwner` 实际 resident 路径的语义字段/clock projection
  以及与其一致的 stagnation metadata 改由 `_pal_shell_observation`
  完成。独立 DSO 只依赖 CPython ABI 与现有 `semantic_clock` 契约，
  不链接 Engine、Portal transport、RPC，也没有命令/网络/权限接口。
  保留 missing vs null、原字段集合、终态 deadline 隐藏、到期与
  scheduled 时钟区分；uint64 越界显式报错，不虚构 deadline。
- DSO 采用 multi-phase module init、每模块 intern key owner 和
  clear/traverse；不缓存跨插件代 Python module 或进程级借用引用。
  包内加载精确当前代 artifact，缺失时显式失败，不从 sys.path
  混借另一代。Wheel staging、install hook、package fixture 同步。
  Bunshin 独立沙箱明确选择原 local-role projection，不加载 resident
  DSO（不是失败后的 fallback），保留原有 role isolation。
- 原 Python projection 作为 detached oracle；192 组 valid clock
  record、sparse/hidden、overflow 和 10k 次 reference retention
  检查。现有 54 组 passive v3 adapter parity 仍使用原角色 oracle。
  同机 CPython 3.13 Release 单项 projection 5 轮、每轮 200k calls
  交替对拍，Python 中位 607.7 ns、Native 267.8 ns（约 2.27x）；
  不将该 microbenchmark 等同 shell/LLM 端到端加速。
- 本次只迁移被动 metadata 投影，没有改动执行路由、自动化调度、
  ACK、claim/receipt 的 host authority、授权机制或 sidecar 边界。
  Phase 5 的全部 ObservationOwner 所有权仍未迁移；未上线。
- 最终本机验收：CTest 54/54、worker 156 passed / 1 skipped、
  host 270 passed / 1 skipped、legacy 4/4；ASan/UBSan binding
  fixtures 5/5（外部非 ASan Python，LSan disabled），Valgrind
  0 errors、0 definite/indirect/possible lost bytes，Python interpreter
  still-reachable 403,823 bytes。实际 CMake install 到私有临时路径
  后可加载 projection；未打完整平台 wheel matrix。

### Phase 5 — Native stale observation guard

- 实际 resident `ObservationOwner.record` 的 stale guard 迁入同一
  passive metadata DSO，使用独立的 `WatchGeneration`、
  `EventSequence`、`ByteCursor` 和终态事实，直接消费已有
  `is_regression(RegressionFacts)`。同一个已选定 observation owner
  内的比较不新增任何 identity/admission/执行规则，Router/Worker
  的原 guard 和 role 的 TLC-derived Python guard 均不变。
- Native boundary 拒绝负数、超 uint64、unknown/null counter 及
  缺失 status，且保留原 sparse counter 缺省 0。实际 host fixture
  检查任意一种退行事实不能覆盖已保留终态，后续合法 bytes 增长
  保留原 revision/pending 语义；未改 ACK、调度、授权或路由。
- 16 个 TLC `STALE` truth-table entries × stdout/stderr 两种退行
  投影，共 32 个 passive adapter 对照；原 formal tests 继续验证。
  同机 CPython 3.13 单项 comparison 5 轮，每轮 200k calls 交替
  对拍，Python 中位 428.4 ns、Native 114.7 ns（约 3.73x），
  不将其等同端到端收益。
- 本机 CTest 54/54、worker 158 passed / 1 skipped、host
  271 passed / 1 skipped、legacy 4/4；ASan/UBSan binding
  7/7（Python LSan disabled），Valgrind 0 errors、0 lost
  bytes（Python interpreter still-reachable 403,823 bytes）。未上线。

### 实际 Engine 结算竞争夹具（legacy / generated 同一对拍）

`tests/engine_exit_races.cpp` 直接链接 `pal-shell-engine`，在 legacy
（pre-migration profile）与 Release generated profile 上运行同一二进制
语义，并用 `--wrap=waitid/read` 制造确定性窗口；不提交远端命令、不改
任何 Engine 代码。

- A（20 轮）：子进程已真实退出、waiter 的 `waitid` 观察被扣住时到达
  cancel。两种实现均只发布一次终态：status `cancelled`、保留真实
  returncode 3、signal 0、error 为空；越过 1s kill timer 后该 session
  没有任何其他事件。
- B（10 轮）：owner lane 被另一个 session 的首次 8192 字节 read 扣住，
  此时 Y 写满 40,000 字节并退出，exit 观察与可读 pipe 同时排队。两种
  实现的终态都带完整输出、returncode 6、无截断。
  早期版本用「大于 pipe 容量的输出」或「孙进程持有 stderr」都被否决：
  前者因 backpressure 使子进程必须等排空才能退出，窗口不存在；后者在
  exit 观察时按设计 SIGKILL 整个进程组。无限额命令直接写输出文件、
  没有管道，故 B 显式使用 output limit。
- C（5 轮）：终态之后再 cancel 只得到 `cancel_requested`，不会复活。
- Mutant：去掉 `settle` 的 `s->output || s->errors` 守卫后，generated
  gate 以 invalid lifecycle transition 拒绝提前结算（fixture 终止）。
  需要说明的是，只用大输出、不扣 read 的早期 B 版本**没有**拒绝该
  mutant，因此才改成当前形式。
- 本机结果：modern CTest 55/55、legacy CTest 5/5；worker 158 passed /
  2 skipped；host 270 passed / 2 skipped（pal-native-core 当前工作树
  `1dd8d0f5`，非此前记录的配对 commit）；fixture ASan/UBSan 2/2（含
  leak检测）、TSan 3/3。未上线，未改 macOS/Windows 路径。

### Engine launch admission typed outcome

- 实际 `Engine::launch` 的 stdin/PTY、budget、timeout、NUL 和命令路径
  admission 使用 `LaunchAdmission`，纯校验不分配、不提交、不抛异常；
  OS adapter 仍负责绝对路径解释。已有调用边界暂将拒绝翻译成原异常及诊断。
- 保留多项参数同时非法时的原拒绝顺序，以及有 stdin 但内容为空的语义。
  编译期 fixture 在 exception-disabled domain target 验证边界与优先级。
- 本机 modern 构建及 CTest 56/56 通过；legacy 构建及 CTest 5/5 通过。
  这不是整个 Engine exception-disabled 验收，spawn、timer/poll 初始化
  及公开兼容边界仍需迁移；Common Worker/Python journal 所有权未改变。

### POSIX spawn typed OS failures

- `spawn_child_outcome` 返回 Child/SpawnFailure，pipe/PTY/open/fcntl、
  descriptor enumeration、fork 与 exec handshake 的 OS 失败不再抛异常。
  Engine 的实际启动路径直接消费该 outcome；Windows 保持原平台路径。
- 失败保持 RAII fd 释放；handshake 失败保留原 child kill/reap 顺序。
  兼容 `spawn_child` API 保留原 system_error 类型和诊断。
- 新增实际 spawn fixture，反复测试 exec ENOENT 后 fd 数量和无遗留 child，
  验证 cwd 失败及成功退出码。分配、InputFile、线程和 libuv 初始化仍有
  exception 边界，不能据此宣告整个 Engine noexception 完成。
- 本机 modern CTest 57/57、legacy CTest 6/6 通过（包括实际 Engine
  exit/cancel race 和 backend 回归）；本轮未重跑完整 Pal host/worker pytest。

### POSIX input resource typed acquisition

- `InputFile::create` 使用 nothrow owner allocation，返回 owning value 或
  `InputCreateFailure`（allocation/file/descriptor/write）；错误释放已经取得的
  FILE，Engine 实际启动路径直接消费 outcome，在 spawn 前拒绝失败输入。
- helper 的兼容构造路径仍保留异常翻译，Windows 保留原实现。未改授权、
  stdin 内容或生命周期；本项不表示全 Engine noexception 已完成。
- Linux fixture 自身以 `-fno-exceptions` 编译，验证空输入、内嵌 NUL、
  200k 输入、CLOEXEC，以及注入 ENOSPC 后重复创建不泄漏 fd；实际 Engine
  的 ENOSPC 请求返回 failed/无 returncode，检查命令的 marker 未创建。
- 本机 modern CTest 58/58、legacy CTest 7/7 通过；未重跑完整平台或
  Pal host/worker pytest。下一个实际异常路径为 libuv poll/timer 初始化。

### Poll registration typed outcomes and callback retirement

- `arm` 返回 `PollArmOutcome`，显式携带 libuv 错误码。POSIX live
  callback 的 rearm 失败不再抛过 C callback：owner 保留错误、清空未发送
  input、关闭失败 watcher、取消进程并进入既有 settle/join 路径。
- PTY write 的 arm 失败也消费结果并返回请求错误，不能伪造 input_accepted。
  初始化 poll 的兼容 rollback 边界暂仍将 arm 失败翻译为异常；poll
  allocation/init 和 timer allocation/init 尚未完成 typed acquisition。
- 新增真实 Engine fixture，用 wrapped uv_poll_start 分别注入第一次
  注册失败和 stdout callback 再注册失败，验证错误可见、Engine close
  完成、callback error 为零。Windows 只更改 arm 返回值及消费，未作平台验收。
- 本机 modern CTest 59/59、legacy CTest 8/8 通过；完整 host/worker
  pytest 和其他平台未重跑。

### POSIX poll resource acquisition

- POSIX poll 返回 owning registry handle 或 `PollCreateFailure`，涵盖
  nothrow allocation、F_GETFL/F_SETFL、uv_poll_init 和 arm。失败同步关闭
  尚未初始化的 fd；已初始化 handle 通过原 close callback 归还 lifetime pin。
- Engine spawn 直接消费 typed result，第二个 watcher 失败时退役第一个
  watcher 并回收 child。共享 rollback 先释放 descriptors/handles/timers，
  再 reap，避免 reap 错误跳过资源清理；timer 和 reap 兼容异常边界仍待迁移。
- 故障 fixture 扩展为第一/第二 watcher 初始化失败、第一/第二注册失败，
  及运行中 callback rearm 失败；未改变 Windows poll 创建路径。
- 本机 modern CTest 59/59、legacy 8/8 通过。poll fault fixture Valgrind
  0 errors，definite/indirect/possible lost 均为 0；200 bytes still reachable。
  未重跑完整 host/worker pytest 或跨平台矩阵。

### Timer typed acquisition and owner-local list

- timer 创建返回 allocation/init/start typed failure，Session 使用同 owner
  intrusive list 保留原插入顺序，取消/完成/rollback 不再分配 vector 副本。
  uv_close callback 仍是归还 lifetime pin 和销毁 Timer 的唯一位置。
- spawn 直接处理 wait/deadline timer failure；read wait 返回明确错误；
  kill timer 失败直接 SIGKILL；watch 创建失败撤销 watching；deadline
  重新注册失败显式停止进程，避免丢失有限 deadline 后继续无限运行。
- rollback 先释放资源再 reap，reap 前消费 pid，避免异常引起二次回收。
  allocator/FF/thread、公开 API、Windows 平台与 reap 的兼容异常仍存在。
- 新 fixture 注入第一/第二 timer init/start 失败，覆盖 wait/deadline
  部分初始化及 Engine close。运行中 watch/extend/kill 的新增故障分支
  仍需专门注入测试，不能用本 fixture 替代这一验证。
- 本机 modern CTest 60/60、legacy 9/9 通过。timer startup fault fixture
  Valgrind 0 errors、0 definite/indirect/possible lost bytes，200 bytes
  still reachable；未重跑跨平台及完整 host/worker pytest。

### Live timer failure verification and clock submission outcome

- timer fixture 现分别在背景 session 已发布后注入 init/start 失败，覆盖
  read wait、watch、extend、watch+extend、terminate/kill timer 共 10 条路径。
  验证 read/watch 失败后仍可 read/re-watch，失败 watch 不保留 watching；
  deadline 重新注册失败后取消进程，kill timer 失败也能形成真实 terminal。
- Engine startup 的 clock 拒绝直接返回 `EngineClockOutcome`，不再创建
  runtime_error；request_stop 直接消费 timer outcome，去除多余 catch。
- 扩展后的 timer fixture Valgrind 0 errors、0 definite/indirect/possible
  lost bytes，200 bytes still reachable（该次在移除 clock 异常翻译前运行）。
- 最终改动本机 modern CTest 60/60、legacy CTest 9/9 通过；完整
  worker/host pytest、平台矩阵及整个 Engine noexception build 尚未验收。

### Exception-disabled POSIX process boundary

- `process_posix.cpp` 以 `-fno-exceptions` 实际编译；throwing spawn/reap
  兼容入口移到 `process_posix_compat.cpp`。目标文件 undefined symbols 仅为
  libc/POSIX 调用，没有 C++ exception runtime 或 allocator 依赖。
- inherited fd 列表使用 checked realloc owner，分配失败在 fork 前返回
  ENOMEM。实际 spawn fixture 注入分配失败，验证无 handshake、无 fd 泄漏。
- Engine startup rollback 消费 typed wait status，reap 失败作为独立错误
  返回，不丢失 unknown；资源释放及 pid 消费先于 wait status 检查。
- 此项只验收 POSIX process translation unit；完整 runtime.cpp 的 FF、
  thread、公开 ABI 和 Windows 异常边界仍未完成，不等于 Phase 2 完成。
- 最终本机 modern CTest 60/60、legacy CTest 9/9 通过；未验收其他平台。

### Typed physical thread acquisition

- Engine reactor 与 child waiter 使用 `OwnerThread` 包装 uv_thread_create/join，
  start 返回 ThreadStartFailure，无 std::thread 构造异常；公开构造器仍在
  ABI 边界翻译 reactor 创建失败。未 join 就销毁属于 invariant violation。
- waiter 输入为 registry 中保留至 physical join 的不可变 WaitJob
  （owner/id/pid），不取得跨线程 mutable Session access。结果经 executor
  回原 owner，join 后才提交 observed_exit。
- waiter 创建失败直接返回 typed startup failure，回滚已启动 child、
  timers 和 IO。fixture 注入 reactor/waiter 两处 EAGAIN，验证可见错误、
  Engine close 和无遗留 child。仍保留每 child 的阻塞 wait lane；本项
  不声称完成 FF graph/noexception runtime 或 Common Worker。
- thread fault fixture Valgrind 0 errors、0 definite/indirect/possible lost
  bytes，200 bytes still reachable；其他平台尚未验证。
- 本机 modern CTest 61/61、legacy 10/10 通过，包含原 exit/cancel race；
  完整 host/worker pytest 尚未重跑。

### Typed FF flow error channel

- Engine Blueprint、ProcessAwaitable 和 Receiver 改用 FlowFailure，显式
  区分 cancellation、awaitable_create_failed 和 async_submission_failed，
  不再将 std::exception_ptr 作为这条业务 flow 的 error channel。
- awaitable 构造 noexcept，提供 available；Receiver 对尚未启动进程的
  flow failure 经既有 SpawnFailed relation 结算，不遗留仅 flow_done 状态。
- 故障注入探查揭示未解决门禁：Engine 构造/bind 后拒绝下一次
  posix_memalign，实际命中更早的 FF runner/controller 分配并因 bad_alloc
  terminate，不能作为 awaitable allocation failure 的成功证据。该临时
  探查未纳入绿色 CTest；后续必须增加可运行回归并修复 runner admission。
- 原 startup allocator/library exception boundary、public ABI 和全 Engine
  noexception gate 仍保留；此提交不是完整无异常验收。
- 现有本机 modern CTest 61/61、legacy 10/10 通过；这些回归不覆盖上述
  runner 分配失败，也不证明 awaitable 分配失败的 Engine 集成路径。

### Registry-owned FF controller and allocation probe correction

- gdb catch-throw 确认上轮拒绝 posix_memalign 的抛出发生在调用方
  Engine::launch 构造 Session（其 controller 的 lite_ptr 分配），不是
  已进入 reactor 的 runner 调度；临时测试没有捕获公开 API 异常才终止。
  上轮的 runner/controller 定位只是初步推断，此处更正。
- flow_controller 直接嵌入 registry-owned Session，不再独立分配或共享
  ownership。FF runner 使用显式 borrowed controller pointer；当前 FF
  在 owner continuation 调用 Receiver 前重置 cancel handler，Session
  由既有 FlowComplete/physical join gate 保留到可退役。
- 固化原故障触发为实际 Engine fixture：构造/bind 后拒绝下一次
  posix_memalign，命令正常完成且 fault 仍未消费，证明命令不再发生
  该独立 controller 分配；随后命令 returncode 7 可正常交付。
- 不声称所有内存失败已经 covered：Session/registry/FF awaitable 本身
  的分配与全 Engine noexception gate 仍需继续处理。
- 该 fixture Valgrind 0 errors，0 definite/indirect/possible lost bytes，
  200 bytes still reachable。
- 最终本机 modern CTest 62/62、legacy 11/11 通过，保留 exit/cancel
  races；完整 host/worker 与其他平台未重跑。

### Engine-owned blueprint and integration refresh

- Blueprint 改为 Engine 内的 optional owning value；runner 使用显式借用
  view，Engine shutdown drain/join 结束前不销毁 blueprint。去除每图
  独立 lite_ptr 分配及 continuation 引用计数，startup outcome 不再携带
  exception_ptr；start_reactor 本身 noexcept。
- 旧 startup fixture 的 blueprint ENOMEM 期望已改为证明该分配不再发生：
  trap 保持开启，Engine 仍可启动/关闭，uv loop 正确关闭。首次全 CTest
  中其旧断言失败，其余 61 项通过；更新 fixture 后定向 1/1 通过。
- legacy CTest 11/11；flow owner fixture Valgrind 0 errors、0 lost bytes
  （200 bytes still reachable）。全 runtime noexception gate 仍未完成。
- 当前 .venv-native（Python 3.13.5）配合 build/modern + 源码 worker
  跑 tests/test_*.py：158 passed、2 skipped；Pal 对照 checkout 1dd8d0f5。
- 同一现代构建配合 PAL_SHELL_LOCAL_WORKER 指向 build/modern sidecar、
  Pal native-full-owner-lease-checked build 和 1dd8d0f5 源码运行完整
  tests/pal_host：271 passed、1 skipped，157.40s。测试未执行线上激活。

### Typed public session-control admission

- 13 个实际控制入口提供 try_read/watch/extend/unwatch/write/resize/
  terminate/release/release_output/acknowledge/cancel_request/acquire_write/
  release_write，返回 EngineAdmission（PostAdmission 或 ControlInputFailure）。
  已接受 work 仍按原 owner/Event 提交业务结果，accepted 不表示执行成功。
- 原 C++/Python/Portal 入口移至 runtime_compat.cpp，统一将 typed
  admission 翻译成原 invalid_argument/runtime_error 及原诊断；不复制业务。
- 新 fixture 以 -fno-exceptions 编译，调用实际 Engine 检查非法参数与
  unbound/closed 拒绝无事件，以及合法 unknown-session lookup 先 accepted
  后产生 rejected Event。runtime.cpp 本身仍有启动/allocator/ABI 异常，
  本项不宣告整个 Engine exception-disabled。
- 同现代构建 worker tests/test_*.py 158 passed、2 skipped。
- 最终 modern CTest 63/63、legacy 12/12 通过；上轮 host 271/1
  结果不作为本次新 API 的完整 host 重跑。下一项为 launch 的 typed
  admission 和兼容包装分离。

### Typed launch admission and compatibility isolation

- `try_launch` 返回参数、identity exhaustion、Session allocation 或
  publication outcome；Session 使用 nothrow allocation，失败不提交且
  不复用已消费 identity。既有 run 系列与 launch 异常翻译移至
  runtime_compat.cpp，保留原诊断和 allocation 的 bad_alloc 类型。
- native launch 保留已授权命令的非 PTY 限制；allow_privilege 仍仅供
  已经过既有 host 授权的调用者使用，没有新增授权机制或权限。
- `post_compat` 已移除，原生控制和启动都直接消费 typed PostAdmission。
  Windows path conversion、Engine 构造/bind/close 和 callback/library
  边界仍待处理，不能据此宣告整个 Engine noexception。
- 新 -fno-exceptions fixture 直接调用 Engine，验证非法 shell、授权
  PTY 拒绝、注入 Session 分配失败、后续正常退出及 range exhaustion；
  仅成功提交生成 Event，分配失败的 ID 不复用。
- 最终 modern CTest 64/64、legacy 13/13，worker pytest 158 passed /
  2 skipped。完整 host 在本轮 API 拆分后尚未重跑。

### Typed Engine lifecycle and bounded completion storage

- Engine::create 返回 owning Engine 或 EngineInitFailure，区分 capacity、
  allocation、thread、loop、executor；try_bind/try_close 返回生命周期拒绝。
  原构造器、bind、close 的异常兼容包装移至 runtime_compat.cpp。
- Impl 分离 construction/start，失败或未启动的 reactor 不进入正常
  shutdown；启动失败 join 后销毁，成功的 Engine 保持既有 close 协议。
- 完成队列替换为 32 项内联数组，保持完成顺序、可投递结果淘汰及显式
  release 的删除行为。实际 admission 已在启动前预留最多 32 个结果槽。
  Impl construction 不再依赖 deque 分配，移除初始化 bad_alloc catch。
- -fno-exceptions 调用端验证非法 capacity、两层 owner 分配失败、重复
  bind/close、关闭后 bind 和回调内 close 拒绝；真实线程/loop/executor
  故障注入同时验证 typed 与历史异常 API，失败后可以正常启动关闭。
- modern CTest 64/64、legacy 13/13，Worker 158 passed / 2 skipped；
  分配 fixture 补充后在两个 profile 单独重跑通过。startup fixture 的
  Valgrind error summary 为 0；该检查不代表整个 Engine 内存验证完成。
- 此项仍为 Phase 2 增量：runtime 内部容器/业务分配、callback ABI、
  Windows 异常路径和后续 Python 服务 owner 迁移仍未全部完成。

### Local worker consumes typed Engine APIs

- 实际 local worker 使用 Engine::create/try_bind/try_close，以及
  LocalCommandAdapter 的 try_launch/try_*；不再将业务 admission 拒绝
  先转换成异常再转换回 wire 文案。适配器继续消费单调 request identity，
  保留本地 privileged run 拒绝、stdin 分支与原 wire 字符串回复。
- EngineInitFailure 提供统一诊断，兼容构造器仍保留原异常类型。
  STL/codec 分配的外层异常隔离仍在，不能据此宣告 worker noexception。
- 新适配器 fixture 以 -fno-exceptions 编译并调用实际 Engine，验证
  unbound、重复/非法 request、未知操作、非法参数、特权拒绝、真实 stdin
  子进程退出和关闭后拒绝。modern 与 legacy 各自相关 fixture 通过。
- nm 检查 modern local-worker 中没有旧 Engine run/read/bind/close 及
  unsigned-capacity constructor 符号；CPython 兼容 API 继续独立保留。
- 本轮最终完整 host（显式 modern local worker 路径、Pal native core）
  271 passed / 1 skipped，156.77s；Worker 158 passed / 2 skipped。
  未运行线上激活。两 profile 构建通过；相关 CTest modern 4/4、legacy
  3/3 通过，本轮未重新运行无变更的全部 TLC/Engine 竞态测试。

### Typed reply writer startup and dependency allocation boundary

- 实际 modern local worker 使用 LocalReplyWriter::create，返回 owning
  writer 或 invalid_limit/allocation/thread/loop/executor/poll failure。
  writer 用 OwnerThread 替代 std::thread；启动失败先 join，失败对象
  析构不提交正常 stop，也不 shutdown 调用者的继承 socket。
- LocalReplyQueue 提供 nothrow 初始 sentinel 分配；空 owner 的清理安全。
  Writer 内联持有 optional executor，移除额外 executor owner 分配及
  exception_ptr。无使用者的旧 writer 抛异常构造器已删除。
- FF 内部 std::make_shared 分配仍在独立 local_reply_writer.cpp 中
  将 bad_alloc 转为 typed allocation。该依赖边界仍需异常支持，不能
  把本项称作完整服务 noexception；writer 业务头与调用 fixture 已在
  -fno-exceptions 下编译、执行。
- 故障 fixture 覆盖 writer/queue allocation、线程、loop、executor、
  poll 及真实 FF bad_alloc；每项验证 loop close 平衡、失败后原 socket
  可收发，最终成功 writer 能送出字节、重复 stop 并物理 join。
- queue/writer/startup/TLC 4/4 通过；原 writer 压力、并发、背压、peer
  close fixture 改用 factory 后继续通过。startup Valgrind 0 errors，
  32 allocations 全释放，退出 0 bytes。
- modern、legacy 构建通过；新增 build/modern-service 的 Release +
  BUILD_TESTING=OFF + generated/Lease checked worker 构建通过，确保
  新 writer 库不依赖测试目标存在。仅本地构建，未激活安装。
- 实际 modern worker 的 native/package/lifecycle host 回归 36 passed；
  删除最后旧 writer 构造器后，native host package 再跑 1 passed。
  本轮未重跑完整 host/worker 全集，上一轮完整结果不能替代本轮全集。

### Common Worker output reservation owner (Phase 3 increment)

- 新 native/service/OutputReservations 独立拥有 operation identity 集合、
  去重、固定每操作预算、容量 admission 和释放；不依赖 Python/transport/
  process。此处是资源 registry，不引入执行/授权业务状态机。
- 实际 Worker 删除 Python reservation set；仅保留转发 count、reserve、
  release 的薄 facade。metadata 与普通/特权 admission 的预算判断统一
  读取 C++ owner。重复 reserve 不重复计费；未知/重复 release 无副作用。
- 特权校验、签名、approval 消费顺序及原 release/confirmed failure
  时点不变。未把未知结果当作可回收资源；没有更改管理员 helper。
- 新 native symbol 缺失时走既有 native_incompatible 检查并关闭 Runtime。
  仍使用既有 Portal/CPython 适配；整个 Worker 的 Python event loop、
  operation journal、event sequence 和输出签名尚未迁移，不能据此
  宣告 standalone native common worker 完成。
- 预算用除法作容量比较，避免 uint64 乘法溢出；保留 operation ID
  128-byte 校验。STL registry 分配仍遵循现有 allocator/ABI 异常策略，
  本轮 noexception fixture 不证明 OOM 行为已全部 typed。
- modern/legacy 构建和独立 -fno-exceptions reservation fixture 通过。
  Python 对旧 set/count oracle 做 4,000 步确定性对拍，并覆盖 facade
  capacity、幂等、非法身份与无效配置。Worker 全集 161 passed / 2 skipped。
- 补充兼容性检查后 reservation/remote 31 passed；实际 local worker 的
  native host package 1 passed。Portal 新导出类型出现同 Runtime 的
  __module__ DeprecationWarning，当前不影响测试但尚未修复。

### Native Worker operation identity index (Phase 3 increment)

- Worker::_record 的身份去重、fingerprint 冲突与容量决定移入独立
  native/service/OperationIndex。已有 record 在容量已满时仍可 replay
  或报告 conflict；没有通过自动淘汰恢复容量。index 按 Worker 实例隔离。
- Python Operation 不再保留 fingerprint 副本；approval_payload 读取
  原生保留值，stdin 擦除后仍以原始 canonical method+args digest 对拍。
  canonical/digest 计算与 result/error/approval payload 目前仍在 Python。
- 原生记录带单调 generation；读取 fingerprint 与 forget_unsubmitted
  都校验 exact generation。同 ID 在未派发撤销后重建，旧引用不能读到
  新 fingerprint，也不能删除新记录。generation 不回绕复用。
- 实际撤销仅用于 Python payload 建立失败或未提交的超大审批 envelope；
  不用于完成、超时、断连、未知执行或 output release。未改变鉴权及签名
  顺序。native symbol 缺失沿用 native_incompatible fail-closed 检查。
- 独立 noexception C++ fixture 覆盖 replay/conflict/capacity、无效输入、
  instance isolation 和 stale generation。Python 用旧 dict admission
  规则做 4,000 步对拍，并验证 stdin 擦除后的 fingerprint、构造失败
  rollback 及 stale Python Operation 的拒绝。
- 本项是 identity registry，尚未迁移 execution/approval 生命周期状态机、
  task/receipt、query 等待及结果 payload owner；不宣告整个 journal 或
  standalone native common worker 完成。STL/CPython 分配仍有异常边界。
- 最终 modern/legacy 构建通过；两 profile 的 operation index 与
  reservation fixture 各 2/2 通过。Worker 全集 165 passed / 2 skipped；
  未重跑本轮未改动的完整 host/TLC/Engine race 集合。Portal 类型命名
  的 __module__ warning 仍在，新增 OperationIndex 同样受影响。

### Generated Worker journal state and native result ownership

- OperationIndex 现在拥有 generated WorkerOperation 状态及 serialized
  result/error。Python Operation 不再保存这些字段，property 从 native
  owner 解码副本；修改返回 snapshot 不会改动 journal。输入 args、授权
  metadata、asyncio waiter 目前仍未迁移，查询/执行仍经过 Python 适配。
- 单一 worker_operation.inc 生成 C++ transition table 与 TLA relation。
  保留现有 Worker 的重复结算，包括 shutdown accepted 后改报 failed，
  不把 journal complete 误当作子进程 terminal。File receipt retirement
  仅可在 Complete 上替换 result；settlement 与 result buffers 在同一
  owner 调用内提交，取得字符串所有权之后不分配或调用外部代码。
- prepare/commit/settle/replace/forget 全部先校验 exact generation。
  Forget 仅在 Pending/ApprovalRequired 有 generated edge；已完成记录
  不能因 output release 或其他 cleanup 被 index 丢弃。Pending 本身
  不证明尚未执行，调用者仍必须履行 forget_unsubmitted 的前置条件。
- 新 guarded TLC 检查 current-generation invariant、TypeOK、generated
  relation drift，并要求移除 generation guard 的 mutant 产生反例。
  另有 2,000 步 legacy settlement 对拍及 stale/重复转换、结果副本、
  JSON 编码失败不改变已保存结果等实际绑定测试。
- Jacquard 同一 pinned revision 作为普通 Worker 构建依赖，archive
  SHA256 07e1f151e255bf2d4dfac54639fe6f1ab1f7b7c9c35e9013ec1842efcd768ea2；
  fresh downloaded headers 与原本地 pin include 树一致。新增
  WORKER_JOURNAL_VERSION=1，旧 binding 显式拒绝，没有 Python 状态回退。
- 安装 smoke 实际发现 pinned Jacquard 无 LICENSE 文件或许可声明。
  已纠正 THIRD_PARTY.md 旧 MIT 标注；安装真实 README 作为 source notice，
  不把它当作许可授权。此项仍是发布前待澄清问题，不宣告 release 可用。
- 完整 host 首跑 270 passed / 1 failed / 1 skipped：暴露上一批 index
  未支持运行中修改 operation_limit。现已补 native set_limit，缩容保留
  旧记录、允许 replay/conflict、仅限制新记录；修复后 remote file host
  全部 14 passed，另增缩/扩容回归。未把首跑结果报告为全绿。
- 最终 Worker 全集 168 passed / 2 skipped。modern 与 legacy 构建通过，
  operation index fixture 与 generated/guarded/mutant TLC 通过；默认
  legacy 路径本地安装后 journal 7 tests 通过。wheel test-command 加入
  journal 与 reservation 回归。独立 journal Valgrind 0 errors、0 bytes
  at exit；不据此宣告全 Worker sanitizer 验收。未执行线上激活。

### Native latest-event owner and Worker cursor

- 实际 Worker 删除 Python events dict 与 cursor counter，改用独立
  native/service/WorkerEvents。native owner 持有每个 native output 的
  最新 serialized snapshot、execution association 与全局事件 cursor；
  Python 仅做 JSON/wire 适配及仍未迁移的 asyncio changed waiter。
- 独立 WorkerEventCursor 类型区分全局轮询 cursor 与 process 的
  EventSequence。保留旧逻辑：每次 observation 都推进 cursor；非终态
  unwatched observation 移除旧事件；终态即使 unwatched 也保留。
  查询依当前保留记录判断 after（不能仅看最高 cursor），排序并按32分页。
- 初始回复晚于终态 event 时，associate 只修改已存在事件的 execution ID，
  不推进 cursor、不创建被 release/unwatch 删除的记录。普通与特权执行
  都经过同一 owner；未改变授权、命令或传输身份。
- 核心用 typed Publication 返回非法 output/cursor exhaustion。cursor
  达到既有 v3 after 的`2^63-1` 上界后拒绝继续发布且不覆盖旧事件，
  不回绕；除此边界保留已有 wire 行为。普通 release 不推进 cursor。
- EventPage 通过显式 Portal converter 生成 Python 副本；修改原输入或
  page 中的字典不影响 retained snapshot。实际 facade 不保留事件副本。
  WORKER_JOURNAL_VERSION 升为2，拒绝混用旧扩展，不启用 Python fallback。
- 原生 -fno-exceptions fixture 覆盖 cursor 空洞、终态保留、迟到关联、
  删除后关联拒绝、40项分页、替换排序、cursor exhaustion。Python 对原
  dict/cursor oracle 做4,000步对拍。STL/ABI allocation 仍是异常边界，
  不能将 fixture 的构建选项等同于全部 Worker 无异常。
- modern 与 legacy 构建/原生 fixture 通过；本地安装后的 event tests
  3/3 通过，已加入 wheel test-command。独立 event owner Valgrind
  0 errors、73 allocations 全释放、退出0 bytes。未执行生产安装或激活。
- Worker 全集171 passed / 2 skipped；Portal 的类型 __module__ warning
  仍存在。完整 host 回归另记最终结果，不以局部测试替代端到端门禁。
- 本轮完整 host 最终271 passed / 1 skipped，154.65s；覆盖终态事件、
  迟到回执、watch/unwatch、释放后恢复与上一轮 journal 容量修复路径。

### Native Worker retained output metadata owner

- Worker 的 token→snapshot、native ID→token、native ID→operation 三份
  Python map 合并为 native/service/WorkerOutputs 单一 owner。关联可先于
  observation，但只有已发布 snapshot 计入输出/active 数及 session 校验。
  零 output 的既有失败 receipt 关联不产生输出资源。
- 保留稳定 token 与原迟到事件规则：终态 snapshot 不被非终态 observation
  覆盖，后续终态可以刷新；发给调用方的 observation 仍采用当前 event。
  token 冲突拒绝且不改变已有绑定。Engine 确认 release 后才删除元数据，
  并返回 operation ID 给独立预算 owner 释放 reservation。
- Python facade 只做序列化；已知 inline bytes 字段用 base64 无损保存，
  get 返回副本。HMAC snapshot proof、UUID、epoch、异步调度及输出文件读取
  仍在 Python，不能据此宣称 Common Worker 或 Phase 5 已全部完成。
  WORKER_JOURNAL_VERSION 升为3，拒绝混用旧扩展。
- 原生 noexception fixture 验证 provisional association、终态保护、冲突、
  active 数、重复 release 和 owner 隔离；Python 对原三 map 做3,000步
  oracle 对拍，并检查 Unicode 路径、binary bytes 和 detached snapshot。
- modern/legacy 构建及原生 fixture 通过；本地 prefix 安装后的专项3项通过，
  加入 wheel test-command。Valgrind 0 errors，退出0 bytes；Worker 全集
  174 passed / 2 skipped。Portal 类型 __module__ warning 仍待处理。
- 首次 host 全回归发现 PTY write 的 input_accepted 控制回执被新 owner
  错当成非法 process state，造成2项失败。修正为显式
  variant<ProcessState, ControlStatus>，控制回执不伪装成 running；
  终态保护仍只由 ProcessState 判断。oracle 已加入控制回执。
- modern CTest 71项中70项首次通过；剩余 v3 projection parity 的 fixture
  仍手造旧 outputs dict，更新为实际 native facade 后单项复验通过，
  54组投影一致。legacy profile 不注册该 passive-adapter 测试。
- 修复控制回执后的完整 host 回归271 passed / 1 skipped（163.03s），
  包括 detach/reconnect PTY 和真实 sidecar 保留会话路径。未执行生产激活。

### Native file transfer retention (Phase 6 increment)

- WorkerFiles 的 uploads/blob/reserved 三份 Python 状态已移除，实际
  protocol-v1 使用 native/service/FileTransfers。C++ 统一持有原始 bytes、
  expected digest、声明大小、pending/complete 状态及 byte reservation。
  Python 不保留上传或 blob 副本，仅做 JSON/base64/crypto ABI 适配。
- 保留原128KiB分片、32MiB blob、offset/no-gap、重复分片比较、完成后
  不再接受 upload chunk、digest mismatch 保留 pending 且不可读取、
  release 幂等与 quota 缩小不驱逐已有结果。只有完成验证才发布 blob。
  chunk read 只跨 ABI 复制所需分片；完成时 hashlib 暂需完整 bytes 副本，
  尚不是最终全部 native crypto/codec 边界。
- result retirement 在 native transfer owner 内先准备新摘要再删除原 blob；
  预算或插入分配失败保留旧内容。operation receipt 仍通过 native journal
  setter 更新；这不是跨两个 owner 的整体无分配事务。
- FileRegistry/共享 File Core 继续拥有 scope/revision/编辑授权及文件效果；
  本增量不宣称建立了 Pal/worker 单一 Native File authority，Phase 6
  总体仍未完成。journal capability 升为4，拒绝混用旧模块。
- noexception native fixture 与2,500步旧实现 oracle 对拍通过；binary bytes、
  digest failure、分片上界、replacement failure 和独立 owner 均覆盖。
  新增真实 file_result_release 容量故障测试，原 operation receipt/文本保持
  可读，恢复预算后可退役并保留 effect receipt。Worker 全集178 passed /
  2 skipped；modern/legacy 构建通过，工作区安装后3项专项通过。
- Valgrind 0 errors、5 allocations 全释放、退出0 bytes。Portal 的
  __module__ warning 仍存在。package verify 只导入 FILE_PROTOCOL_VERSION，
  native owner 导入延迟至 WorkerFiles 构造，避免纯 manifest 检查加载扩展。
- 两个 package 路径修复后单独复验2 passed（Native resident 与真实 remote
  package discover/reload）；实际 file worker+transfer 专项8 passed。
- 当前 Pal 主线1dd8d0f5 的 export --check 检出 file_state.py、
  session_state.py 和 SOURCE.json 相对既有68b4f963 pin 漂移；这属于
  共享引擎后续同步项，不能把 transfer owner 迁移当作 export 门禁完成。

### Shared File Core export synchronization

- 通过 Pal 原 exporter 重生成 file_state.py/session_state.py/SOURCE.json，
  不手改文件授权算法。变更包含 scoped file_commit_port 的默认 filesystem
  边界、logical turn context/visible-result 与 prepared restore 支持。
- git ls-remote 确认 Pal main 已发布 b856de61eac9aafbc013801c2594e9f2feb3e157；
  与本机1dd8d0f5 的全部 exported inputs、exporter、LICENSE 逐项 git diff
  相同。SOURCE revision 和两个 CI workflow 的 Pal pin 统一到已发布版本，
  release 默认/备用/Bunshin checkout 同步，未更改其他设备或安装。
- export --check 通过；Worker 全集178 passed / 2 skipped，Pal 的 registry、
  read ranges/read/edit/write/cache 文件契约129 passed。这里仅同步共享
  Python authority；Native File Service 的单一 authoritative 实现仍待迁移。
- 上一 transfer 批次完整 host 首次269 passed / 1 skipped，两个 package
  verify 失败经延迟 import 修复后逐项复验通过；本轮另做完整 host 回归。
- 同步后的完整 host 回归271 passed / 1 skipped；两个 package 路径
  已纳入本轮全集，最终无失败。未执行生产安装、激活或远端升级。

### Native remote ExecutionGate owner (Phase 4 increment)

- 实际 Hub/RemoteSlot 的 ExecutionGate 改为 native/service/RemoteGate。
  C++ 持有每个 operation 的 kind、phase、epoch、session/output evidence、
  hold/control 标志及 retired tombstones；Python 无 operation/retired map
  权威，inspection 返回 detached 副本。旧 Python owner 仅留 tests/oracles
  对拍，生产没有 fallback。REMOTE_GATE_VERSION=1 拒绝扩展混用。
- 原生 owner 实际执行 claim/replay、control identity conflict、bind/sign、
  unknown/not-started、restore、reconcile、snapshot/result、epoch change、
  release；先保留 tombstone 再删除 live evidence。输出/session 冲突和
  stale epoch 不得替换已知证据，退役后 restore 不能 resurrection，
  unsigned preparation 与 signing/unknown effect 分别处理。
- Slot 的 session busy 扫描移到同一 native owner，status reasons 也在
  native 计算；普通热路径不再为这些判断跨边界 materialize 全部字典。
  native entry 规范化已知字段，不保留任意动态 Python metadata。
- native/domain/remote_gate_generated.hpp 由 checked TLC export 机械生成，
  生产使用其中的 typed Kind/Phase/Event 转换及 permitted identity/epoch
  guards。独立 Jacquard audit 仍保留对拍；不以 detached audit 代替本轮
  实际生产 owner。check_remote_tla.py 同时校验 native 产物漂移。
- 新原生 noexception fixture 验证 claim、foreign identity、late snapshot、
  output conflict、wrong-epoch release、tombstone、control busy、epoch change、
  signed unknown 不可 cancel 与 owner 隔离。5,000步随机 public API traces
  与旧 owner 对拍，包含10个独立 owner 生命周期；比较 known evidence、
  phase、error/effect、retired、current epoch、status 和 busy decisions。
- 原 formal typed-transition 测试改为直接调用编译后的生产 reducer，
  任意内存注入不再是 facade API；旧可变字典测试改走 claim_control 或
  restore，并新增 inspection mutation 不可改写权威的负例。
- Worker 全集180 passed / 2 skipped；gate/admission/formal 专项48 passed。
  modern/legacy 构建与 native/generated fixtures 通过。TLC v1.7.4 经原
  pinned SHA256 校验，14项 safety/liveness/mutant/witness checks 全通过，
  Python 与 native production facts 都与 TLC 导出一致。Valgrind 0 errors、
  6 allocations 全释放、退出0 bytes。Portal __module__ warning 仍存在。
- 本增量不等于 Phase 4 完成：Hub sidecar/Slot 的连接、generation pin、
  admission waiter、RPC exactly-once/teardown，以及 Router tickets/contexts
  仍有 Python ownership；完整 Host 与 package 回归另记最终结果。
- 最终完整 Host 271 passed / 1 skipped（157.56s）；本地 prefix 安装后
  5,000步对拍与 inspection 负例通过。新增 claim 不能注入 delivery/session/
  output evidence 的原生负例，所有 fresh claim 从 absent 开始；最终
  core/generated fixture 与48项 gate/admission/formal 专项复验通过。

### Native resident route registry and host artifact

- 发现上一轮 remote gate 的真实打包缺口：gate 位于 _pal_shell_runtime，
  正式 Hub wheel staging 原本只提取 RPC/observation 与 worker Python，
  本机 PYTHONPATH 的完整扩展掩盖了缺件。现抽出独立 _pal_shell_host，
  gate 与 Router registry 均在该无 Engine/transport/executor 依赖的 DSO。
  _pal_shell_runtime 不再导出 gate；没有兼容 alias 或 silent fallback。
- 正式 wheel→palpkg、真实 host package fixture、hub_dependency_root、
  hooks verify、sidecar startup 都显式携带/校验 host artifact 与版本。
  resident 按自身 plugin generation 的确切路径加载，缺件不借 sys.path
  中已导入的其他 DSO。ldd 检查只有 C/C++ 标准库，无 libuv/Engine。
- native/service/RouteRegistry 统一拥有 Router ticket typed fields、最新
  serialized raw result、operation/public-session 两个索引、public ID 和
  RPC sequence counter、worker epoch frontier/retired epochs、event cursors。
  Python facade 只有 registry/handle 或 view，无 ticket/state/index 副本。
  known target/operation/origin/kind 在构造后不可被 setter 改写。
- 索引与 in-flight handle 各持有显式引用，最后一个引用退出后销毁 record；
  删除 operation/session 索引不使迟到 reply 的 handle 悬空。handle 单调
  不复用；pop 将索引引用转给返回值；copy/deepcopy 保留同一记录；拒绝
  跨 registry 绑定。两个索引保留原 Python dict 插入顺序与替换行为。
- epoch observation/rejection、retired-epoch 禁止恢复和 adoption 的 worker /
  ticket epoch 核对进入 native owner。view 仅用于检查；RPC/adoption
  热路径不再 materialize 整个 epoch table。fresh index/count/read 可直接
  返回空视图，第一次远端 mutation 才创建唯一 native owner。
- 初次 Host 全集270 passed / 1 skipped、1失败，揭示纯 local sandbox 只有
  bundled executable，不应依赖 host DSO。修复为 lazy remote owner，且
  原真实 bwrap 测试显式新增禁止 _pal_shell_host import；修复后的真实
  sandbox、missing-artifact、exact-generation 与 registry专项8项通过。
- native noexception fixture 覆盖索引/handle退役、同值重绑、迟到 handle、
  worker frontier、旧 epoch/sequence、cursors 与 owner 隔离；Python
  1,500步 index/order 对拍、3,000步旧 frontier oracle、copy/result isolation、
  immutable identity、native adoption epoch 负例通过。host loader三项测试
  覆盖自身 DSO/缺件/marker。52项远端原回归+registry专项首次通过，加入
  loader/adoption后的远端专项56 passed / 1 skipped。
- native record/registry 自身不触发 RPC、不重试命令、不获取授权。控制和
  delivery context、input pin、host consumed frontier、completion、cache、
  async poll/reconcile/teardown 仍有 Python ownership，Phase 4/5 未完成。
  这里只是 actual storage/index/epoch ownership 迁移，尚非完整 native router。
- gate 从 Worker DSO 抽出后，实际 installed-prefix gate/route fixtures 与
  native -fno-exceptions checks 通过；RouteRegistry Valgrind 0 errors、
  12 allocations 全释放、退出0 bytes。Worker 最终184 passed / 2 skipped。
- 第二次完整 Host 267 passed / 1 skipped、7失败，均为 packaging stage
  顺序污染：single-phase CPython 扩展的 module_from_spec 可把临时路径模块
  发布到 sys.modules，后续测试据此寻找已删除的 DSO。loader 现在在成功/
  失败后恢复之前的 sys.modules 条目，或移除新条目；其本代模块由 facade
  自身持有。新增 assert 全局模块 identity 不变，按原失败顺序的9项
  package/native-resident/lifecycle 回归通过；完整 Host 再做最终复验。
- 最终完整 Host 274 passed / 1 skipped，覆盖已修复的 loader 顺序污染、
  real Native resident、real sidecar、package lifecycle、sandbox role 和
  late receipt/epoch fencing；Worker184 passed / 2 skipped。最终 installed
  prefix 的 route/gate专项6项通过。未做生产安装、激活或远端升级。

### Native RPC pending request lifetime

- rpc_transport.h 的 active requests 改由 Channel 的 unique_ptr registry
  唯一拥有；Pending 内嵌 blueprint/controller，FF runner 使用 borrowed
  blueprint 与 controller，external_async 的 context/result 都仅借用
  Pending。删除 shared_ptr<Pending>、shared runner/keepalive 环和对
  pending holder 的额外 new/delete；FF continuation 保留内部运行状态。
- response/cancel/timeout/close 先从 active 表取出唯一 node，再发出一次
  callback；node 进入无分配 intrusive retirement chain，后续 timer 或
  uv_close callback 在 FF 回调栈退出后迭代销毁。capacity/closed-before-send
  直接回复，不启动 graph。native request/queue limits 保持32/8MiB。
- 移除 timeout expired vector 和 retired vector 的回调时分配；receiver
  直接建立 owning Python bytes envelope，不在 noexcept receiver 再分配
  C++ frame。入站 response 的 payload 在摘除 node 前准备，分配失败时
  finish 仍能终结该 awaiter。request timer start 失败进入统一 close。
- 新增 embedded-CPython/native fixture（不启动 Worker/Engine），真实
  socketpair + libuv + FF 覆盖重复 cancel、正常/迟到 duplicate reply、
  deadline、32项容量拒绝、close/drain 和 allocation failures。49次请求
  结果逐项只完成一次，active/retired 在 drain 后为空；前12个 setup/send
  allocation 位置加一次入站 frame 故障共实际注入9次失败。
- Linux 用 linker --wrap 对 operator new 做故障注入，未替换 allocator /
  deleter，Release 与 Valgrind 都运行同一故障路径。最初全局 new/delete
  fixture 与 Valgrind interposition 冲突，已替换该夹具；最终没有 suppression。
  其他 POSIX profile 不启用 Linux linker fault capability；未声明已在
  macOS/Windows 做故障验收。此 fixture/FF ABI 仍使用 C++ exceptions。
- modern/legacy 构建、native fixture 通过；工作区 prefix 安装后的真实
  transport测试8 passed / 1 skipped。Worker 全集184 passed / 2 skipped，
  Host 全集274 passed / 1 skipped（155.47s）。Valgrind 0 errors，definite /
  indirect / possible lost 均为0；394,508 bytes / 9 blocks 仍 reachable，
  栈归于 libpython 的初始化/全局对象，不能报成整个进程退出0 bytes。
- Loop 的 std::thread/promise/future/mutex、Channel/Loop shared ownership、
  Python Connection Future/waiter 与 transport/admission 协调仍待后续迁移；
  这批只完成实际 native pending/FF lifetime，不代表整个 Phase 4 完成。

### Native RPC Loop startup, admission and physical join

- RPC Loop 的 owning std::thread、promise/future startup receipt 与 admission
  mutex 已移除。复用 OwnerThread，Loop 自持 ready/joined latch、typed
  InitFailure 与 checked FF executor。实际 Python loop_new 走 typed create，
  失败先 drain 已创建 handles 并 join，再返回 ABI error；C++ throwing ctor
  仅保留为兼容构造。executor object 保留到 Loop 销毁，晚到拒绝调用不读
  已销毁的 executor storage。
- native close_gate 保护接纳至执行完成；256 queued-task 预算保留原语义，
  执行中的 task 不占 queued 数，但持有 close ticket。try_post 回报 accepted /
  closed / capacity / allocation_failed / executor_rejected，并回滚拒绝计数。
  FF 的1024-slot queue 为唯一 shutdown/probe 预留 control 空间。
- close 先关 admission，owner 等所有接纳 ticket 排空，再关闭 Channel /
  shutdown timer / executor；多个 close caller 共用唯一物理 join。paused
  publisher 不得让 close 提前结束；shutdown timer start 失败使用 bounded
  FF control entry 重查。task exceptions 转成 channel failure，而非穿出
  noexcept executor callback。Py_DECREF 前先移出 drained channel registry 并
  发布 joined，避免 finalizer 重入等待同一 joiner。
- 发现并修复真实 teardown abort：保存的 OS thread ID 在 join 后被新线程
  复用，GC capsule finalizer 被误判为 callback thread。owner affinity 现在
  只在 owner_running 期间有效；native fixture 显式模拟 ID 复用。最终原生
  callback 上主动 loop_close 仍被 ABI 拒绝，外部 caller 可继续安全 close。
- loop capsule 释放先 pin root 并完成外部 drain，避免 queued closure 的
  最后一个 LoopPtr 在 UV 回调线程销毁仍运行的 Loop。Channel capsule /
  holder 在接纳 socket work 前分配，分配失败不留下无 handle 的活 poller。
  内部 close diagnostics 使用 literal/libuv 常量，finish 不再分配字符串。
- Python Executor/Channel close 共用 shielded close Task；一个 waiter 取消
  不取消 native drain，其他 caller 必须等待同一次关闭。Channel 仅在
  native closed 后释放 socket/handle，executor 已 closing 时沿其统一关闭
  路径等待。新增 cancel/concurrent-close、fd lifetime、native owner-thread
  rejection、root capsule release regression；transport12 passed / 1 skipped。
- Linux linker fault fixture 验证 object/thread/loop/executor/allocation/timer
  六类 startup failure 的 starts=joins、loops=closes；256项 queued work、
  concurrent closer、delayed admission、timer failure fallback、task throw、
  owner-thread rejection 与 joined thread ID reuse 通过。modern/legacy
  构建及 Loop/Pending 两项 native tests 通过。Linux fixture 没有把这些
  证据扩展为 macOS/Windows 的已执行验收。
- Valgrind Loop fixture 0 errors，43 allocations 全释放、退出0 bytes；
  Pending fixture 49次结果/9次 allocation fault 仍通过，0 errors/lost bytes，
  保留此前已记录的 libpython reachable globals。整个 FF/CPython transport
  仍是 exception-enabled ABI；不据此宣称全服务无异常。
- 原 Host 全回归和一次 installed-prefix test 在上述 GC/thread-ID 问题上
  abort，已保留日志；修复后的完整 Host274 passed / 1 skipped（157.14s），
  再次完整复验另记最终结果。Worker全集188 passed / 2 skipped，工作区
  prefix 安装后的13项 transport 测试12通过/1skip。
- Channel/Loop capsule 的 shared keepalive、Python Connection pending Future /
  reader、Slot admission/connection ownership 仍在后续清单；此次完成的是
  实际 Loop 的启动/接纳/关闭/join，不是 Phase 4 总体验收。
- 包含最终 capsule drain 修改的完整 Host 再次274 passed / 1 skipped
  （156.40s），无 abort。未做生产安装、激活或其他设备变更。

### Native Slot request scopes and admission

- 实际 RemoteSlot 的 operation_requests set、session_locks dict/asyncio.Lock
  和 RequestAdmission active/deque 状态迁入 native/service/SlotRequests。
  每次 RPC 取得单调、不复用的 scope token，同一 owner 管 operation-key
  排他、(optional epoch, session ID) 排他和 permit lifecycle；native scope
  不授予执行/特权权限，ExecutionGate/Worker journal 保持各自权威。
- native Jacquard SlotPermit 区分 Idle/Queued/Granted/Active/Rejected/Retired。
  授出后必须 acknowledge 才交付 caller；cancel 依据 native phase 退回
  已授容量并选下一 FIFO waiter，重复 release/过期 token 不得偷走新 scope
  的 operation/session 绑定。permit 退出先归还容量，外层 result/failure
  bookkeeping 完成后再 finish scope，保持 guard 的原生命周期。
- Admission Python facade 仅保留 asyncio Future 引用、timeout 配置与通知；
  native 选择顺序/状态/预算，Python 不再保存 queue/counter 或 session
  exclusion 权威。手动 acquire 返回显式 scope，release 接受同一 owner
  的 scope；内部调用和测试同步更新。capacity/queue_limit 的动态调整、
  shrink 不驱逐已接纳 work，以及 close 前已授出的 grant 均与旧实现一致。
- rejected waiter 的 native list 保留到 scope cleanup，close 可再次返回
  未清理的 rejected identities；通知结果分配失败可重试 close。创建
  scope 的 native index publication 用 rollback guard，ABI reply/Scope
  wrapper 构造失败回收未提交身份。没有启用 Python state fallback。
  SLOT_REQUEST_VERSION=1 加入 package hooks 和真实 Hub startup 检查。
- native -fno-exceptions fixture 覆盖 FIFO、cancel-after-grant、guard 跨越
  permit、stale finish、同 epoch/session 冲突、其他 epoch 独立、close
  notification 重放、close 前 grant、budget shrink、重复 release 与清空。
  Python 对旧 asyncio owner 做8轮/1,200步调度轨迹对拍，逐步比较 active、
  queued、closed 和 starts/end/error/cancel log；另验 foreign scope、无效
  re-acquire 不取消现有 grant、迟到 release 不移除新绑定和重复 close。
- ShellSlotPermit.tla/cfg 来自实际 native .inc emitter；generated relation
  drift、TypeOK/NoStuck、current-scope guard 正例和移除该 guard 的 mutant
  counterexample 通过。该模型覆盖 permit topology/identity guard，不将其
  等同于完整 Slot queue/connection 的形式化证明；FIFO/counter 与旧实现
  的耦合另由 native/trace/真实 RPC 测试验证。
- modern/legacy 构建及 native fixture通过；专项24 passed；安装到工作区
  prefix 后4项 trace/scope测试通过，已加入 wheel test-command。
  Worker 全集192 passed / 2 skipped；Host 全集274 passed / 1 skipped
  （158.52s），包括 sidecar、detach、queue timeout、control cleanup、
  lost reply 和 package lifecycle。Valgrind 0 errors，34 allocations
  全释放、退出0 bytes。Portal __module__ warning 仍存在。
- 连接建立/重连 lock、FdLease、Connection 的 pending Future/reader 和
  Slot teardown 仍有 Python ownership。此增量未完成整个 Phase 4；也
  不将其视为 Phase 5 delivery 或 Phase 6 Native File authority 的完成。

### Native Connection waiter ownership and response dispatch

- 实际 Connection 的 pending Future dict、request sequence 与 closed 权威
  迁入 native/service/ClientRequests；每个 record 独占一个 owning Python
  Future 引用，32项容量计入已完成但尚未退出 exchange scope 的请求。
  普通 wire ID 单调且溢出拒绝；legacy ID 0 另带不复用 generation，
  旧 finally 只能 finish 原 generation，不能移除下一轮 hello/auth waiter。
- Jacquard ClientWaiter 明确 Awaiting/Completed/Retired；native owner 检查
  once-only completion、cancelled/done Future、expired/unexpected ID，
  close 用固定32项 identity snapshot 结算未完成 Future，重复通知保留
  已确认结果/异常。finish 先摘除 record，再调用 Python cancel，避免
  cleanup 回调重入仍可操作旧身份。纯 owner 用 typed admission，ABI
  保留 Python/C++ allocation exception 翻译，不宣称整个 RPC 无异常。
- _pal_shell_rpc.ClientRequests 为 GC-aware heap type，tp_traverse 访问
  Future/type，tp_clear 先摘除 owner 指针再释放引用；Future callback
  捕获 owner 的环可被收集。正常业务变更校验 CPython thread-state ID
  归属，其他线程不能 settle/finish/retire/fail_all；GC 引用遍历/释放
  是解释器生命周期边界，不把 GIL 当成业务 lane 授权。
- 移除 Connection 独立 reader Task。Channel 在原 asyncio owner loop
  分发 raw frame/closed/native response 通知；Future 表/序列不再放回
  Python。Worker/askpass 的 queue receive adapter 保持原接口，协议版本、
  nonce/Ed25519 验证、MsgPack、RemoteError 翻译仍在现有可信边界。
  pending/sequence 只提供兼容观测视图，不可修改 native 权威。
- Connection close 与既有 Channel/Executor 一样共用 shielded drain；
  caller 取消不取消真实关闭。exchange 保留对应 Channel 局部引用，
  close 清空 Connection.channel 后的 cancel 不访问 None。ABI capability
  CLIENT_REQUEST_VERSION=1 加入 package hooks、Hub startup 和 client。
- native -fno-exceptions fixture 覆盖32项边界、completed 占位、legacy
  generation、重复/stale finish、exact uint64 exhaustion、close 和清空。
  Python 验证 Future cycle GC、heap-type refcount、跨线程拒绝、重复/
  异常/expired frame、native callback 一次性结算、shared close/cancel。
  冻结 df6d491 Connection 为独立 oracle，七类正常/取消/timeout/capacity/
  duplicate/unexpected/disconnect 调度逐点比较结果、错误/effect、pending
  IDs、sequence、close 和 send/cancel log，最终轨迹一致。
- ShellClientWaiter generated relation drift、TypeOK/NoStuck、generation
  guard 正例及移除 guard 的 mutant counterexample 通过。该有限模型
  证明 topology/identity guard；CPython GC 和真实 wire 行为另由测试
  验证，不把模型扩展成完整跨进程交付或关闭证明。
- modern/legacy Release 构建通过；完整 modern CTest 81/81 通过，
  最后 ABI thread-affinity 增量后 owner/model 专项再次通过。最终
  Worker 全集206 passed / 2 skipped，Host 全集274 passed / 1 skipped
  （155.72s）；工作区 prefix 安装后 owner/transport 26 passed / 1 skipped。
  native owner Valgrind 0 errors，73 allocations 全释放、退出0 bytes；
  这条证据针对纯 native fixture，不是整个 CPython/Worker 进程的内存
  退出声明。Portal __module__ warnings 仍存在；未做生产安装或激活。
- Channel/Loop shared lifetime、Slot connection/reconnect/FdLease、Host
  receipt/observation orchestration 仍有后续工作；Phase 6 的单一 Native
  File authority 也未完成。本批只收口实际 client waiter ownership。

### Native Slot connection generations, call scopes and close authority

- 实际 RemoteSlot 的 Python FdLease 被 native/service/SlotTransport 替换。
  native 独占 owning Connection/actor Task 引用、单调 connection generation、
  capability ID、32项调用预算、调用中状态、撤销通知与物理关闭权威。
  Python _Capability 仅传递同一 owner 的 opaque identity；foreign scope、
  old generation、重复 cleanup/close receipt 不能退役新连接。
- Jacquard SlotTransport 区分 Closed/Open/Retiring/Closing/Revoking/
  Joining/Quarantined；TransportCapability 区分 Live/Calling、取消与
  tombstone 的 idle/calling、Released。退出调用不等于归还 capability；
  force 先 tombstone/interrupt，必须 inflight=0 才能一次性进入 Joining。
  只有实际 Connection.close 完成后的 exact-generation receipt 才清空
  owning resource 并允许下一代；drain timeout/close failure 进入不可重连
  的 quarantine，不再尝试物理关闭。迟到调用退出仍可退还旧 capability。
- SlotAttachment 的 native detach fence 拒绝新 admission/publication。
  已完成认证但尚未 publish 的连接遇 detach 时显式 close，不提交业务
  RPC。Target detach 不等于先前已接纳请求的结果失效，ready confirmation
  可按原顺序完成；existing session/Worker 不随 Hub detach 终止。
- Slot connect/disconnect/start 的 Python asyncio.Lock 移除，复用 native
  SlotRequests 单容量 FIFO scope，保留无 timeout、取消已授 grant 时
  归还 scope 的语义。普通并发 RPC 在借用后退出串行 scope，仍可32项
  独立执行。connection/closed 只提供 native 只读视图，epoch/probe/cache
  和 SSH process/diagnostics orchestration 尚在 Python。
- GC-aware _pal_shell_host.SlotTransport 访问 resource/actor/type/registry；
  open/quarantined graph 另有真实 native intrusive lifetime root 与 owning
  Python ref，单靠 module-generation GC 不会隐式关闭它。只有已确认
  Closed 才移除 root；quarantine 的保留是 ownership，不是故障清理泄漏
  的假成功。ABI thread-state ID 校验限制可变操作到原 owner lane；GIL
  仅保护 Python ref 访问。该 pin 不授予调用权限，generation/capability
  clock 继续决定 access。共同 PyObject ref RAII 与 ClientRequests 复用。
- Python adapter 只执行 Connection.request/close、等待 quiescence、通知
  interrupt 和 shielded close Task。Slot close caller 取消不取消真实 drain，
  多个 caller 等同一个结果。中断保留旧 call_soon_threadsafe 排队顺序，
  避免将已 ready 的确认改成取消；native actor refs/notification identities
  仍控制通知归属。旧 FdLease recursive detached-value 检查在这条实际
  Connection 路径由既有 MessagePack decode 边界保证，不复制通用 Pal
  FdLease，也不改变其他 Pal resource owner。
- SLOT_TRANSPORT_VERSION=1 加入 hooks、Hub startup 和 adapter 检查。
  native -fno-exceptions fixture 验证 quiescence/unique physical start、
  stale cleanup/receipt、旧 tombstone 跨 generation、graceful retire、
  quarantine、detach、32项容量与 uint64 末值；ABI 仍显式翻译 C++
  allocation exceptions，不据此宣称整个 Hub 是 exception-disabled。
- Python 专项覆盖 native pin、closed actor/Future cycle GC、跨线程拒绝、
  module-generation GC 下 quarantine 保留、真实 adapter drain timeout /
  close failure 不重试、foreign/stale scope、cancelled grant、shared drain、
  ready reply、认证期间 detach 和 Slot close caller cancel。隔离失败
  fixture 使用 subprocess，不在主测试进程撤销真实 quarantine pin。
  Host 对当时实际使用的 Pal FdLease adapter 做 normal/ready/cancel-one/
  retire/quiesce/force/capacity 七类对拍：结果、error/effect、close 次数
  与执行时机一致，物理 close 前 resource 自证 active calls 已清空。
- 三个模型均检查实际 .inc emitter relation drift、TypeOK/NoStuck；
  guarded TLC 验证 quiescent/once-only close、current generation 与 attached
  admission，去掉相应 guard 的 mutant 均给出预期 counterexample。
  这些有限模型不扩展成整个 Hub/SSH/跨进程交付的形式化证明。
- modern/legacy Release 构建、纯 native fixture 通过；modern CTest85/85，
  Worker 全集217 passed / 2 skipped，最终 Host 全集275 passed / 1 skipped
  （158.08s）。工作区 prefix 安装后专项31 passed；Valgrind native fixture
  0 errors，85 allocations 全释放、退出0 bytes。quarantine subprocess
  的有意保留 graph 不计作“整个解释器退出0 bytes”的证据。
- wheel 只安装 Worker/native modules，owner facade 来自单独 plugin。
  修正 cibuildwheel owner tests 的入口：专用 runner 仅显式添加
  pal_plugin 源路径，未添加源 Worker 或 build 路径来冒充 wheel。
  本地用安装到工作区 prefix 的 native artifacts，在无原 pal_plugin /
  Pal 源路径的环境运行该入口，19项 owner/facade测试通过；此证据不
  冒充已运行跨平台 cibuildwheel。原 Portal __module__ warnings 仍存在。
- 此增量没有把 Hub sidecar、SSH 建立、epoch/reconcile/poll 或 Host
  receipt/observation 全部迁为 C++ 服务；Channel/Loop shared lifetime 和
  Phase 6 单一 Native File authority 也仍在清单中。Phase 4/5/6 未完成。

### FF owner-lane local input and transferred Lease authority

- 现代 profile 的实际 local worker 移除同步 transfer/recv 与 EAGAIN 后
  blocking poll。新增 native/io/local_frame_reader，在服务 main thread 的
  libuv/FF owner lane 接纳输入；私有 fd 复制并 CLOEXEC，caller 原 fd
  仍由其原 owner 持有。读、回包 writer、Engine 分别拥有自己的可变状态，
  跨 lane 传 owning bytes/typed request，不共享 decoder 可变引用。
- 一个 move-only Lease exclusive_access 随 FF job 经 via 交给真正等待
  socket 的 ReadAwaitable，再随完成值交回 receiver；不另留可写 alias。
  非阻塞 recv 在 awaitable 中处理半 header/body、EINTR、EAGAIN/EOF，
  完整帧交给原 Portal typed router，普通进程/权限/事件的业务分发未复制。
  OS/FF callback 的 route pointer 只定位稳定 root，不授予 decoder 访问权；
  root 在 pending backend、FF flows、UV handles 全 drain 后才销毁。
- 每个新 frame 通过 FF batch queue 排队，避免 uv_executor 的 owner-inline
  fast path 对流水输入递归启动无限 reads。没有自建 mutex/CV/Future，
  也没有新增 reader thread、busy loop 或等待数据的业务阻塞调用。
  主线程只在服务的 uv_run 等外部工作；setup/join 与业务 await 分开。
- LocalFrame 使用实际 Jacquard .inc，保持 outer length 8..1MiB 和严格
  单调、非零 request ID。Portal 继续校验具体 typed method/schema。
  重复/旧 ID、非法长度、半帧 EOF 均终结本连接；不重发请求。allocation /
  handler / FF 内部失败保留 fatal exit，普通断开/非法 peer frame 保留
  原退出规则。Native typed error 经过 OS/allocator/codec 边界翻译。
- 当前 FF pin 对 support_cancel=false 的 awaitable 仍要求 cancel 方法
  形状；此私有流没有外部 controller，后端断开提供完成，保留不可调用
  的契约断言方法满足该形状，没有绕回 Future 或额外取消状态表。
- Native passive socketpair fixture 不装 Engine/不分发命令，覆盖逐字节
  碎片、header/body EOF、空 payload、长度边界、重复/回退 ID、最大 body，
  及12,000帧流水，验证 owning bytes 与原 fd ownership。domain/caller
  fixture 编译 -fno-exceptions，FF/allocator seam 显式隔离在启用异常 TU。
  Linux linker fault fixture 覆盖 loop、executor、poll init、executor allocation、
  poll arm、body allocation 六类故障和 handler exception，loops=closes，
  拒绝/失败帧没有再次调用 handler，未使用 suppression。
  另在 owner 创建前注入首个 allocation 失败，覆盖 checked Lease root
  preparation；确认没有 dispatch、清理完毕后，测试新 owner 可读取
  尚未消费的同一 bytes。生产初始化失败仍直接退出，不自动重试业务。
- 实际 worker 私有 socket trace 比较现代/legacy binary：碎片与流水
  Hello、typed Submit 拒绝、旧 request ID、非法长度与半帧 EOF 一致；
  只规范化非因果 PID，真实 epoch/version、错误 bytes 和退出均保留。
  generated relation drift、TypeOK/NoStuck、长度/identity guard 正例及
  去掉 guard 的 mutant counterexample 通过；不把有限 framing 模型
  说成整个进程业务或 FF runtime 的形式化证明。
- modern/legacy Release 构建通过，modern CTest90/90；Worker 全集217
  passed / 2 skipped，最终 Host 全集275 passed / 1 skipped（156.03s）。
  安装到工作区独立 prefix 的现代 worker 再与 legacy wire trace 对拍
  通过。额外 Debug ASan/UBSan profile 的 domain/read/fault 三项全部
  通过；未将这些 Linux 执行结果当成 macOS/ARM/Windows 已跑验收。
- Valgrind passive read 与最终 fault fixture 均0 errors，definite /
  indirect / possible lost 均0；200 bytes / 2 blocks 仍 reachable。
  完整 loss trace 对应 Lease checked root_registry 的96-byte进程对象和
  104-byte空 hash buckets（默认 process-lifetime registry），没有保留
  live frame/FF node 的 loss。未使用 suppression，也未换 profile 去
  隐藏这条结果；不能报告整个 native fixture 退出0 bytes。该检查
  registry 内部仍有 mutex，属于基础库 metadata，实现范围已明确记录。
- 此增量仅替换现代 profile 的 local input。显式 legacy profile 的
  blocking/mutex oracle 仍保留；默认 profile/Windows 残余锁、Python
  协调与手写 FFI、Host receipt、共用 Native File authority 均未清账。
  用户要求的完整 FF/Portal/Lease 终态以及 Phase 4/5/6 仍未完成。

### 默认 native Engine 构建与可验证 artifact

- fresh CMake / wheel 构建默认启用 native domain 和 generated Engine
  owner/clock，因此实际私有 local input/output 走 FF 路径。旧 Engine
  必须显式 `PAL_SHELL_LEGACY_ORACLE=ON`；缓存的 OFF flags 未选 oracle
  会报错，native 启动失败也没有运行时 fallback。独立 oracle 新目录
  默认不启用 domain，也不下载 Lease。
- Lease `f99738a7` 现在与其他依赖一样用 revision + 归档 SHA256 固定，
  无需开发者的 sibling checkout；下载归档的27个普通文件与现有 pinned
  源码逐字节一致。Worker 和 Engine 解析同一 Jacquard source root。
  原 PAL_*_ROOT alias 通过 FetchContent 的 non-populating source override
  适配，避免把下载/extraction 指向调用者源码。冲突或缺失 header 直接
  报错；带空格路径和本地 README 修改的源码树配置前后 hash 不变。
- domain codec fixture 缺少系统 nlohmann/json 3.11.3 时获取 checksum
  pinned 归档，仅用于测试。强制禁用系统包的独立配置/build/实际 codec
  CTest 通过；该库没有进入生产 native image。
- `Engine::owner_version()` 在实际 Engine translation unit 中报告1/0，
  通过现有 Portal .def 导出；CTest 和 wheel test-command 查询 actual
  Runtime，不拿 Python 模块自己的编译宏代替被链接 Engine。新增离线
  构建配置检查通过 CMake File API 检查实际 Engine/worker definitions
  与 Lease include root，覆盖默认/显式 oracle/隐式旧 flags 拒绝和
  caller-owned source override。fresh native 与显式 legacy Runtime
  查询分别返回1/0，checked profile 的同组检查也通过。
- 无 profile flags、无 local dependency overrides 的全新 Release 配置
  下载验证依赖并构建通过。完整 CTest92/92（含 TLC），Worker 全集217
  passed / 2 skipped，Host 全集275 passed / 1 skipped（155.39s）。
  现有 Portal 类型的 __module__ warnings 仍在，未隐藏。工作区独立
  prefix 的 native component 包含 Lease
  LICENSE；从该 prefix 导入 Runtime 检查、4组 host facade 脚本19项与
  安装后 worker 对 legacy 私有 wire trace 对拍全部通过。这里是本机
  install/component 验证，没有冒充跨平台 cibuildwheel 发布。
- Release Engine object 的 undefined symbols 检查未发现 mutex/CV/Future
  symbol；范围仅为该 Engine object，不推断 libuv、检查 registry 或
  Windows 整个进程无内部锁。Windows process registry、Python Future/
  asyncio 协调、手写 FFI、Host receipts 与单一 Native File authority
  仍有工作；默认构建切换不意味着 Phase 4/5/6 完成，未生产激活。

### Worker retained-output chunks 进入真实 FF / Lease I/O

- remote v3 `output` 仍校验原 HMAC snapshot、Worker epoch、token、stream、
  offset/length，保持256KiB chunk 上限、EOF 空尾及原错误/effect。删除
  Python 的 `asyncio.to_thread(load)` 与文件 open/pread/close 实现，改调
  Portal `.def` 导出的 `Runtime.read_output_chunk`。`OUTPUT_CHUNK_VERSION=1`
  阻止新版 Worker 配旧模块。没有增加工具面、文件编辑授权或新 wire
  方法，Python `_native` 的既有 Future/pending ABI 仍未清账。
- Engine 根据自己的 output ID 选择保留文件路径，调用方不能传 path。
  实际现代 reader 在 Engine 的 FF owner lane 上经 `via + awaitable`
  运行 libuv open/fstat/read/close，reader state/字节 buffer 的独占 Lease
  随拥有 job 移入 awaitable，再随 completion 移出。UV 只在提交到物理
  callback 的 scope 内借 buffer；callback route 不授予另一份写权限。
  不新建应用层线程、mutex/CV/Future；libuv 的后端执行机制仍属于
  基础设施，不宣称整个依赖进程无内部锁。
- 每个 read 拥有独立描述符，不借 Session/OutputFiles 的 fd。regular
  file 检查、no-follow、positioned read、部分读取续读及短读失败均在
  native；使用 nonblocking open 避免被替换成 FIFO 时卡住 owner。
  失败不公布部分 bytes、不重写真实 returncode/error、不释放原 operation
  或 output receipt。只有异步 close 无法提交时使用同步 disposal form
  消费一次 close ownership；失败的数字 fd 不重试，不把此清理当通用
  同步 read fallback。legacy oracle 仅在显式 profile 使用独立同步比较实现。
- 最多32个在途 reads、8MiB byte buffers；容量失败仍为可重试的被动
  output_unavailable。Engine shutdown 等待所有 read 物理 callback、FF
  receiver 和独立 descriptor close，不能先关闭 executor。原 Session
  可先逻辑退役，已经打开的 read 不引用被删除的 Session。
- reader 开关/检查/读取/关闭/ready/join topology 由 Jacquard 生成。
  checked-in TLA relation 与 emitter 一致，guard model 验证物理 close
  callback 到达前不得发布 ready/join receipt；去掉 guard 的 mutant
  必须出现 counterexample。有限模型不宣称整个 FF 或文件系统正确。
- passive native fixture 实际读 binary range、最大 chunk、空尾、短读、
  missing/symlink/directory/FIFO，注入 open/fstat/read/partial-read/close
  submission/close receipt 错误。额外耗尽实际 FF static pool 并拒绝其
  backing allocation，验证 awaitable 创建失败的 owning cleanup；没有
  以拦截普通 operator new 冒充 FF pooled allocation 故障。fixture
  在 exception-disabled build 中运行。
- 实际 Engine fixture 保留32个已完成 backend read、尚未交还 FF 的
  callbacks，验证额外8个请求有界拒绝、owner 仍处理控制命令；先释放
  output 再恢复 callbacks，并在 main 请求 close 后验证32个 reads 均
  完成且 join。authenticated RPC 增加 binary/stdout/stderr/EOF/truncate/
  release 验证，真实 exit 7 和原 operation receipt 不因短读变化。
- 默认 Release 完整 CTest95/95（含 TLC），Worker218 passed / 2 skipped，
  Host275 passed / 1 skipped（161.43s）。显式 legacy 与默认 native 的
  remote suite 均29 passed；工作区独立 component install 后同组29项
  通过。checked Release 两项 native read fixtures 和 Debug ASan/UBSan
  对应两项全部通过。现有 Portal __module__ warnings 保留，未生产激活，
  未把 Linux 执行结果当作 Windows/macOS/ARM 已验收。
- Valgrind passive/read-fault 与实际 Engine fixture 均0 errors，definite /
  indirect / possible lost 均0。仍 reachable 分别为200 bytes / 2 blocks
  与568 bytes / 2 blocks：Lease process-lifetime root registry 的96-byte
  对象及104/472-byte空 hash buckets（后者保留并发峰值后的容量）。
  未使用 suppression，不报告整个进程退出0 bytes。
- 这批只迁移 Worker 的 retained-output chunk I/O；Engine snapshot 的
  inline read、capture append/size observation、Host materialization，
  Python 协调/手写 FFI 与共用 Native File authority 仍有工作。
  Phase 4/5/6 仍未完成。

### Engine snapshot inline read 与有界通知排空

- 默认 generated Engine 的 `snapshot` 只冻结原有 process/clock/status、
  measured totals、paths 和 returncode；inline prefix 改为 FF `via +
  awaitable` 的 libuv read/close。stdout/stderr 逐段读取，每次提交最多
  256KiB，保持旧 inline_limit（含 -1）、精确 prefix 与空 stream fast
  path。显式 legacy oracle 仍运行原同步 read 实现。
- 非空 stream 在冻结时取得独立、不可继承的 read descriptor，之后可
  与原 Session/OutputFiles 独立退役。POSIX 使用 positioned read，不
  改写 capture/writer offset；Windows duplicate 源为原独立 read handle，
  同一通知 pump 串行读取，仍未做 Windows 构建/运行验收。跨 callback
  的可变 I/O state/buffer 权限只通过随拥有 job 移动的独占 Lease；UV
  路由指针仅在 backend physical completion scope 内有效。
- 新通知 pump 保持所有原快照/请求回执/控制回执/背景通知的 FIFO。
  读取等待期间 owner 继续处理进程、deadline、其他请求和资源退役；
  旧 running snapshot 不会在新 terminal 之后才通知。Submitting 的
  inline completion 继续当前 pump frame，异步 completion 才重新
  进入 drain，避免连续 immediate failure 形成递归栈。
- 发布 queue 保持256项，另有257个 outstanding response credits，保留
  至实际 native notifier 返回；它们覆盖在途 wait/timer 与尚未交付
  的响应。无 credit 时返回原 typed capacity admission，不等待 owner。
  native owner 用固定槽记录已接纳 response（包括 request 0 的显式
  请求），unsolicited terminal/wait_expired 不消费请求 credit。固定
  1024项 notice ring 覆盖这些响应、每个已接纳 watch/launch 的额外
  背景通知与32个已有 session/shutdown 通知，没有无界 deque 或新
  应用层 mutex/CV/Future。既有 Python Future/pending ABI 仍是后续债务。
- read/short-read/close/FF awaitable acquisition 失败只写 observation
  error，保留真实 process error、returncode、totals 与路径，不发布
  部分 stdout/stderr。描述符关闭失败消费一次 ownership，不重试数字
  fd；只有异步 close 未提交才用同步 disposal form。shutdown 等待
  notice/response 与 read scope 排空后才关闭 executor。
- inline read 和 notice pump topology 都由 Jacquard 生成，checked-in
  TLA relation 与 emitter 对拍；guard model 分别验证 backend 仍持有
  request 时不可释放 descriptor/发布 receipt，以及 inline completion
  不递归进入新 drain。去掉对应约束的 mutant 均必须出现 counterexample；
  未将这些有限模型当成整个 FF/runtime/file system 的形式化证明。
- passive exception-disabled fixture 实际读取跨256KiB的 binary stdout/
  stderr、空 stream 与短读；验证 duplicate CLOEXEC、原 writer offset
  不变、最终 fd 已关闭；注入 stdout/stderr/partial read、close submission/
  receipt 故障，耗尽真实 FF pool 并拒绝 backing allocation 验证创建
  失败的 owning cleanup。原 runtime read fault fixture 改为实际
  `uv_fs_read` partial + EIO，继续验证 stdout/stderr 故障不改 exit 7。
- 实际 Engine fixture 用私有 FIFO 放行子进程，暂停一个已经完成
  backend 的 inline read callback。期间 owner 仍终止该进程、启动
  独立 exit 9 进程并释放原文件；另253项响应获接纳、147项有界拒绝
  （已有4个 response credits），在 close 进入 physical join 后才
  恢复读取。随后旧 running、terminal、release 回执按原顺序恰好通知
  一次，所有先前复制的 descriptor 即使原文件删除仍可完成读取。
- 默认 Release 完整 CTest99/99（含新增 guarded TLC），Worker218 passed /
  2 skipped、Host275 passed / 1 skipped（154.54s）。checked Release 与
  Debug ASan/UBSan 的 passive/read-fault/Engine 三项均通过；显式 oracle
  backend/lifecycle24项通过，工作区 component install 的 backend20项
  通过。compact clang-format 与 diff 检查通过；现有 Portal __module__
  warnings 保留。未做生产激活或跨平台发布。
- checked Valgrind passive 与实际 Engine fixture 均0 errors，definite /
  indirect / possible lost 均0；各200 bytes / 2 blocks still reachable，
  对应 Lease process-lifetime root registry 与空 hash buckets，未使用
  suppression，不宣称整个进程退出0 bytes。
- capture append、size observation、部分平台 OS 边界仍同步，Host
  materialization、Python 协调/手写 FFI 及共用 Native File authority
  尚未清账；本批没有完成 Phase 4/5/6。

### Pal 与 standalone Worker 共用原生 file grant authority

- Pal development commit `c0a3e79500869d160b27167bf3ca19eb6d0b7b1f`
  将现有 logical/file grant reducer、Lease OwnerCell、Portal `.def`、
  converter、方法体及 lifetime/restore Jacquard 模型加入同一 exporter。
  Shell 编译导出的原文，以 SOURCE.json 的逐文件 SHA256 对拍；只重写
  Python adapter 的 import，不在 Shell 派生第二份文件授权策略。
- 默认 Worker 的 FileRegistry 为每个 scope/candidate 显式创建共享
  NativeLogicalState，真实 grant、snapshot、result retention、可见性、
  retired lifetime 与一用 restore 均由独立 FF lane 上的 Lease cells
  管理。Portal 在进入 lane 前将 Python 参数转换成 owning typed values，
  GIL 在同步 ABI 等待期间释放；owner 不调用 Python、不等待调用线程。
  `FILE_LOGICAL_VERSION=1` 是实际模块能力，默认 build/wheel gate 必须
  创建并关闭真实 owner。只有显式 legacy oracle 使用 Python grant。
- ABI 最多32项 stamped receipts，FF owner 移交结果后由原调用方消费。
  close 先关闭 admission，待所有已接纳调用消费收据后才发布唯一的
  final task，清退 StorePool、关闭 executor 并 physical join。同步
  ABI caller 的 bounded semaphore 与冷 startup/join latch 是明确
  边界；没有增加 application mutex/CV/Future 或 owner polling。
- 启动容量、reply allocation、thread、loop、executor 失败返回 typed
  状态并清理已建立资源。共享旧 STL core 若在已接纳命令中异常，lane
  进入 generated Quarantined，返回 indeterminate，拒绝后续授权，
  不将其当成功空 grant、可重试写或 Python fallback。原数字状态0–7
  保持不变，8/9/10 为 allocation/indeterminate/unavailable。真实共享
  core fixture 用 `-fno-exceptions` 编译运行；整个 linked service 尚非
  exception-disabled，旧 STL allocation fault 合同仍有工作。
- FileRegistry 显式清退被替换/验证失败的候选 store；close 拒绝新工作，
  等真实 Python file handler 退出，再清退 store 和原生 lane。Task
  cancellation 不冒充线程已返回；清理失败保留 backend 供明确重试。
  Worker 初始化失败回收已建立 Runtime，file close 错误也执行 RPC
  cleanup。registry 的 Python revision/staged-proof maps、RLock、
  文件 CAS stripes、read/edit/write 与线程池仍是未迁移责任。
- 真实默认构建完整 CTest104/104，Worker224 passed / 2 skipped，
  Host275 passed / 1 skipped（159.87s）。另有2项 Pal/Shell 双 DSO
  导入顺序测试通过，验证 resident checked 与 standalone 模块的原生
  authority 独立存活。Worker 新测覆盖450步 reference parity、严格
  Portal 参数、8线程 owning receipts、候选失败/退役、真实授权 edit、
  late file work 拒绝及关闭与实际 handler join。
- Pal 实际 checked resident 重建成功，logical/file suites198项、
  增补后的 registry18项、architecture/typing ownership129项通过。
  checked lane/core/Portal3项、Debug ASan/UBSan lane/core2项通过。
  共享 lifetime/restore 4个 TLC models 与 emitted relation 对拍通过；
  新 lane 的 guarded model 通过，移除 caller-drain guard 的 mutant
  必须违反 JoinedQuiescent，不把有限模型当完整系统证明。
- checked Valgrind lane 与共享 core 均0 errors，definite/indirect/
  possible lost 均0；各200 bytes / 2 blocks still reachable，来自
  Lease process-lifetime root registry 与空 hash buckets，无 suppression。
  现有 Portal __module__ warnings 保留，未生产激活或跨平台发布。
- Pal/Shell 已建立可复核的本地配套源，CI/release 的 Pal ref 仍待对应
  commit 发布后按原 release 合同更新。本批没有完成 Phase 4/5/6，
  后续继续清理 Python 协调/手写 FFI 与剩余 file registry/I/O ownership。
- 工作区独立 native component install 后，真实 owner profile 检查与
  file Worker/authority11项通过；显式 oracle 重建后 owner=0 与原 file
  Worker5项通过。这里只验收本机 component，尚未执行跨平台 wheel 发布。

### File registry 状态与授权冻结进入共享 FF owner

- 配套 Pal development `e8c1f556` 进一步导出同一 `file_registry.hpp`、
  Portal member list/方法体/converter、typed Python codec 和 Jacquard
  phase/model。默认 Worker 必须匹配 `FILE_REGISTRY_VERSION=1`；
  scope revision、staged proof、immutable result identities、live 与
  retired sets、visibility 和 execution tickets 均由该 FF lane 的
  Lease cells 管。原 Python scopes map 在此路径为空，不是第二份权威。
- sync 在独立 logical Store 上验证整个候选；proof 只能缩小、不能
  增加文本/完整文件/继承权限。失败清退候选，不改变当前 revision；
  成功一次替换所有状态并退役旧 Store。结果和 operation 的退役不可
  复活。codec 只解析既有 envelope、保留原 fingerprint/identity
  比较语义，FF owner 不接触 Python 对象。
- 每次执行取得一用 ticket，冻结该 scope 的 revision、grant Store
  与 visibility，真实 handler 返回后才以原 ticket stage proof。
  Running 期间 sync/close 明确拒绝，重复/错误 ticket 不消费当前
  execution。Python compatibility view 不拥有 Store retirement，
  文件算法仍复用原 Pal 实现；未派生另一套 remote edit 授权。
- 原 registry waiting RLock、Python file handler/CAS/OS stripes 与
  `to_thread` 仍有待迁移。关闭取消不能提前退役 FF owner：取消兼容
  等待后以冷 ABI join 等实际 handler 退出，再关闭 lane；不把这个
  冷清理边界当作非阻塞 hot path。重复清理已 joined owner 保持幂等。
- native pure fixture 验证 revision/候选清理、proof 扩大拒绝、授权
  读取、immutable identity、scope/ticket/retirement 与 capacity，
  实际 `-fno-exceptions` 编译运行。shared generated relation 与 guarded
  TLC 对拍通过，冻结 revision/store 与 no-resurrection/closed
  authority invariants 均通过；去掉 Running freeze 的 mutant 必须
  出现 counterexample。既有 lane quarantine 另覆盖部分 registry
  mutation 后抛出的 allocation/library fault。
- 默认完整 CTest106/106，Worker226 passed / 2 skipped，Host277
  passed / 1 skipped（159.81s）。Host file tests14项改为实际向 Worker
  请求未 ACK edit、退休 proof 恢复和退休 operation restaging，验证
  拒绝及文件未改变，不再读取已删除的 Python owner map。新增真实
  close-cancel fixture 由外部受控线程释放 handler，验证取消到达后
  owner 仍 live，实际 handler 完成后才退役。
- Pal 实际 checked resident 重建和 file/logic suites207项、strict
  mypy103文件、architecture/typing ownership129项通过；Pal 自己的
  exception-disabled driver 也构建运行通过。checked core/lane/Portal
  3项、ASan/UBSan core/lane2项通过；Valgrind 两个 standalone 均
  0 errors / 0 lost，各200 bytes / 2 blocks Lease registry reachable，
  无 suppression。整个 linked service 的旧 STL exception 边界仍未清账。
- 工作区独立 native component 的实际 capability 检查与 file
  Worker/authority13项通过；显式 oracle 原 file suite6项通过。
  compact format、diff 与 file-core source hashes 检查通过。没有
  生产激活、remote push 或跨平台发布，CI Pal pin 仍待配套 commit
  发布后更新。Phase 4/5/6 仍未完成，下一步收掉 registry 等待层。

### File registry 等待层改为共享 FF / Portal callback scope

- 配套 Pal `707817c4` 复用现有 FF lifecycle gate、generated ticket
  relation 与 Lease owner cell，导出同一 `file_registry_scope.hpp` 和
  Portal callback `.def` / binding。默认 Worker 要求
  `FILE_REGISTRY_VERSION=2`；现代 FileRegistry 的 `lock` 为 None，
  不创建或获取 Python RLock，原锁只留给显式 reference/oracle 路径。
- grant 在真实 owner FF task 上启动 `via + awaitable`。等待期间
  owner 继续处理命令；只有同步 ABI caller 等待其 bounded stamped
  receipt。获准后临时恢复该调用线程的 GIL，运行原 synchronous
  handler，返回/异常后再释放 exact scope。FF owner 从不调用 Python。
  Python codec 的临时返回值只服务同步调用，不保存 waiter 或权限状态。
- C++ caller pin 跨完整 callback 及 release 保留。release 使用独立
  预留收据槽和提前构造的 FF task，不与等待 admission/普通 queries
  竞争进展 credit。close 先用额外 publication pin 提交 owner stop，
  拒绝仍排队的 scopes；已获准 caller 可继续完成 native 操作，直到
  真实 callback 退出后才 physical join。递归 scope 和 scope 内
  self-close 明确拒绝；Python 原异常类型/内容经 GIL handoff 保留。
- checked profile 实际抓到 State 与内嵌首成员同址造成的双 lineage；
  已把 child registry 放入独立稳定存储。真实 allocation injection
  还抓到失败 notice 先唤醒 caller、后隔离 owner 的顺序问题；现在
  poison 先于失败 receipt 发布，待原 actor loan 归还后才排空余下
  waiters。permit/notice allocation 在接纳前失败不执行 callback；
  部分 node 接纳不确定则隔离，不冒充成功 grant 或 Python fallback。
- 同源 emitter 对拍 gate/ticket/mount 的3份 generated relations；
  6个 safe TLC cases 覆盖原 gate/ticket safety 与新 caller pin、独立
  release credit、physical join、error-after-poison。移除 full-call
  pin 或 poison-before-receipt 各有独立 mutant counterexample。
  有限模型不证明任意 Python callback 或底层文件系统正确。
- 真实 standalone fixture 覆盖 capacity-one 内继续 native query、
  caller thread identity、callback 异常、递归/self-close、一个 active
  加一个确定排队的 scope 与 close 竞态，并注入 permit/notice/node
  allocation 故障。默认完整 CTest107/107，Worker227 passed / 2
  skipped，Host277 passed / 1 skipped（161.55s，包括双 DSO import
  order 与实际 packaged native host round）。Pal checked 实际模块
  和 file/logical207项、exception-disabled gate driver、strict
  mypy103文件、architecture/typing ownership129项通过。
- checked scoped-call/Portal2项与 ASan/UBSan fixture 通过；最终
  checked Valgrind0 errors，definite/indirect/possible lost 均0，
  200 bytes / 2 blocks Lease process registry reachable，无 suppression。
  工作区独立 component 的 actual version/profile 与 file suites14项
  通过，显式 oracle file suite6项通过。Source hashes、compact format
  和 diff 检查通过；Pal 同期无关 history/model 工作未纳入本批提交。
- 仍保留原文件算法、线程池兼容适配与 file CAS/OS stripes；应用层
  其他 Python Future/手写 FFI、Host file boundary 等仍需清理，整个
  linked service 也尚非 exception-disabled。未生产激活、remote push
  或跨平台发布，CI Pal ref 等配套 commit 发布后更新。Phase 4/5/6
  仍未完成；下一步继续收 File I/O 和其余 Worker/Host ownership。

### File CAS 提交改为共享 FF / libuv awaitable

- 配套 Pal `56fefc29` 为唯一源码，导出原生 byte CAS、Portal codecs、
  FF via/awaitable、Jacquard DSL、模型和纯 backend driver。默认 Worker
  要求 `FILE_COMMIT_VERSION=1`，实际安装 profile 运行原生 CAS 并验证
  BOM/CRLF；能力缺失明确拒绝，不回退到 Python 文件实现。
- 现有同步文件 handler 在 native scope 内选择 ContextVar commit port；
  受保护 host helper port 始终优先。原生请求拥有路径/内容 bytes，
  job 持有稳定 State 及其唯一 Lease writer。libuv backend 执行阻塞
  OS lock 和文件 I/O，FF owner 可继续处理其他命令；真实 after-work
  callback 才归还 job、发布 receipt，scope full-call pin 保留到消费
  完毕。没有加入应用层 mutex/CV/Future，libuv 内部机制单独计入依赖。
- 原生提交保留 exact UTF-8/BOM/CRLF、旧内容比较、已有 mode、临时文件
  fsync、rename 和 POSIX directory fsync。成功 rename 后立即保存
  applied，目录 fsync 后立即保存 directory_synced；后续关闭或清理
  失败不会丢掉这些事实。目录故障维持原 APPLIED / DO_NOT_RETRY，
  其他已生效清理错误使用 `FILE_COMMIT_CLEANUP_FAILED`。Python 的
  256 RLock stripes 延迟到显式 reference 路径才创建；现代路径不导入它。
- 纯 backend 以真实 `-fno-exceptions` 构建，覆盖 UTF-8 跨块校验、非法
  UTF-8、BOM/newline、mode、缺失父目录、EEXIST/ENOTDIR、临时清理、
  POSIX 非 UTF-8 文件名，以及两个进程同 preimage 仅一个提交成功。
  这依赖协作进程使用同一 advisory lock，不保证任意非协作写入。
- 实际 FF fixture 注入 job allocation、queue rejection、临时 write、
  directory fsync/close 故障，并扣住物理 after-work callback：文件
  已写入时 caller/close 仍等待，FF owner 仍回答查询。该分配测试
  针对 job State，不冒称覆盖 FF pooled allocation。生成关系对拍、
  guarded TLC 和去除 physical completion guard 的 mutant 均符合预期；
  有限模型不证明底层文件系统或任意 crash recovery。
- 默认 CTest110项、Worker227 passed / 2 skipped、Host277 passed /
  1 skipped（161.56s，含双 DSO import order 和实际 packaged host round）
  通过。新增 install profile 的 Python 搜索路径问题已修正并复验；
  最后父目录错误兼容修正后又运行 native/Worker/Host file 专项。
  Pal checked 模块 file/logical/新 codec175项、strict mypy104文件、
  architecture/typing ownership129项通过。checked fixture、ASan/UBSan
  两项通过；最终 Valgrind0 errors，definite/indirect/possible lost
  均0，200 bytes / 2 blocks Lease process registry reachable，无 suppression。
  独立 native component profile 和14项 file suites、显式 oracle6项通过。
- 剩余 read/edit/write 算法、Python thread-pool adapter、Host protected
  file 边界、其余 Future/手写 FFI ownership 仍需清理。STL 分配仍有
  局部 legacy exception 边界，纯 backend driver 的编译不能证明整个
  linked service exception-free；Windows locking/durability 未由这些
  POSIX 测试验收。未生产激活、remote push 或跨平台发布，CI Pal ref
  等配套 commit 发布后更新；Phase 4/5/6 仍未结束。

### File 观察与父目录创建迁入共享 FF backend

- 配套 Pal `8e446137` 导出同源 read/stat/mkdir backend、拥有式 byte
  buffer、Portal codecs、Jacquard relation 和 guarded TLC。CAS 与新 I/O
  共用一个 FF via/awaitable 适配层，任务保留稳定 State 和唯一 Lease
  writer，真实 after-work callback 后才发布结果。默认 Worker 新要求
  `FILE_IO_VERSION=1`；安装 profile 实际检查原生读取、元数据和 mkdir。
- 核对并接通了 Pal 本地入口：FileCapabilityMixin 在 NativeLogicalState
  下进入 NativeFileOperations；Worker registry 使用同一适配器。
  read/edit/write/state 的 observations 和 CAS 在实际调用 scope 内
  启用，返回/异常后恢复 ContextVars。Python 只存临时同步返回值，
  不缓存原生观察、不保存 waiter/grant；缺能力明确失败。原受保护
  host commit port 保持优先，既有路径解析和权限边界未扩大。
- 读取使用 checked nothrow buffer growth。read、扩容和 close 故障
  丢弃部分字节，不授予半份快照；UTF-8 失败只保留错误 chunk 来重建
  原 UnicodeDecodeError。metadata 来自打开的 descriptor；特殊文件
  在实际 read 前拒绝，POSIX 未配对 FIFO 不阻塞。父目录创建故障
  保留“尝试过创建”的 UNKNOWN effect，不将可能的父目录副作用归零。
- 纯 backend 以真实 `-fno-exceptions` 构建运行。实际 FF fixture 覆盖
  State/首个 buffer/growth allocation、queue refusal、metadata、读完
  一块后失败、close 失败、取消先于 work 的 libuv callback contract，
  以及扣住 physical completion 时 owner 可查询、caller/close 继续等。
  每次拒绝后再成功读取，验证 receipt credit 回收。safe generated/
  guarded TLC 通过，提前 join 和错误后发布部分数据各有 mutant；
  read 模型不证明任意 mkdir、文件系统或 crash recovery。
- 完整 CTest113/113、Worker227 passed / 2 skipped、Host277 passed /
  1 skipped（最终159.31s，含双 DSO import order 和 packaged native
  host round）通过。Pal checked 实际模块 file/logical/local-host/app
  专项183项、native snapshot integration20项、strict mypy106文件、
  architecture/typing129项通过。真实 local capability 和 registry
  rounds 在禁止 Python Path.open 后仍完成 read/edit/create。
  Native gate 与 I/O backend 的 exception-disabled drivers 均通过。
- checked native fixtures、ASan/UBSan I/O/backend/CAS3项通过；未加
  suppression 的 Valgrind 对 I/O 与重构后的 CAS 均0 errors，
  definite/indirect/possible lost 均0，各200 bytes / 2 blocks Lease
  process registry reachable。独立 native component 的真实 profile
  与14项 file suites通过，显式 oracle6项通过，source hashes/format/
  diff 检查通过。同期无关 Rust pilot 文件未纳入提交。
- 本地 hot-cache 全 registry 读取，10次 warmup 后100次采样，单行
  1 KiB/64 KiB/1 MiB 的 reference median 为96/191/1631 us，native
  为241/453/2928 us；当前多次同步 ABI/owner/backend 往返有明显成本，
  不声称提速。完整 Runtime DSO 的 ELF text 为1,242,564 bytes，含其余
  Runtime 组件，不能归为 file backend 的独立指令体积。
- 继续推进 read/edit/write 算法与查询聚合，收掉线程池和同步 ABI
  caller 等待、Host file boundary、其他 Future/手写 FFI ownership。
  当前非阻塞范围是 FF owner，Python 兼容 caller 仍会等待。整个
  linked service 尚未 exception-disabled，Windows 仍待实际验收。
  未激活、remote push 或发布，CI Pal ref 仍等配套 commit 发布后更新；
  Phase 4/5/6 尚未结束。


### 原生 read-view：摘要、范围、呈现与授权发布

- 配套 Pal `0701944a`，完整 revision 见导出的 SOURCE.json。compact 分支是唯一
  权威源码；同一 read-view 服务同时用于 resident local capability 与
  Worker registry。默认 Worker 要求 `FILE_READ_VERSION=1`，能力缺失
  明确拒绝。Python 只做输入校验、既有路径边界适配和结果 DTO 解码；
  hashlib、splitlines、范围合并、可见性判断及行号/交付 spans 均由原生
  实现承担。显式 reference backend 保留原实现，不作为运行失败 fallback。
- 一次 Portal 请求包含两段拥有式 FF via/awaitable backend 工作：读取、
  SHA-256 和 Unicode 行索引；真实 owner 按实际 digest 查询授权后再
  呈现。每段复用共享 libuv physical completion relation。稳定 State
  和 Lease writer 跨工作保留；Store loan 只在 owner 同步命令内存在，
  不跨 suspension 保存引用。完整调用沿用 scope caller pin。
- FileReadPhase.inc 是状态/转移的唯一来源，C++ relation 和基础 TLA+
  均由 Jacquard 生成。FileReadGuards 只 EXTENDS 生成的 Next，补运行时
  revision、physical join、失败发布和生命周期约束；没有第二套手写
  transition table。generated/safe 模型通过，去掉 revision、join、失败
  receipt 等待或 Store 存活条件的4个 mutant 各产生预期反例。失败可
  在 backend 工作中进入 Refused，但 receipt 仍等待真实物理回调。
- Store 新增不可回绕 revision，授权后并发变更或退役会拒绝发布，结果
  不带 delivery spans。完整读取快照先准备 map node 再提交，无分配
  地更新授权状态；deferred read 只失效真正过时的证据，不提前授予
  read grant。现有交付 ACK 仍是实际授予可见性的边界。
- 实际 FF fixture 注入 source/render/line-index allocation 与 GNU STL
  publication node allocation 故障，均不改变 Store revision；随后成功
  请求证明 bounded reply credit 回收。扣住第二个物理回调，分别检查
  revision 变化、Store 退役、close 等待；此时 owner 仍能处理查询。
  纯 backend 实际以 `-fno-exceptions` 构建；不由此声称整个 linked
  Runtime 已 exception-disabled。
- 39项原生读取测试含100组 seeded Unicode/范围对拍，覆盖 BOM、全部
  splitlines 边界、CRLF、astral Unicode、NUL、部分可见性、超大 offset、
  退役及错误；禁止 Python hash/coverage 算法后现代路径仍通过。
  双 DSO 的两种 import order 都实际执行 read-view，关掉 Pal owner 后
  Shell owner 继续读取。共享 SHA primitive 原 edge C++ 与19项 verifier
  回归通过。
- 最终默认 CTest116/116、Worker227 passed / 2 skipped、Host277 passed /
  1 skipped（162.06s，含 packaged native host round）通过。strict mypy
  107文件、architecture/typing129项通过。checked FF fixture、ASan/
  UBSan2项通过；未加 suppression 的 Valgrind 为0 errors，definite/
  indirect/possible lost 均0，200 bytes / 2 blocks Lease registry reachable。
  独立 native component 真实 profile、14项 file suites 和显式 oracle
  6项通过。Pal checked 实际模块专项242项通过，含真实 Runtime 启动、
  工具轮次和关闭；同期 history/model 声明变化已通过重建实际 artifact
  对齐并复验，保留原验收条件。
- 本地 hot-cache 单行全 registry read，10次 warmup 后100次采样，
  1 KiB/64 KiB/1 MiB 的 reference p50 为101/194/1635 us，native 为
  110/496/6400 us。小文件减少了往返，大文件仍慢，需要进一步 profile；
  不声称整体提速。完整 Runtime DSO ELF text 为1,313,524 bytes，含其余
  Runtime 组件。export 现在仅在内容变化时重写文件，避免无关 manifest
  更新触发整个原生模块重新编译。
- edit/write 算法、同步 ABI caller 等待及线程池适配、Host protected
  file 边界、其他 Python Future/手写 FFI ownership 仍需迁移。混合
  STL/Lease exception 边界、Windows 和完整发布验收仍在清单；Phase
  4/5/6 尚未完成。本批没有激活、remote push 或发布。


### 共享原生 mutation text plan：edit/write 算法迁移

- 配套 Pal `e4f1064e` 为唯一实现，导出 exact-match/overlap planner、
  Unicode 行映射、变更后继承范围、摘要及 unified diff。默认 Worker
  要求 `FILE_TEXT_VERSION=1`；Pal NativeFileOperations 同样要求该能力。
  现代路径不调用 Python 的匹配、冲突、range transform、diff/hash/count
  算法；显式 reference backend 保留原实现。输入校验和报告 DTO 格式化
  仍在 Python，预像校验的协调与哈希仍有下一批工作。
- 原生 planner 的工作内存和输出扩容都用显式 nothrow allocation；
  Request/State/Result 拥有跨边界数据，实际 Lease writer 只在共享 FF
  via/awaitable job 中访问 State。纯 CPU 任务复用已有 Jacquard
  FileIoPhase physical-job relation，没有另写状态转移。真实 after-work
  callback 后才能交付计划；错误清掉所有部分 content、patch、edit
  indices 与 proof ranges。计划本身不写文件、不授予 read authority。
- 计划在既有 exact-preimage CAS / protected host commit helper 之前完成，
  create 在父目录副作用之前准备计划。成功提交后使用已计算的 digest
  和 line count 更新快照；delivery ACK 仍决定授权。Python 保留原提交
  dispatch、错误/unknown 与 DTO 协调，尚未聚合成完整 native mutation
  transaction；本批不冒称已移除同步 caller 或线程池适配。
- 26项新增专项包含275组 seeded diff 和120组 seeded 编辑/授权对拍，
  覆盖 popular-line suppression、最长匹配平局、CRLF/Unicode、部分
  交付、重叠/自重叠、失败重试位置与部分批量成功。随机测试抓到全部
  冲突拒绝路径缺少索引排序，已修正。禁止 Python reference 算法后，
  真实 native edit/write 仍成功；计划拒绝时不会创建文件或父目录。
- 纯 backend 以真实 `-fno-exceptions` 构建通过。FF fixture 穷举24个
  array allocation refusal 点，另测 State allocation、queue refusal、
  cancel-before-work 及扣住物理回调时 owner 可查询、close 等待；每次
  拒绝后都可继续成功请求。checked fixture、ASan/UBSan2项通过；最终
  standalone Valgrind0 errors，definite/indirect/possible lost 均0，
  200 bytes / 2 blocks Lease registry reachable，没有 suppression。
  共用的 generated/TLC physical-job safe 与 mutant 检查也通过；该模型
  不证明任意 diff 或文件系统算法的正确性。
- 完整 CTest118/118、Worker227 passed / 2 skipped、Pal checked 实际
  模块专项268项通过。Host277 passed / 1 skipped（161.75s），两种
  DSO import order 都实际执行 native text plan，关闭 Pal owner 后
  Shell owner 仍可继续。strict mypy108文件、architecture/typing129项
  通过；独立安装 profile、9项 Worker file/transfer 和14项 Host file
  suites通过，显式 oracle6项通过。
- Pal 同时推进其他模型能力，早期 Host package case 遇到源码/扩展
  声明错位。为避免验收漂移，建立 detached `e4f1064e` 只读源码快照，
  独立构建 checked resident 及4个实际 model images，使用同一快照的
  Python 源码复验上述268/277项；保留原能力检查。业务源码仍只维护
  canonical compact 分支，验证快照不另行修改。导出也同步了此前已
  提交的 reference lock count 常量循环依赖修复。
- 真实私有 packaged resident 另以 `PYTHONMALLOC=malloc`、关闭 default
  suppressions 运行 Valgrind：完整 startup/tool/shutdown 返回完成标记，
  没有非法读写/未初始化访问；definite lost 4,281,435 bytes / 69,545
  blocks，possible lost 2,001,992 bytes / 16,164 blocks，indirect0，
  suppressed0。独立 import-only（不创建 runtime/FF owner，加载相同
  native images 与 Python imports/Jieba）也报告 definite2,836,910 /
  possible2,286,014 bytes；部分 Portal class registration 分配栈在纯
  导入时可复现。两次 workload 不同，不能直接相减或把全部残留归给
  第三方；其余归因仍是验收债务。日志位于 build/modern 下的
  file-text-private-valgrind-unsuppressed.log 与 file-text-import-valgrind.log。
  不把 standalone fixture 的零丢失扩大成整个宿主进程无泄漏。
- 本地 hot-cache 单行 whole-registry write，10次 warmup 后100次采样，
  每次成功后 ACK 再写，包含 fsync；1 KiB/64 KiB/1,000,000 bytes 的
  reference p50 为235/513/4505 us，native 为351/1287/15221 us，p95
  分别247/531/4916 与391/2316/17133 us。仍有往返和摘要扫描成本，
  不声称提速。完整 Runtime DSO ELF text 为1,377,623 bytes，含其他
  Runtime 组件，不能归为 planner 的独立指令体积。
- 继续聚合原生 mutation 的观察、授权与提交，清理 Python preimage
  算法/协调、线程池、Host protected file boundary 与其余 Future/FFI
  ownership；linked Runtime exception-disabled、Windows 和整个进程
  内存归因仍是门槛。Phase 4/5/6 尚未完成，没有激活、push 或发布。


### FF 取消与 uv executor 接入约束

- 用户再次明确：取消由 FF 处理，直接复用已有 uv_executor。当前
  FileLogicalLane/GateLane 已使用 FF uv_executor；该 executor 调度
  loop owner 任务，后台 uv_queue_work 仍是 I/O awaitable 的适配边界。
- 已核实当前 file_backend 的普通 runner 有 get_controller()，应用层
  尚未保留该取消入口；awaitable 标记 support_cancel=false，FlowFailure
  还没有区分取消与分配错误。这些是尚未完成的接入工作，不能声称
  文件请求已支持 FF 的端到端取消。
- 后续由原生 operation owner 持有 FF controller，统一传播和仲裁取消；
  适配器只处理 libuv 取消请求、真实完成与资源归还。不得在 Python
  或业务层另写一套取消协调，也不新增 executor。当前 pinned FF 的
  awaitable_base 取消会立即完成 continuation，因此不能只翻转
  support_cancel：必须保持 physical join 与 full-call pin，并保留
  已发生写入的 applied/durability 事实。FF 取消先到、物理完成晚到、
  写入已生效及 owner close 的组合需要实际故障验收。


### FF 取消接入：已接纳的文件 operation

- 配套 Pal `02adb8f0`，共同 read/I/O/text/CAS 适配器使用 scope 持有的
  FF flow_controller，Registry 将该句柄绑定到运行中的 operation ID。
  取消请求、soft/hard 标记和仲裁属于 FF；没有新建 executor 或业务
  取消状态表。现有 uv_executor 仍负责 owner lane；awaitable 的后端
  hook 调用 uv_cancel，FF retained lifetime / resume 机制保留。
- FF 默认 eager cancel 会先完成 continuation。此适配器采用延迟完成的
  delegate，真实 after-work 才发布结果；factory 的 access_delegate
  类型显式对应该 delegate，避免转换回 eager base。最后一步直接
  end 收取拥有式结果，防止后续 cancel-sensitive 节点丢掉已生效写入。
  取消观察/计划清掉内容与 proof；CAS 保留 applied、directory_synced、
  work_started、原 I/O stage/error 和 FF cancellation kind。已生效
  写入仍为 APPLIED / DO_NOT_RETRY，未开始和已接纳未知副作用分别返回。
- 用 FF 公布的 control-block size/alignment 先预留内存，再构造 FF
  handle，避免其通用 lite_ptr 在 exception-enabled image 中遇到分配
  拒绝时抛异常。拒绝发生在 callback 接纳前，随后 scope 仍可成功。
  Controller lookup 只读调用线程的 scope frame，不访问正在关闭的
  optional Boundary。跨回调只携带 FF handle、拥有式值与已有 Lease。
- Worker `file_cancel` 按原 scope/operation 定位，错误 scope 拒绝；
  requested 只确认请求发出，原 operation 继续发布真实收据。现代
  Worker 要求 FILE_CANCEL_VERSION=1，Pal 声明对应能力；本批 receipt
  layouts 要求成对 native/Python artifact。全局 ABI/发布矩阵留待最终
  发布验收，不接受把旧 layout 当新版解析或静默回退。
- focused native fixture 覆盖控制器分配拒绝、soft/hard pre-cancel、
  text/render/read/mkdir、已 applied/synced CAS、错 ID、重复请求及
  扣住 callback 时 caller/close 仍等待。15项 codec 检查保留物理状态。
  Jacquard-generated CAS topology 对拍及新 physical-join/effect guards
  通过；两个独立 mutant 产生预期反例。checked / ASan / UBSan 通过，
  关闭 default suppressions 的 Valgrind 为0 errors，三类 lost 均0，
  200 bytes / 2 blocks Lease registry reachable。实际 -fno-exceptions
  gate/registry/I/O/read/text 5个 driver 通过，不扩称整个 linked Runtime。
- 在相同 detached source/artifact 上跑 focused 验收：真实 resident
  binding 被 POSIX lock 扣住时收到 FF 取消，释放后仍交付 APPLIED、
  directory_synced、work_started 和原 success stage，且不产生 manifest；
  I/O + 禁止 reference 算法的 mutation 检查通过。双 DSO import order
  实际 read/text 两项通过。源码稳定快照防止其他并行 Pal 迁移改变
  验收版本。本轮此前的完整 CTest120/120、Worker228 passed / 2 skips
  是历史检查；以下新验收节奏下不再逐批重复这些全量。
- 取消目前针对已接纳的运行操作。等待 compatibility scope 的请求、
  Python asyncio task cancellation、不可中断 backend 调用以及完整
  native mutation 编排仍需收口；requested 不是立即停止或回滚承诺。
  Phase 4/5/6 未完成，没有激活、push 或发布。

### 后续验收节奏（用户明确要求）

- 后续只运行与改动对应的 focused 编译、契约/生命周期检查；整个
  Phase 6 接通后再统一全量。不再每个小增量反复跑完整 CTest、Worker、
  Host 或 Pal 全量。仍保留必要的故障/取消/physical join 检查与源码
  generated-relation 对拍；按完整业务链推进，减少临时兼容桥接。

### Shared native mutation execution — ordinary write/edit

- Pal authoritative source `830aea30` + `dbcceab6` + `1dbe1dd4` now owns
  ordinary mutation observation/digest, exact visible-grant authorization,
  text planning, revision/liveness admission, physical CAS and snapshot
  publication. Pal and standalone Worker use one exported service. Python
  validates tool inputs/resolves paths and presents the returned result.
- Owning nothrow buffers move observe → plan → CAS → result. Three physical
  jobs reuse the existing libuv/FF awaitable, owner uv_executor and the same
  FF cancellation controller. No additional executor, app mutex/CV/Future or
  independent cancellation arbiter was introduced.
- The FF registry reserves one of 64 effect slots per scope before mutation.
  Completion stores fixed-size physical facts before Portal presentation;
  finish transfers the operation identity without allocation. Exact scoped
  effect query survives presentation failure and pending synchronization;
  explicit retirement removes it and forbids replay. Full receipt retention
  refuses admission before effects; reads do not consume an effect slot.
- `FileMutationPhase` C++ and base TLA come from Jacquard. Guard-model TLC
  checks physical join, known applied facts, current admission and publication;
  early-receipt, lost-applied and stale-admission mutants fail as expected.
- Focused evidence only: 4 file C++ drivers with `-fno-exceptions`; 17 resident
  mutation/cancellation/parity tests; 7 standalone Worker file tests; 2 DSO
  import-order checks; final native receipt/cancel cases 3 passed. The mutation
  lifecycle fixture passed ASan+UBSan and unsuppressed Valgrind (zero access
  errors; zero definite/indirect/possible loss; 200 bytes Lease registry still
  reachable; zero suppressions). Changed Python wire modules passed strict
  mypy. Logs: `file-mutation-*` in Pal build/ and Shell build/modern/.
- Real Release whole-registry write, hot cache, fsync included, 10 warmups +
  100 samples (p50/p95 us): 1,024 bytes reference 232/243 vs native 235/263;
  65,536 bytes 503/537 vs 1,162/1,997; 1,000,000 bytes 4,446/4,528 vs
  17,931/19,575. Large-buffer scalar hashing/scans remain a performance gate;
  this batch makes no general speedup claim.
- Remaining: protected host-helper calls still take the compatibility
  orchestration path; native intent/physical helper receipts need joining.
  Worker execute/sync/close still use the Python synchronous scope adapter
  and to_thread. Queued cancellation, exception-disabled linked service,
  whole-process memory attribution, Phase 4/5 ownership and final paired
  acceptance remain open. No full suite rerun, activation, push or release.

### Protected helper intents — shared native mutation policy

- Pal `f3abec67` / `3f6088af` / `85bd20e7` now routes protected write/edit
  through the same native observation, authorization and planning service.
  The existing host callback runs on its original caller thread. Python
  forwards the authorized preimage/replacement and presents the result;
  it no longer reads snapshots, hashes, plans edits or publishes snapshots
  for this path. Parent creation is an explicit protected-host request.
- A bounded FF-owner Lease cell owns 32 stamped intents. Prepare moves the
  presentation values out before effects and retains native digest/line facts.
  Claim rechecks revision/liveness and the original FF controller, then
  retains UNKNOWN before exposing the host submission. Finish accepts one
  matching intent/controller, joins the real host return and reconciles its
  physical receipt before publication. Unused/unclaimed intents are released
  on scope exit; an unclaimed failure preserves the existing read authority.
- FF cancellation before claim prevents the host call. After a host call has
  started, cancellation and close wait for its real return. APPLIED and known
  directory synchronization survive cancellation, including a simultaneous
  host cleanup failure. No extra executor, app mutex/CV/Future or cancellation
  state machine was added. Existing Jacquard-generated mutation topology is
  reused; guard TLC includes unknown host receipts and an additional expected
  unknown-to-applied upgrade counterexample.
- A refused native completion never repeats the host call. The cold bridge
  preserves an already confirmed APPLIED host receipt and emits no new
  snapshot. In that refusal case the native prepared receipt remains
  conservatively UNKNOWN until reconciliation; the async completion ingress
  remains part of the next Worker work.
- Focused evidence: resident helper/mutation/cancel 13 passed; after preserving
  host diagnostics alongside cancellation, the two affected cases passed.
  Real mounted-editor companion compatibility 2 passed; standalone Worker
  files 7 passed; two-DSO import-order checks 2 passed; shared mutation fixture
  and generated/guarded models 2 passed. The exception-disabled checked native
  fixture passed; ASan+UBSan passed; unsuppressed Valgrind reports zero access
  errors and zero definite/indirect/possible loss (200 bytes Lease registry
  reachable, zero suppressions). Changed wire modules passed strict mypy.
  Evidence logs are `file-helper-*` under Pal build/ and Shell build/modern/.
- Paired verification uses the frozen source worktree at `85bd20e7` (its C++
  matches `3f6088af`) and the checked resident build; exporter conformance is
  clean. No full suite rerun. Worker to_thread/sync-scope ingress, queued
  cancellation and the remaining Phase 4/5/6 acceptance are still open.
  No activation, push or release.

### Native asynchronous file dispatcher — owner integration checkpoint

- Authoritative Pal checkpoint: `6bd6545d`. The exported shared service now
  has typed execute/sync/drain requests, FF controls allocated before enqueue,
  same-scope FIFO admission and independent-scope physical work on the existing
  FF/libuv backend. `FileLogicalLane` owns it on its existing uv executor;
  this increment adds no executor thread, Python Future, mutex or CV.
- A bounded 32-slot shared Lease mailbox retains owning results through an
  explicit metadata acknowledgement. A successful feedback enqueue is not
  reported as successful registry completion. Stamped credits prevent stale
  result reuse. Atomic withdrawal cannot overtake a caller publishing an
  accepted physical helper receipt; EOF consumes that receipt before dropping
  presentation interest. Notification handles and physical work join before
  their owner pins retire. Completion ingress remains available to accepted
  helper work while the lane closes.
- Four Jacquard definitions generate the task, notification, retained-slot and
  owner transition relations and their base TLA modules. Focused TLC checks
  verify those exact generated relations and guarded physical/poll join,
  retained-effect and metadata-ack properties for one task and at most two
  helper continuations. Early-free and lost-effect mutants produce expected
  counterexamples. These bounds do not prove scheduling fairness or arbitrary
  C++ payload guards.
- Focused Linux evidence: `file-execution-focused-tests.log` in `build/modern`
  records 4/4 passed (native dispatcher, existing lane lifecycle, exception-
  disabled retained-slot fixture, generated models). The fixture exercises
  independent scopes, queued FF cancellation, protected helper completion,
  accepted helper receipt versus EOF, abandonment and lane close. The shared
  slot fixture also exchanges 2,000 owning payload/ack pairs between threads.
  `file-execution-sanitized.log` passes ASan/UBSan. Unsuppressed Memcheck in
  `file-execution-valgrind.log`: 0 errors; 0 definite/indirect/possible loss;
  568 bytes still reachable in two Lease bookkeeping allocations; 0 suppressed.
  The standalone retained-slot target builds with `-fno-exceptions`; the
  compatibility lane and whole linked runtime still use exception boundaries.
- This is C++ owner integration, not the completed Worker migration. Portal
  request/result conversion, the shared Python async presentation bridge,
  synchronous admission before `file_execute` ACK, Worker sync/close draining,
  and replacement of its file `asyncio.to_thread` calls remain next. The new
  notification ingress is currently POSIX-only; existing Windows compatibility
  code is retained behind the platform guard, without a Windows async claim.
  Phase 4/5 ownership, real Worker acceptance, performance/memory attribution
  and the final combined acceptance remain open. No production activation,
  push or release; only focused checks were run in this increment.

### Async Portal file calls in the actual Worker

- Pal `c10d0cea` supplies the shared Portal submit/take/feedback codecs and
  Python notification/presentation adapter. The method inventory remains in
  `execution_logical.def`; the Shell async capability is explicit. The modern
  POSIX Worker rejects a missing `FILE_ASYNC_VERSION=1` instead of silently
  selecting the old waiting layer. The explicit legacy oracle and the
  previously declared Windows compatibility path remain separate profiles.
- Worker `file_execute` submits its native owning request before returning
  admission. Immediate cancellation can therefore find the original FF
  controller while its scope is queued. Independent scopes progress while
  another scope is occupied. Execution, synchronization and drain in the
  Linux native path use notification descriptors and retained native slots;
  no file `asyncio.to_thread`, new Python Future, mutex or CV is used there.
  Python retains the necessary Portal call/descriptor and formats DTOs.
- The adapter consumes the native result before trusting a wake byte. A
  cancelled socket waiter may already have consumed that byte; it still
  drains the retained operation and metadata ACK, publishes the original
  journal receipt, then propagates waiter cancellation. Native cancellation
  also takes precedence over deferred malformed-tool-input diagnostics.
  Read/write/edit validation and presentation reuse the same Pal functions;
  there is no second Python preimage/hash/edit planner in the async path.
- Protected helper prepare/claim/finish uses the same opaque native intent and
  caller-thread cold callback. An accepted callback is not retried. Confirmed
  APPLIED and partial-edit diagnostics survive refused completion metadata;
  presentation failures can recover the already retained original physical
  receipt. A successful metadata submission still requires its actual native
  completion acknowledgement before the Worker settles the operation.
- Drain now has a dedicated native credit in addition to 32 work credits.
  Filling all work slots refuses another operation as NOT_STARTED while
  allowing close to wait for outstanding callbacks and notification joins.
  `FileAuthority` destruction releases the GIL during its physical owner join.
  Explicit admission failures also retire the large transient input DTO.
- Focused evidence: `build/default-native/file-async-worker-focused.log`
  records the intermediate 14-case pass; the final
  `file-async-worker-final-focused.log` records 17/17 file Worker cases. The
  cancellation-priority increment also has a passing 3-case targeted run in
  `file-async-cancel-priority-tests.log`.
  The cases include no Python thread offload in native file execution/sync/
  close, independent scopes, cancellation immediately after admission,
  cancellation after a consumed wake, exact ACK/visibility/revision behavior,
  applied-result conversion failure, failed final metadata ACK with preserved
  partial-edit diagnostics, helper durability/completion failure,
  cancellation-safe close and capacity-pressure drain. The standalone legacy
  file smoke exercised 7 existing cases successfully. Missing modern
  capabilities and the final close path pass a separate 3-case check.
- Native lifecycle/resource checks: 3/3 focused CTest targets pass, including
  exception-disabled retained-slot exchange and a full-capacity drain through
  the spare credit. ASan/UBSan pass; unsuppressed native fixture Memcheck has
  0 errors and 0 definite/indirect/possible loss, with 568 bytes in two Lease
  bookkeeping allocations still reachable and no suppressions. This is not
  whole-process leak freedom. The async service header also compiles with
  exceptions disabled; the shared Gate cancellation adapter compiles with
  its actual dependency includes. The whole linked runtime remains mixed.
- Shared Python checks: 8 changed modules pass mypy, followed by 3 modules
  covering the final cancellation DTO change. Pal companion tests pass 7
  focused cases plus 2 cancellation/helper cases against the stable resident
  file ABI. Both DSO import orders pass (2 cases). Those resident checks prove
  compatible shared tool presentation, not a Pal asynchronous tool migration.
  Export conformance passes from the authoritative Pal source.
- Still open: actual Pal Gate/tool async integration; the Windows notification
  port; path canonicalization currently performed by shared Python input
  preparation (this is not a claim that every filesystem touch left the caller
  loop); remaining Phase 4/5 ownership; real-process memory/performance
  attribution and final combined acceptance. The generated topology is
  unchanged in this increment; its previous guarded TLC evidence has the same
  declared bounds. Pal `7801607d` records the cancellation-priority fix; the
  final retained-receipt change is identified by the exported `SOURCE.json`. No full suite, production activation, push or release.

### File result retention failure keeps the original physical outcome

- The native Worker now settles a result-blob allocation/budget failure through
  the existing small operation-error channel. It queries the exact scope and
  original operation's already retained native receipt; confirmed APPLIED is
  preserved, and known admission refusal remains NOT_STARTED. The full file
  result is explicitly unavailable. No file operation or helper is retried,
  no replacement operation ID is created, and no delivery grant is fabricated.
  The explicit legacy oracle retains its previous failure behavior.
- `build/default-native/file-async-blob-capacity.log`: 2 focused cases pass for
  a physically applied write with no result-blob capacity and simultaneous
  native-work/result-budget exhaustion before admission. Both original journal
  entries settle, and the applied operation's duplicate query remains stable.
  These follow the 17-case native Worker pass recorded above; no full suite was
  repeated for this failure-path change.

### Pal local tools share the asynchronous native file owner

- Pal `fff03dbc` connects `FileCapabilityMixin`'s real async handlers and
  `FileReadTool`/`FileWriteTool`/`FileEditTool.ainvoke` to the shared FF service.
  The existing Gate uv executor owns the dispatcher; its existing logical
  store pool now has a real owner-local Lease. Local requests use their actual
  StoreNumber, session and visibility projections. They do not copy grants
  into another registry. Same-store/session requests wait for the preceding
  metadata acknowledgement; independent stores can progress. Logical retirement
  refuses while queued/physical/helper work still uses that store.
- The shared retained-slot protocol adds a read-only physical-receipt query
  by the original stamped ticket. Presentation failure, payload conversion
  failure and failed completion acknowledgement preserve confirmed APPLIED
  and durability without replaying a write or fabricating an L1 grant. The
  paired capability is now `FILE_ASYNC_VERSION=2` in Shell and
  `EXECUTION_FILE_ASYNC_ENABLED=2` in Pal; the POSIX Worker requires version 2.
  Ordinary registry/wire contracts are unchanged. Protected callbacks remain
  on their caller thread and use the same native helper intent and FF control.
- Gate close uses the existing FF close gates and joins physical work and
  notification callbacks. Temporary reply pins protect late take/feedback
  calls. The closed transport inventory remains alive until its facade is
  destroyed, so an after-close Portal call does not inspect destroyed storage.
  Shell uses the same lifetime rule and direct-store retirement guard.
- Real Portal evidence uses the detached Pal source at `fff03dbc` and matching
  resident/model assemblies. Pal `build/file-async-local-final.log`: 8 focused
  cases pass, including the actual async capability entrypoint with synchronous
  file orchestration and `asyncio.to_thread` forbidden, L1-before-overwrite,
  immutable snapshot reads/pins, a real protected helper partial edit, four
  retained-receipt failure paths, and cancelled physical work that returns its
  actual APPLIED receipt. Two existing helper cancellation/completion cases
  also pass in `file-async-local-helper-focused.log`.
- Shell `build/default-native/file-async-local-worker-focused.log`: 19 file
  Worker cases pass against version 2. `file-async-local-cpp-focused.log`:
  2 C++ file execution/lane cases pass. `file-async-local-dso.log`: both DSO
  import orders pass with actual concurrent async reads in both authorities;
  the first invocation without the resident on PYTHONPATH skipped and is not
  counted as evidence. Existing Portal builtin-type deprecation warnings remain.
  Authoritative export conformance and mypy on 7 changed Pal modules pass.
- Pal's actual Gate driver builds with exceptions disabled and passes the
  new direct-store, FIFO, independent-store, queued-cancel, helper, retained
  receipt, retirement and forced-join cases, alongside existing lifecycle
  cases. ASan/UBSan pass in `file-async-local-gate-sanitized.log`. Unsuppressed
  Memcheck in `file-async-local-gate-valgrind.log`: 0 errors, 0 definite /
  indirect / possible loss; 2,152 bytes in two Lease bookkeeping allocations
  still reachable, 0 suppressed. This is standalone evidence; the whole linked
  runtime still has compatibility exception boundaries and no whole-process
  leak-freedom claim is made.
- Jacquard generated relations are unchanged. The guarded model extends that
  generated relation with a bounded read-only query preserving existing physical
  facts. `build/file-async-local-models.log`: four generated models and the
  guarded model pass; early-free and lost-effect mutants fail as expected.
  Bounds are one task, up to two helper continuations and one query. Repeated
  queries, store scheduling/fairness and arbitrary runtime payload guards are
  covered only where exercised by runtime fixtures, not claimed as TLC proofs.
- Still open: remaining Phase 4/5 host ownership, caller-side path
  canonicalization, the Windows async notification port, real-process
  memory/performance attribution and final combined acceptance. No full suite,
  production activation, push or release was performed in this increment.

### Native observation claims and event frontiers in the real host

- The resident `ObservationOwner` now uses `_pal_shell_host.ObservationLedger`
  (`OBSERVATION_LEDGER_VERSION=1`) as its claim and event-frontier authority.
  Each event has an owning native identity, captured counters, a monotonically
  issued handle, and the existing Jacquard `ShellObservationDelivery` machine.
  Prepare, claim, release, successful/failed delivery, real ACK and retirement
  use that generated relation. A stale generation cannot commit or acknowledge
  a newer claim; one session cannot acquire competing claims, including when
  its Python claimant/DTO cache is cleared. The Python `covered` facade is a
  read-only native view, not a second mutable frontier map.
- The stable C++ owner has a real exclusive Lease and scoped read/write loans.
  Every operation checks its original host thread independently of the GIL.
  These bounded synchronous metadata turns perform no I/O, wait, Python
  callback, mutex/CV/Future work or cross-thread handoff. This increment is not
  the remaining FF scheduling migration: output preparation/refresh/ACK tasks,
  waiters, latest raw/semantic snapshots and host message construction still
  have Python orchestration. The explicit sandbox role continues its existing
  independent reference profile; it does not load the resident owner DSO.
- Admission is bounded at 4,096 native event slots and 4,096 scope slots with
  explicit full/invalid/conflict/exhaustion statuses. Allocation uses nothrow
  preparation; failed admission rolls back newly reserved scope storage.
  Superseded unclaimed events and stale preparation results retire their exact
  handles. Session retirement invalidates all its old handles without reusing
  their numbers. An event committed to L1 stays retained until the actual ACK
  or explicit session/owner retirement, rather than pretending that cleanup
  has succeeded.
- L1 success, failed output diagnostics and byte delivery stay distinct.
  Output failure does not create a byte grant or ACK. The existing
  `commit_event(output_delivered=False)` contract can cover an event without
  claiming its output bytes. Storage for the no-allocation completion turn is
  reserved at offer. Status-only Portal operations return small integer codes;
  offer/claim DTO conversion failure compensates the original native handle
  through the Portal receiver's pinned synchronous route. The owning prepared
  DTO is installed before native readiness, with rollback on publication
  failure. No result is silently converted into a successful default.
- Real host evidence in `build/default-native/observation-ledger-final.log`:
  26 focused cases pass (24 observation/Portal cases and 2 production claim/
  stale-state cases). Coverage includes failed L1 commit, failed prepared DTO
  publication, stale/superseded events, independent event/byte coverage,
  hidden-state reprojection, native admission despite a cleared host cache,
  wrong-thread calls, unwatch after resident claim and exact late receipts.
  Two output-cleanup companion cases pass in the earlier host-focused run.
  Its first two production launches failed because the source-tree local
  worker path was absent; with explicit `PAL_SHELL_LOCAL_WORKER` the focused
  production cases pass. Three metadata/package/role-profile cases also pass.
- `observation-ledger-cpp-models.log`: the exception-disabled ledger driver,
  actual Portal converter publication-failure driver, and guarded generated
  TLC check pass. The converter driver injects real `Py_BuildValue` failure and
  verifies offer retirement, claim release and stale-generation refusal.
  Portal's existing Python backend still requires exceptions; only the
  separate business driver is claimed as exception-disabled. The generated
  relation is unchanged; TLC covers its declared single-event/claim bounds
  and negative stale-claim mutant, not arbitrary pool keys or host scheduling.
- ASan/UBSan pass in `observation-ledger-sanitized.log`. Unsuppressed standalone
  Memcheck in `observation-ledger-valgrind.log` reports 0 errors and 0 blocks
  remaining, with 4,110 allocations/frees. The embedded Portal fixture is not
  a green whole-process Memcheck result: `observation-ledger-publication-
  valgrind.log` reports 154,604 bytes definitely lost in 2,876 blocks, 403
  report contexts, and 724 bytes reachable. A separately compiled program
  containing only `Py_Initialize(); Py_FinalizeEx();`, linked to the same
  libpython3.13 and run with identical `PYTHONMALLOC=malloc`/unsuppressed
  options, reproduces exactly those definite-loss totals and 403 contexts;
  see `observation-ledger-python-baseline-valgrind.log`. The fixture adds 200
  reachable bytes in two Lease bookkeeping allocations. No suppression was
  added and no whole-resident leak-freedom claim is made.
- Still open: the remainder of Observation/Output/Host ownership and FF
  orchestration, Phase 4 transport/router cleanup, caller-side file path
  canonicalization, Windows async notification, real-process performance/
  memory attribution and final combined acceptance. No full suite, activation,
  push or release was performed; Phase 4/5/6 are not complete.

### Native observation snapshot ordering and revisions

- The same resident Lease owner now retains semantic snapshots, their revision
  counter and ordering facts. The Python `latest` map holds owning display DTOs;
  clearing that cache neither resets revision nor allows an older observation
  to replace native facts. `note_tool_state` and event/state matching query the
  native projection instead of comparing Python semantic dictionaries. The
  paired host capability is now `OBSERVATION_LEDGER_VERSION=2`; missing/older
  artifacts are rejected. The explicit sandbox role keeps its reference profile.
- The native projection preserves field presence, explicit null, signed and
  unsigned scalar integers, UTF-8 text, and boolean/integer scalar equality.
  It reuses the existing native semantic-clock and regression policies:
  clock-only refreshes and byte growth do not advance semantic revision;
  older watch/event counters, terminal regression or lost output bytes cannot
  replace a retained snapshot. The new closed Portal DTO accepts scalar
  metadata, not arbitrary Python objects. Existing native read-only codecs
  supply precise counter/clock diagnostics on the cold conversion-error path;
  they never retry admission or supply replacement authoritative state.
- Snapshot installation uses an owning candidate and a stamped publication
  acknowledgement. Jacquard `observation_capture.inc` generates the C++
  Prepared/Published/Discarded relation and the base TLA+/config. The host saves
  its display DTO before publishing that candidate through an allocation-free
  native commit. Failed DTO publication or failed candidate receipt handling
  discards the exact candidate and preserves the previous revision. Portal
  conversion failure compensates through the receiver's pinned synchronous
  route, including when an older published snapshot already exists. Retired
  candidate IDs cannot publish a replacement. Session/owner retirement clears
  both current and prepared native records.
- The adapter keeps the original owning Portal receipt until its handle has
  been handed off. Status checking returns the original status/tuple instead
  of allocating another receipt tuple; event offer/claim failure also releases
  the exact newly issued native authority. The resident no longer materializes
  a Python semantic-state dict on every refresh. `Snapshot.state` remains a
  lazy display projection for inspection; it does not decide revision or
  current-state identity. Raw DTO copying and display timestamps remain Python.
- `build/default-native/observation-snapshot-final.log`: 34 focused cases pass
  (31 observation/Portal and 3 production cases). They cover cleared DTO
  caches, stale/terminal snapshots, failed snapshot DTO and receipt publication,
  unchanged clocks, lazy display materialization, malformed input preserving
  prior facts, 160 seeded before/after projection pairs against the reference,
  and production claim/unwatch, late-state and nonblocking release behavior.
  The separate parameter-error check records Portal's generic conversion
  TypeError and verifies the facade's original counter/clock exception kinds.
  Existing builtin-type deprecation warnings remain.
- `observation-snapshot-cpp.log`: the exception-disabled ledger driver, real
  Portal converter driver and new capture TLC check pass. The native fixture
  fills all 4,096 snapshot slots, checks refusal/recovery, unpublished/stale
  candidate rejection, revision/clock/presence behavior and retirement, alongside
  the previous event-ledger cases. Generated conformance, the guarded model
  and its early-publication mutant pass their expected checks. The guard model
  bounds one candidate and its host DTO acknowledgement; it does not prove
  arbitrary pool identities, all metadata values or host scheduling. The C++
  caller protocol supplies that acknowledgement after actual DTO installation.
- `observation-snapshot-sanitized.log` passes ASan/UBSan. Unsuppressed native
  Memcheck in `observation-snapshot-valgrind.log` reports 0 errors and 0 blocks
  remaining, with 12,314 allocations/frees. This does not replace the outstanding
  whole-process memory gate or erase the independently reproduced libpython
  baseline losses recorded above. Portal/bootstrap still have existing
  exception boundaries; only the business driver is claimed exception-disabled.
- Still open: remaining output, session-policy and host ownership, FF scheduling
  of refresh/prepare/ACK/waiters, Phase 4 router/transport work, file path
  canonicalization, Windows async notification, real-process performance/memory
  attribution and final combined acceptance. No full suite, activation, push or
  release was performed; Phase 4/5/6 remain open.

### Native session policy and delivered byte cursors

- The resident observation Lease owner now retains committed/transient/watch
  policy, watch generation, latest status, terminal delivery, output failure,
  target and independent stdout/stderr delivered cursors. Actual native claim
  admission checks this policy, including stale watch and terminal/terminating
  status. Session work and completion-blocker queries use native records.
  Lower watch generations and terminal regressions cannot partly update a
  record; delivered cursors merge monotonically in C++.
- `SessionContexts` preserves the host's mapping interface while storing only
  owning host payloads and stamped native handles for these policy fields.
  The schema comes from the C++ Portal module, now requiring
  `OBSERVATION_LEDGER_VERSION=3`. Replacement installs the host DTO before
  publishing the native candidate; failed host/Portal publication discards
  that exact candidate and preserves the previous record. Retired handles
  cannot read or update replacement sessions. Snapshot materialization copies
  owning byte cursors before awaiting I/O, so session retirement cannot leave
  an asynchronous read using a live policy view.
- `session-policy-final-focused.log`: 16 selected host cases pass, covering
  policy views/publication, Portal, production claim/unwatch/nonblocking release,
  remote transient delivery and Bunshin controls. `session-policy-owner-focused.log`:
  28 observation-owner cases pass. `session-policy-lifetime-focused.log`: two
  focused checks pass for retirement during materialization and foreign-thread
  access to the new Portal methods. Existing builtin-type deprecation warnings
  remain. An initial test collection failed because `tests/pal_host_support`
  was missing from PYTHONPATH; the corrected selected run passed.
- Three focused CTests pass (`session-policy-final-cpp.log`): the native
  exception-disabled driver, real Portal publication-failure fixture and
  session-policy guarded TLC check. The C++ driver exercises 128 concrete claim
  policy combinations. The new guard model EXTENDS Jacquard-generated
  `ShellObservationDelivery`; safe and bypass-policy mutant checks pass their
  expected outcomes. Its boolean `current` abstraction does not prove arbitrary
  counter/status values or runtime scheduling. ASan/UBSan pass; unsuppressed
  native Memcheck reports zero errors and zero remaining blocks, with 12,704
  allocations/frees (`session-policy-valgrind.log`). This is not whole-process
  memory acceptance.
- These remain bounded synchronous host-thread metadata turns under the real
  Lease owner. FF scheduling of refresh/prepare/ACK/waiters, pending-output and
  host-resource ownership, remaining router/transport coordination, caller-side
  file path canonicalization, Windows notification and final paired acceptance
  remain open. The explicit role reference profile remains separate. No full
  suite, activation, push or release was performed; Phase 4/5/6 are incomplete.

### FF-owned host recovery for resident ACK and output materialization

- Resident ACK deduplication, predecessor ordering, five-attempt recovery,
  backoff, reconnect wakeups and cancellation now run through an FF blueprint
  using the existing `uv_executor` and a cancellable awaitable. The same service
  drives recovery of tool/event output materialization. Python retains owning
  callback arguments/results and the host await interface; it no longer runs
  the retry loop for those resident paths. The explicit role reference profile
  retains its existing implementation. Commands are never recovery callbacks.
- The service embeds libuv on the existing host callback thread: native turns
  use `UV_RUN_NOWAIT`, and the boundary arms the next native timer deadline.
  There is no extra owner thread, periodic polling, mutex, condition variable
  or application future. Mutable inventory and per-invocation state use real
  Lease owners. Callback endpoints own FF retain/release references; their
  mandatory completion ABI route stays pinned through final completion.
- FF cancellation requests cancellation of an accepted host callback exactly
  once and waits for its feedback and physical uv timer close. A completed
  predecessor remains retained until its host completion callback retires it;
  neither a duplicate callback nor reconnect creates a new retry budget. New
  stamps are compensated if Portal receipt or host callback publication fails.
  Python tasks are prepared before native claim acknowledgement, including
  cancellation before either coroutine starts. The paired capability is
  `HOST_RECOVERY_VERSION=1`; missing/older artifacts are rejected.
- `host-recovery-final-focused.log`: 39 focused cases pass (7 recovery/Portal,
  28 observation-owner, 3 production and 1 remote transient recovery case).
  `host-recovery-task-failure-focused.log`: three additional task-preparation
  failure cases pass without starting or orphaning host work; failed ACK task
  preparation retains its session and permits a later real ACK. Two selected
  Bunshin role controls/watch cases also pass (`host-recovery-role-focused.log`).
  The pre-submit cancellation check also passes without relying on shutdown
  (`host-recovery-presubmit-cancel-focused.log`). Observation-only
  fixtures use the service's explicit 1 ms test clock; production and remote
  acceptance retain the real default backoff. Existing builtin-type warnings
  remain. Default and explicit legacy-oracle host module builds both pass.
- Three focused CTests pass: native exception-disabled/Lease-checked recovery,
  actual Portal publication compensation, and guarded TLC. Jacquard generates
  `ShellHostRecovery.tla/.cfg` directly from `host_recovery.inc`; the guard model
  extends that relation with bounded attempts and host-return evidence. The
  premature-join mutant yields its expected counterexample. This abstraction
  does not prove arbitrary identities, FF scheduling or dishonest host feedback.
  The actual bridge's cancellation/drain tests exercise its feedback protocol.
  The C++ fixture also fills all 256 retained slots and verifies capacity
  refusal/recovery, stale attempt rejection and retirement ordering.
- ASan/UBSan pass. Unsuppressed native Memcheck reports zero errors, zero
  definite/indirect/possible loss, and 4,424 reachable bytes in two Lease root
  registry/bucket allocations (`host-recovery-valgrind.log`). Portal and uv
  bootstrap retain existing exception boundaries; the separate business driver
  is exception-disabled. This is not whole-resident memory acceptance.
- Still open: native selection/scheduling of refresh/preparation/readiness
  waiters, pending-output/host-resource ownership and retained-output admission,
  remaining router/transport work, caller-side path canonicalization, Windows
  file notification and final combined performance/memory/paired acceptance.
  No full suite, activation, push or release was performed; Phase 4/5/6 remain
  incomplete.

### Native observation work admission, FF readiness and lifecycle ownership

- Resident refresh/preparation admission now belongs to the same native
  session-policy owner. Separate stamped permits capture the session incarnation,
  watch generation and exact event node; clearing host task associations neither
  admits duplicate work nor authorizes old-watch/session results. Jacquard
  generates the Reserved/Active/Settled/Invalidated relation from
  `observation_work.inc`. FF drives the actual callbacks and their joins.
  Refresh remains one attempt; preparation retains its existing bounded recovery.
  Prepared owning DTOs are installed before native readiness, with compensation
  against the exact captured node on publication failure.
- Resident readiness now parks FF awaitables instead of allocating application
  Futures. The bridge registers first and then rechecks native readiness, so
  reentrant changes during registration cannot lose a wakeup. State/clock-only
  refreshes remain silent. Waiters have 256 separate slots, preserving all 256
  operation slots for reads/ACK. Native scope cancellation and retained-work
  inventory remain authoritative even when host task maps are cleared. Idle
  closure cancels readiness waiters; physical FF/uv shutdown runs on the owner
  before a closed facade may be released by another thread.
- The private capabilities are now `OBSERVATION_LEDGER_VERSION=4`,
  `HOST_RECOVERY_VERSION=2`, and `HOST_LIFECYCLE_VERSION=1`. Actual package
  lifecycle acceptance exposed a background worker entering the owner directly.
  Runtime construction, owner activation, idle checks/close and remote attachment
  now use the existing callback owner. Only the cold foreign caller waits on
  the shared stamped `BlockingReplies` infrastructure, with the GIL released;
  Portal transfers owning values/original exceptions. No new application mutex,
  condition variable or Future implements this boundary. The explicit role
  reference profile remains separate.
- Focused host evidence: 48 recovery/observation/Portal cases pass in
  `observation-work-focused.log`; eight production/remote/Bunshin cases in
  `observation-work-host-focused.log`; three targeted refresh/withdrawal checks
  in `observation-work-refresh-focused.log`; six session/foreign-thread checks
  in `observation-work-session-focused.log`; and six lifecycle/registration/idle
  checks in `observation-work-lifecycle-focused.log`. The real package switch
  and undelivered-output rejection cases both pass in
  `observation-work-package-focused.log`. Groups overlap. Existing builtin-type
  deprecation warnings remain. The legacy-oracle host build also passes.
- Native ledger, FF recovery and actual Portal publication/owning-receipt
  fixtures pass their focused CTests. They cover stale work, replacement
  sessions, exact-node publication compensation, parked/woken/cancelled waiters,
  single-attempt refresh, scoped cancellation and capacity isolation. Safe and
  mutant TLC checks pass for both generated relations. The work guard bounds
  one captured scope and its publication; the FF guard includes immutable
  waiter purpose and limits 1..5. These do not prove arbitrary pool identities,
  host scheduling, or the whole delivery/resource protocol.
- Both standalone drivers pass ASan/UBSan. Unsuppressed native Memcheck reports
  zero errors/lost blocks: the ledger frees all 12,714 allocations; the workflow
  fixture retains 4,424 reachable bytes in two Lease registry/bucket allocations.
  See `observation-work-*-sanitized.log` and `observation-work*-valgrind.log`.
  The cold Portal ABI retains its exception boundary; the business drivers are
  exception-disabled. Whole-process memory/performance acceptance remains open.
- Still open: pending-output and host-resource ownership/retained-output
  admission, remaining router/transport coordination, caller-side file path
  canonicalization, Windows file notification and final combined paired
  acceptance. No full suite, production activation, push or release was
  performed; Phase 4/5/6 remain incomplete.

### Native pending-output admission and delivery decisions

- The resident observation Lease owner now also retains stamped pending-output
  records: immutable target/epoch/output identity, session incarnation, byte
  totals, turn/recovery ancestry and prepared/delivered/failure/borrowed policy.
  Native inventory determines pending work and completion blockers, including
  when host DTO associations are lost. Host output payloads/failure text remain
  owning values at the boundary. Replacing a call invalidates its old handle;
  host/Portal publication failure discards only the unpublished candidate.
  `OBSERVATION_LEDGER_VERSION=5` is required; the bare `PendingOutput` DTO and
  explicit role reference implementation retain their existing contracts.
- Native commit selects wait, borrowed reader, state-only, export failure,
  live delivery or terminal ACK. It applies committed/failure policy and
  monotone delivered byte cursors, publishes native event coverage, and retires
  live/borrowed recovery ancestry in the same owner turn. Borrowed readers do
  not advance the original owner's coverage or ACK. Failure pruning and terminal
  retirement compare the entire target/epoch/output identity, fixing the prior
  output-ID-only failure pruning. An old pending record cannot update a replaced
  session; asynchronous ACK completion checks its captured native incarnation
  before forgetting that session. Existing FF recovery owns physical callbacks,
  retry, cancellation and join; no new application mutex/CV/Future was added.
- Remote materialization reserves native byte capacity before suspension, so
  concurrent reads cannot both admit against an empty host raw-result cache.
  Existing supplied raw output counts against subsequent admission; a refused
  read's diagnostic does not invent retained bytes. Reservations persist through
  failed materialization until retirement because validated partial bytes may
  already exist. Capacity refusal preserves the applied command and original
  output, without releasing or reexecuting it. This is logical host retention
  admission, not proof that all physical output/cache ownership has migrated.
- `pending-output-delivery-focused.log`: 16 selected native view/Portal,
  observation ACK and real production delivery/watch checks pass.
  `pending-output-remote-focused.log`: three checks pass, including real
  local/remote borrowed recovery, honest capacity failure without command replay,
  and replacement-session isolation. `pending-output-inventory-focused.log`
  adds three checks for authoritative inventory, foreign-thread rejection and
  capacity failure. One setdefault/view regression and three observation
  failure/L1-publication/growing-output checks pass in
  `pending-output-failure-projection-focused.log` and
  `pending-output-observation-failure-focused.log`. Groups overlap. Initial
  focused attempts exposed an incomplete test shell fixture and the prior
  lifecycle change's unsupported embedded `NativePlugin.start(None)` path;
  the fixture and same-loop lifecycle capture were corrected, and affected
  cases passed. Existing builtin-type deprecation warnings remain.
- Three focused CTests pass in `pending-output-inventory-native-focused.log`:
  exception-disabled native output decisions, actual Portal receipt failure
  compensation, and guarded TLC. The C++ driver covers full 4,096-entry inventory,
  reclamation, stale handles, pending-read capacity, complete identity matching,
  borrowed/cyclic ancestry, overflow and replaced sessions. Jacquard emits
  `ShellPendingOutput.tla/.cfg` from `pending_output.inc`; its separate guard
  checks the bounded commit-to-ACK selector and an expected missing-proof mutant.
  This model does not prove physical FF ACK, separately authorized observation
  ACKs, arbitrary pool identities or host scheduling.
- ASan/UBSan pass (`pending-output-final-sanitized.log`). Unsuppressed native
  Memcheck reports zero errors and zero blocks remaining, with 4,122 allocations
  and frees (`pending-output-final-valgrind.log`). The default and explicit
  legacy-oracle host modules both build. Portal/bootstrap retain their existing
  exception boundary; whole-resident memory/performance acceptance remains open.
- Still open: remaining physical output/cache and host-resource ownership,
  router/transport coordination, caller-side file path canonicalization, Windows
  notification and final combined paired acceptance. No full suite, activation,
  push or release was performed; Phase 4/5/6 remain incomplete.

### Native remote output cache and physical file I/O

- Resident remote output materialization now uses a native cache inventory under
  real Lease access. It owns complete target/epoch/native-output identity,
  generated private spool paths, per-stream validated prefixes, independent
  maximum byte reservations, stamped requests and cleanup admission. Logical
  admission reserves before RPC: at most 8 MiB per output, 64 MiB across retained
  outputs, 256 records and 32 regular requests plus a separate drain slot.
  Older/smaller snapshots cannot return already-retained capacity; stdout and
  stderr maxima are independent. Retired request handles cannot update
  another request or release its reservation.
- The service reuses the host recovery FF/uv implementation on the existing
  callback thread and the shared Pal `file_backend` awaitable. Its private
  output-spool operation runs create,
  positioned write, exact prefix read, descriptor close and unlink on libuv's
  physical workers. No shared Pal file/edit/authorization implementation was
  forked or changed. Owning chunk buffers cross Portal; native bounds validation
  precedes writes. Actual partial-write/create/remove facts survive cancellation
  and errors. FF cancellation requests cancellation of the worker, and native
  retirement requires its actual after-work callback. An accepted RPC enters
  HostDraining on cancellation and needs separate Returned feedback before join.
- FF predecessor ordering serializes readers and backend release for the same
  complete output identity; different outputs proceed independently. Coalesced
  release callers share both the backend result and the cleanup join. Backend
  release retains the existing outer retry budget; local cleanup has its own
  bounded FF recovery. The Python cache lock, capacity/path dictionaries,
  append loop and `to_thread` prefix reads were removed. Python retains owning
  RPC arguments/results, byte decoding and await adapters. Native cache/resource
  inventory contributes to detach/idle decisions through the router.
- `OUTPUT_CACHE_VERSION=1` is required. The existing host recovery class accepts
  the private native cache facade while retaining its version-2 protocol.
  Async I/O completion currently wakes the existing POSIX callback loop using
  `uv_backend_fd`; unsupported notification backends are rejected without a
  Python cache fallback. Windows notification remains open. Idle closure rejects
  retained cache resources; asynchronous closure joins reads and native unlink.
  Native admission stops before draining, so a missing host closing flag cannot
  admit new reads or backend releases during closure.
  Cancelling closure does not abandon its cleanup. An unpublished Portal receipt
  is compensated against its exact request; cold facade destruction drains native
  I/O before releasing its mandatory completion route. A closed facade can be
  released on a foreign thread, while live reads/writes remain owner-confined.
- Focused host evidence in `build/default-native`: six cache checks pass in
  `output-cache-host-focused.log`, including actual filesystem work with Python
  file I/O/`to_thread`/Lock patched to fail, per-output ordering, independent
  progress, RPC cancellation/resume, identity isolation and invalid chunks.
  Four real remote/production cases pass in `output-cache-real-focused.log`.
  Two cache checks plus real transient borrowed recovery and honest command
  capacity failure pass in `output-cache-cancellation-focused.log`; this uses
  production backoff and completes in 87.63 s despite the 30 s diagnostic stack
  dump. Cancelled close and foreign release checks pass in
  `output-cache-close-focused.log` and `output-cache-affinity-focused.log`.
  `output-cache-final-release-focused.log` adds coalesced release ordering,
  actual remote prefix resumption and actual package update/prepare/uninstall.
  Three final admission/closure/coalesced-release checks pass in
  `output-cache-final-close-focused.log`; direct native close rejection also
  passes in `output-cache-native-close-focused.log`.
  Groups overlap. Existing builtin-type deprecation warnings remain.
- Three focused CTests pass in `output-cache-final-native-focused.log`. The
  exception-disabled, Lease-checked I/O driver verifies cancellation
  after a real write has started, physical-join refusal, preservation of the
  applied prefix, independent stream reservations and complete identity cleanup.
  The real Portal publication fixture and generated guarded TLC also pass.
  An earlier capacity fixture was corrected to release its extra one-byte RPC
  record before asserting the full 64 MiB boundary.
  Jacquard emits `ShellOutputCache.tla/.cfg` from `output_cache.inc`; its guard
  checks physical/host-return evidence and an expected early-join mutant. The
  model abstracts saved prefixes as booleans and assumes truthful host-return
  feedback; it does not prove arbitrary byte counts, identities or OS I/O liveness.
- ASan/UBSan pass (`output-cache-sanitized.log`). Unsuppressed native Memcheck
  reports zero errors and zero definite/indirect/possible loss; 200 reachable
  bytes in two Lease registry allocations remain (`output-cache-valgrind.log`).
  Default and explicit legacy-oracle host module builds pass. Portal/bootstrap
  retain their exception boundary. These are not whole-process memory or
  performance acceptance results.
- Still open: an explicit native use/return lifetime for paths borrowed by Pal
  snapshot export, local output materialization and remaining snapshot/preview
  filesystem work, plus router/transport ownership, caller-side path
  canonicalization, Windows notification and final combined paired acceptance.
  Returning a cache path is not evidence that its later consumer has joined;
  final release must also account for that use before Phase 5 can close. No full
  suite, activation, push or release was performed; Phase 4/5/6 remain incomplete.

### Native output use/return scopes and local materialization

- The output-cache Jacquard machine now separates Ready, Using and UseDraining.
  A successful materialization enters a native use scope around its actual Pal
  consumer. Backend release remains behind that same FF resource key until the
  consumer returns; cancellation cannot retire the use. Actual Pal snapshot
  capture runs on its existing compatibility worker and is joined through
  repeated caller cancellation before Used feedback. A produced snapshot whose
  FF result handoff is cancelled is compensated exactly once, including the
  outer recovery handoff. Pal retains snapshot publication/digest/history
  authority; this is not yet native streaming snapshot ingestion.
- Local output prefix/range reads and snapshot inline/preview reads now use the
  shared native FF/libuv file backend. Native external records own path/range
  values and use receipts, but never unlink engine-owned or Pal-owned source
  files. The explicit reference profile retains its separate Python reader.
  The 32 physical I/O slots are separate from 256 accepted file-use slots, so
  held consumers do not exhaust the I/O band needed by nested preview reads.
  The bounded record/use capacities still apply; this does not prove liveness
  under arbitrary resource saturation.
- Worker and local sources have distinct native and FF keys. Worker target zero
  still uses its authenticated output RPC and private native cache; it is not
  treated as a host-local source. Resident release paths, including cancelled
  session cleanup, join the corresponding file use before backend deletion.
  `OUTPUT_CACHE_VERSION=2` is required; no application mutex/CV/Future or new
  owner thread was introduced by this increment.
- Reset now replaces the closed observation/recovery owners after their join,
  rebinds the registered event source's payload associations, and preserves the
  shared Shell owner identity. The existing production reset regression first
  reproduced a closed-ledger publication refusal; it and a new repeated-reset
  background-delivery case pass in `output-use-reset-focused.log` (two cases).
- Focused host evidence in `build/default-native`: eleven initial cases pass in
  `output-use-first-focused.log`; five use/local-I/O/actual Pal export cases pass
  in `output-use-consumer-focused.log`; two cancelled-reference-handoff checks
  pass in `output-use-handoff-focused.log`; two worker-zero source identity/RPC
  checks pass in `output-use-worker-zero-focused.log`. After adding source keys,
  actual local/remote export-release and repeated cancellation pass again in
  `output-use-final-source-host-focused.log` (three cases). Groups overlap;
  existing builtin-type deprecation warnings remain. No full suite was run.
- Three focused CTests pass in `output-use-source-native-focused.log`: the
  exception-disabled, Lease-checked native cache driver, Portal publication and
  generated guarded TLC. The driver includes actual positioned reads, refusal
  to retire an accepted use, source preservation and 32 held consumers with a
  nested read. The later Portal owning-local-value/unpublished-receipt
  compensation addition passes in `output-use-publication-focused.log`.
  Jacquard emits the base relation; the separate guard now includes actual
  consumer-return evidence and rejects the expected early-join mutant. It
  assumes honest host/use feedback and does not prove arbitrary identity,
  byte-count, scheduling or OS I/O behavior.
- ASan/UBSan pass (`output-use-sanitized.log`). Unsuppressed native Memcheck
  reports zero errors and zero definite/indirect/possible loss; 200 reachable
  bytes in two Lease registry allocations remain (`output-use-valgrind.log`).
  Default and explicit legacy-oracle host builds pass. Whole-process memory
  and performance acceptance remain open.
- Still open: remaining native router/transport and host-file retention
  ownership, native streaming snapshot ingestion, caller-side path
  canonicalization, Windows asynchronous notification and final combined paired
  acceptance. Phase 6's shared native file engine is integrated, but these
  earlier-stage and host-side gates prevent declaring Phase 4/5/6 complete.
  No activation, push or release was performed.

### Native route operation policy, result adoption and event selection

- The real resident RouteRegistry now owns submitted/privileged/signed/resolved,
  read-only/control/transient flags and latest status under a generated
  ShellRouteOperation lifecycle. Submitted, signed and resolved facts cannot
  regress; captured classifications cannot change after submission. A context
  flag cannot invent a resolved result without an accepted observation.
  Python operation_context is a view of that native record; its only retained
  dictionaries associate owning Pal objects and display/input-lease values with
  native handles. Removing the operation clears those associations. Callers
  retaining input-use metadata across a suspension capture an owning value.
- Result adoption is one native metadata turn: validate the ticket and observed
  worker epoch, reject released/detached ownership, select the monotone snapshot,
  allocate/retain public-session identity, bind its index and mark only that
  operation resolved. It reuses the existing shared native observation-order
  relation. Native ownership retains the original serialized wire payload as an
  opaque owning value; Python still serializes/decodes that ABI payload. A
  published observation/identity cannot be overwritten through generic setters.
- Native projections now decide restore_execution records, delivery versus
  running/unknown state, unsigned privilege retention, idle work, poll groups,
  event ownership and adopt/skip/defer. Python's corresponding business loops
  were removed. Explicit execution identity fences target/epoch/control aliases;
  older workers' session matching selects the earliest owned execution, never
  confirms an unknown control. Output retirement matches target/epoch/output,
  removes resolved aliases and the session index, and retains unresolved
  controls until their own response settles. Consumed remote-session tombstones
  now live in the native registry, preventing late-response resurrection.
- The Portal facade owns the registry through real Lease read/write access on
  the callback thread. Owning copies/handles leave a turn, never a borrowed
  record reference. Foreign reads/writes refuse; a Ticket finalizer on a physical
  thread posts its mandatory release to the captured running callback loop,
  pinning the native facade until that callback. No new owner thread,
  application mutex/CV/Future was added. `ROUTE_REGISTRY_VERSION=2` is required
  by both the facade and package verification hook. Default and explicit legacy
  host builds pass.
- Eleven selected route/real remote checks pass in
  `route-owner-host-focused.log`, including native views, foreign access/finalizer
  return, lost-submit event recovery, stale snapshots, late ACK/read and worker
  restart. Package-generation loader checks pass in
  `route-owner-package-loader-focused.log` (three cases). The first privilege/
  transient group passed fourteen cases and exposed one pre-existing lifecycle
  bug: a physical-thread reconnect directly drove HostRecovery. NativeShellOwner
  attach/detach now reuse the existing LifecycleOwner/native blocking receipt;
  the original failing case passes in
  `route-owner-foreign-reconnect-focused.log`, including live, terminal and
  oneshot unknown transient work. Five final policy/lifecycle/actual package
  update checks pass in `route-owner-final-lifecycle-focused.log`. Groups overlap;
  the native field manifest and package-generation loader pass four focused
  checks in `route-owner-schema-focused.log`; the facade has no second policy
  field list.
  existing builtin-type deprecation warnings remain. No full suite was run.
- Exception-disabled native route and guarded generated TLC checks pass in
  `route-owner-native-focused.log`. After adding complete output-identity
  isolation, native route and actual Lease-checked Portal publication checks pass
  in `route-owner-final-native-focused.log`. Failed Portal publication of an
  accepted adoption retains its ticket, public index and owning result; it does
  not lose the output or authorize replay. Jacquard emits
  ShellRouteOperation.tla/.cfg; its separate guard checks current result/grant
  feedback and an expected missing-proof mutant. This bounded model assumes
  truthful feedback and does not prove arbitrary identities, serialization,
  authorization or physical callback scheduling.
- ASan/UBSan pass (`route-owner-sanitized.log`). Unsuppressed native-domain
  Memcheck reports 44 allocations/frees, zero bytes remaining and zero errors
  (`route-owner-valgrind.log`). These are scoped results; whole-resident memory
  and performance acceptance remain open. Portal/bootstrap retain their existing
  exception boundary.
- Still open: FF ownership of remaining router poll/callback waits, remaining
  local/remote transport and host-file retention ownership, native streaming
  snapshot ingestion, caller-side path canonicalization, Windows asynchronous
  notification and final combined paired acceptance. Phase 4/5/6 remain
  incomplete. No activation, push or release was performed.

### FF-owned resident event polling and callback return permits

- Resident routing no longer runs Python global/per-target `while + sleep`
  polling tasks. It reuses HostRecovery's existing FF `via(uv_executor)` /
  awaitable graph for bounded periodic scopes. C++ owns the fixed poll interval,
  repeat admission, cancellation, accepted callback drain, predecessor ordering
  and physical timer closure. Ordinary recovery retains its independent maximum
  of one to five attempts. Periodic scopes repeat successful/read-retry feedback
  until cancelled; permanent errors end the scope. An exhausted unsigned attempt
  counter refuses admission and closes instead of wrapping. No new owner thread
  or application mutex/CV/Future was introduced.
  Timer rearming refreshes libuv's cached clock after the actual host return;
  a long host await cannot consume the new poll interval or retry backoff.
- Native route policy still selects the desired target/epoch groups. Python
  retains only callback/task associations and dispatches that projection. Route
  index/context mutations notify the existing callback owner immediately,
  including an unknown control introduced after a terminal observation; they no
  longer depend on a global timer discovering new work. Poll capacity refusal
  retains the original operation and never replaces its execution outcome.
  Existing native retirement wakes admission after accepted cancellation joins.
- Each accepted poll receives its exact native ticket/attempt permit. Before
  accepting a returned event batch and each event, the adapter checks that the
  native FF scope remains current. Cancelling and quickly reattaching the same
  port cannot revive the old callback, even if it suppresses cancellation and
  returns a real worker response later. Its replacement remains behind the old
  same-key scope until actual callback return and retirement. Event application
  completes its metadata turn before requesting the next group projection.
- Reachability/reconnect facts and the originating turns to wake are now owned
  by RouteRegistry. Read failures preserve tickets, reset only that probe's
  connectivity evidence, and retry read-only event observation. They do not
  confirm control effects or repeat commands. Failed host processing also resets
  the probe evidence before FF retry. `HOST_RECOVERY_VERSION=3` and
  `ROUTE_REGISTRY_VERSION=3` are required; the package hook checks the new route
  protocol. Default and explicit legacy host builds pass.
- Asynchronous closure stops native admission and joins accepted callbacks
  through repeated caller cancellation. Synchronous idle detach invalidates the
  read scope immediately and pins its native/Python callback owners in the
  existing loop's cleanup task through actual return. The detached callback
  cannot publish an event; it is not discarded merely because logical execution
  is idle. Output-cache closure also joins an already-started shared recovery
  close rather than treating its closed-admission flag as physical completion.
- Initial focused host evidence in `route-poll-host-focused.log`: seventeen
  cases pass and one exposes the missing mutation wakeup described above. The
  original failing lost-submit/unknown-control case passes after correction in
  `route-poll-claim-wakeup-focused.log`. Actual same-port reconnect with a held
  old worker response passes in `route-poll-reconnect-focused.log`; four
  post-mutation remote/reconnect/transient/release cases pass in
  `route-poll-mutation-focused.log`. Twelve idle-detach, privilege and cancelled
  cache-close checks pass in `route-poll-idle-lifecycle-focused.log`. Five local/
  remote, old-worker observe and exact-package-loader checks pass in
  `route-poll-compatibility-focused.log`. Groups overlap; existing builtin-type
  deprecation warnings remain. No full suite was run.
- Four CTests pass in `route-poll-final-native-focused.log`: exception-disabled
  recovery and route drivers, real Lease-checked Portal publication, and guarded
  generated HostRecovery TLC. The driver verifies twelve periodic cycles beyond
  the ordinary retry budget, actual uv timer wake, stale-attempt feedback
  refusal, cancellation/current-permit rejection, same-key reconnect waiting for
  the accepted predecessor, shared capacity and exact native cleanup. Failed
  Portal publication of a periodic scope compensates that exact stamp.
  The Jacquard-generated base relation is reused unchanged; the separate guard
  adds periodic mode with a finite saturated counter abstraction, preserving
  ordinary bounded attempts and rejecting the expected missing-join mutant.
  It does not prove arbitrary identities, 32-bit exhaustion or clock/OS liveness.
- After correcting that cached-clock edge, the native recovery/publication
  checks pass in `route-poll-return-deadline-focused.log`, including a real host
  delay with no intermediate native drive. Periodic cancellation/join and the
  ordinary retry-budget bridge checks pass in `route-poll-final-bridge-focused.log`
  (two cases).
- ASan/UBSan pass (`route-poll-sanitized.log`). Unsuppressed native Memcheck
  reports zero errors and zero definite/indirect/possible loss; 4,424 reachable
  bytes in two Lease registry allocations remain (`route-poll-valgrind.log`).
  These are scoped results, not whole-process memory or performance acceptance.
- Still open: remaining local/remote transport callback/request ownership,
  host-file retention ownership, native streaming snapshot ingestion,
  caller-side path canonicalization, Windows asynchronous notification and final
  combined paired acceptance. Phase 4/5/6 remain incomplete. No activation,
  push or release was performed.

### Unified FF + Lease + Portal + Jacquard closure slices (LocalHostTransport, TypedRpcTransport, HostFileRetention, SnapshotStreamer)

- **Unified Local Host Portal Typed RPC Transport (`LocalHostTransport`, `LOCAL_HOST_TRANSPORT_VERSION=1`)**:
  - Added Jacquard-generated state machines `ShellLocalHostChannel` (`native/domain/local_host_channel.{inc,hpp}`) and `ShellLocalHostClient` (`native/domain/local_host_client.{inc,hpp}`) with base + guarded safe + unsafe mutant TLC specs (`NoEarlyJoin`, `NoEarlyClose`).
  - `native/io/local_host_channel.hpp` uses FF `make_blueprint | via | await | end`, `Lease` (`exclusive_access<State>`, `exclusive_access<Inventory>`), and Jacquard `LocalHostChannelLifecycle` with zero `std::mutex`/CV/`future`/`shared_ptr`.
  - `native/service/local_host_client.hpp` inherits `host_recovery::Service` (`uv_loop_t` + `uv_executor` + `backend_fd()`), speaks Portal Typed RPC directly (`local_wire_generated.h`: `LocalRpcSubmit`, `LocalCommand`, `LocalEvent`), enforces capacity (128 normal / 256 cleanup), ID range `[first, end)`, and `output_dir` path containment.
  - Wired resident (`role=False`) `pal_plugin/pal_shell_native/local_engine.py` to `_pal_shell_host.LocalHostTransport` via `loop.add_reader(backend_fd, ...)`; Bunshin (`role=True`) remains isolated on pure-Python `local_wire.py`. Exported via Portal in `host_export.def` / `host_module.cpp` and verified in `pal_plugin/hooks.py`.
- **Modernized `rpc_transport.h` + Unified Portal Typed RPC Async Transport (`TypedRpcTransport`)**:
  - Added Jacquard-generated `ShellRpcChannel` (`native/domain/rpc_channel.{inc,hpp}`) and `ShellRpcPending` (`native/domain/rpc_pending.{inc,hpp}`) with base + guarded safe + unsafe mutant TLC specs (`NoEarlyClose`, `DeliveredRequiresSettled`).
  - Removed all `std::shared_ptr` and raw lifecycle booleans from `rpc_transport.h`: replaced `LoopPtr` with single-atomic intrusive `LoopRef`, stored channels in `std::map<uint64_t, ChannelEntry>` via `lease::access::exclusive_access<Channel>`, and passed `{LoopRef, channel_id}` by value inside PyCapsule handles.
  - Added `native/service/typed_rpc_transport.hpp` implementing Portal's `async_round_trip` / `async_round_trip_into` over `io::local_host::Channel` (FF + Lease + Jacquard), exercised end-to-end against `shell_service.def` (`Observe`, `ReleaseOutput`, push frames) over a real `socketpair()` + `portal::typed_rpc::router` in `-fno-exceptions` test `tests/typed_rpc_transport.cpp`.
- **Native Host-File Retention Owner (`HostFileRetention`, `HOST_FILE_RETENTION_VERSION=1`)**:
  - Added Jacquard-generated `ShellHostFileScope` (`native/domain/host_file_scope.{inc,hpp}`) with base + guarded safe + unsafe mutant TLC specs (`CommittedBoundedByStaged`).
  - Implemented `native/service/host_file_retention.hpp` (`Lease` + Jacquard + value semantics, `-fno-exceptions`) and Portal binding `native/bindings/host_file_retention.hpp`, registered in `host_export.def` / `host_module.cpp`.
  - Delegated `pal_plugin/pal_shell_native/files.py` (`RemoteFiles`) scope/call/revision/ACK/commit/discard/retire/checkpoint/reconcile state to `_pal_shell_host.HostFileRetention` (lazy-loaded so Bunshin never imports `_pal_shell_host`).
- **Native Streaming Snapshot Ingestion (`SnapshotStreamer`, `SNAPSHOT_STREAMER_VERSION=1`)**:
  - Added Jacquard-generated `ShellSnapshotStream` (`native/domain/snapshot_stream.{inc,hpp}`) with base + guarded safe + unsafe mutant TLC specs (`NoLeakedFd`).
  - Implemented `native/service/snapshot_streamer.hpp` (Unicode maximal-subpart incremental `Utf8Sanitizer` matching CPython `errors="replace"`, 256 KiB `pread` chunking, `Lease` + Jacquard, `-fno-exceptions`) and Portal binding `native/bindings/snapshot_streamer.hpp`, wired into resident `pal_plugin/pal_shell_native/snapshot_delivery.py` and verified in `pal_plugin/hooks.py`.
- **Host lifecycle & routing parity fixes uncovered during full acceptance**:
  - Separated `OutputCache.has_remote_work` from `has_work` so local one-shot `release_local` does not masquerade as `remote_work` while `execution_work` / `close_idle` keep full local+remote idle-detach protection.
  - Propagated the running callback loop across plugin reloads in `pal_plugin/pal_shell_native/plugin.py` / `lifecycle_owner.py` when `core:core` is absent from `port_registry`, eliminating foreign-thread native owner construction and GC termination on `manage_plugin(reload)`.
  - Wrapped `LocalHostSubmitInput` in `native/bindings/local_host_transport.hpp` so field-size validation errors propagate cleanly as `ValueError` -> `ShellRejected` instead of Portal argument-conversion `TypeError`.
- **Combined Linux verification (2026-12-07, `build/modern` with `PAL_SHELL_NATIVE_DOMAIN=ON`, `PAL_SHELL_GENERATED_CLOCK=ON`, `PAL_SHELL_LEASE_CHECKING=ON`)**:
  - Full CTest (including all 6 new Jacquard/TLC base+guarded+mutant suites and `-fno-exceptions` native tests): **147 / 147 passed (100%)**.
  - Full worker pytest (`tests/test_*.py`): **243 passed, 2 skipped, 0 failed**.
  - Full Pal host pytest (`tests/pal_host`, all `pal-shell-native`-owned suites): **`test_remote.py` 52 passed, 1 skipped (`sshd`), 0 failed**; **all other host suites 290 passed, 0 errors** (total **342 passed, 1 skipped**). `PackageService.install` + `hooks.py` verification gate: **`status=ready`, `verify_result={'ok': True, 'local_protocol': 1, 'remote_protocol': 3}`**.
  - Two external `pal-native-core` WIP mismatches observed when pointing `PYTHONPATH` at sibling repo `pal-native-core/build/native-cutover-channel-record` (which is actively being modified out-of-band): `test_shared_file_native.py` (`native file service capability required: file_registry_helper_prepare` inside `pal-native-core`) and `test_native_host_package.py` (`compose_runtime(..., native_core=True)` inside `pal-native-core`). Neither is caused by `pal-shell-native`.
  - ASan + UBSan (`-fno-exceptions -UNDEBUG -fsanitize=address,undefined`) on all 4 new pure-C++ tests (`local_host_client`, `typed_rpc_transport`, `host_file_retention`, `snapshot_streamer`): **4 / 4 passed, 0 errors, 0 leaks**.
  - Release Valgrind (`--leak-check=full --show-leak-kinds=definite,indirect --error-exitcode=1`) on all 4 new pure-C++ tests: **4 / 4 passed, 0 errors, 0 definitely/indirectly/possibly lost bytes**.
  - Static C++ audit across `native/`, `rpc_transport.h`, `host_module.cpp`: **0** uses of `std::mutex`, `std::lock_guard`, `std::unique_lock`, `std::condition_variable`, `std::promise`, `std::future`, `std::shared_ptr`, `std::weak_ptr`.
- **Remaining non-Linux / release-gate items (out of scope on this Linux dev workstation)**: Windows asynchronous notification & Windows/macOS/ARM physical device matrix, cross-repo paired verification once `pal-native-core` finishes its active cutover branch, upstream Jacquard archive license clarification, and live production packaging/activation/push (not performed).

### Second-pass ownership cleanup & full Linux gate closure (2026-12-07)

- **Python lock & `threading.Event` elimination**:
  - Removed all 3 `asyncio.Lock()` instances from `pal_plugin/pal_shell_native/files.py` (`execute`, `acknowledge`, `_schedule_sync`), replacing them with FF single-key FIFO serialization on `HostRecovery` (`file-scope:<scope_id>`) with clean `close_idle()` / `close()` teardown.
  - Replaced `threading.Event()` in `pal_plugin/pal_shell_native/local_engine.py::_disconnect` with native `_pal_shell_host.LifecycleReply`.
  - Replaced `asyncio.Queue(33)` in `python/pal_shell_worker/transport.py` with bounded `deque` + direct single-waiter wakeup.
- **`rpc_module.cpp` & CPython binding cleanup**:
  - Replaced `Io`'s raw `bool`/`int closing` and `try { throw ... } catch (...)` inside libuv callbacks in `rpc_module.cpp` with Jacquard `BasicRpcChannelLifecycle<2>` (`RpcExchangeLifecycle`) and value-typed `ExchangeOutcome` (`ff::result_t<ExchangeOutcome, std::exception_ptr>`).
  - Cleaned up `new(std::nothrow)` and pointer parameters in `native/bindings/slot_transport.hpp` and `native/bindings/client_requests.hpp` (both intentionally retain GC-participating `PyType_Spec` with `tp_traverse`/`tp_clear` for Python cyclic GC over held `PyObject*` actors/futures).
  - Silenced GCC `-Wstringop-overflow=` in `rpc_transport.h::open_channel`.
- **Unified Common Worker Kernel (`CommonWorker`, `COMMON_WORKER_VERSION=1`)**:
  - Added Jacquard + TLC `ShellCommonWorker` (`native/domain/common_worker.{inc,hpp}`, base + guarded safe + unsafe mutant `NoEarlyClose`) and `-fno-exceptions` `native/service/common_worker.hpp` (`Lease` + `Jacquard` + pure C++20 SHA-256 / HMAC-SHA256 / base64url snapshot proof signing & constant-time verification + unified submit/session validation).
  - Exported `CommonWorker` via Portal in `export.def` / `module.cpp` and wired `python/pal_shell_worker/worker.py` (`draining`, monotonic request IDs, snapshot signing/verification, submit/session validation, active-op & close lifecycle).
- **Native Hub Registry (`HubRegistry`, `HUB_REGISTRY_VERSION=1`)**:
  - Added Jacquard + TLC `ShellHubRegistry` (`native/domain/hub_registry.{inc,hpp}`, base + guarded safe + unsafe mutant `NoCloseWithActive`) and `-fno-exceptions` `native/service/hub_registry.hpp` (`Lease` + `Jacquard` target/shortcut/binding/local-privilege resolution and dispatch gating).
  - Exported `HubRegistry` via Portal in `host_export.def` / `host_module.cpp`, verified in `pal_plugin/hooks.py` and `pal_plugin/pal_shell_remote/hub.py` (`_SlotMap` syncs dynamic slot updates into `HubRegistry`).
- **Final Linux verification & gates (2026-12-07)**:
  - **Modern CTest + TLC (`build/modern`)**: **151 / 151 passed (100%)** (including 8 new Jacquard/TLC suites and `shell_v3_observation_adapter_parity`).
  - **Explicit Legacy Oracle (`PAL_SHELL_LEGACY_ORACLE=ON`)**: **28 / 28 CTest passed (100%)**.
  - **Original TLA+ scripts**: `scripts/check_session_tla.sh` **4 / 4 passed** (`SessionLifecycle` 60,824 states, `HostObservation` 157,948 states, `OutputCleanup` 193 states, `LocalGeneration` 157 states); `scripts/check_remote_tla.py` **14 / 14 passed** (6 safe, 6 unsafe counterexamples, 2 witnesses) + `Runtime transition table matches TLA.`
  - **Worker Pytest**: **243 passed, 2 skipped, 0 failed**.
  - **Full Pal Host Pytest (`tests/pal_host/`)**: **342 passed, 4 skipped (1 `sshd`, 3 optional `_pal_native_resident`), 0 failed**.
  - **Pal Host Pytest**: `test_remote.py` + `test_remote_readiness.py` **59 passed, 1 skipped (`sshd`), 0 failed**; all other `tests/pal_host` suites **289 passed, 3 skipped (optional `_pal_native_resident`), 0 failed** (total **348 passed, 4 skipped, 0 failed**); `PackageService.install` + `hooks.py` **ready** (`verify_result={'ok': True, 'local_protocol': 1, 'remote_protocol': 3}`).
  - **ASan + UBSan (`-fno-exceptions -UNDEBUG -fsanitize=address,undefined`)**: **6 / 6 passed** (`local_host_client`, `typed_rpc_transport`, `host_file_retention`, `snapshot_streamer`, `common_worker`, `hub_registry`), 0 errors, 0 leaks.
  - **Release Valgrind (`--leak-check=full --show-leak-kinds=definite,indirect`)**: **6 / 6 passed**, 0 errors, 0 definite/indirect/possible lost bytes.
  - **Static concurrency audit**: **0** uses of `std::mutex`/`lock_guard`/`unique_lock`/`condition_variable`/`promise`/`future`/`shared_ptr`/`weak_ptr` in production C++ (`native/`, `rpc_transport.h`, `rpc_module.cpp`, `host_module.cpp`); **0** uses of `asyncio.Lock`/`threading.Lock`/`threading.Event` in production Python (`pal_shell_native/`, `pal_shell_remote/`, `pal_shell_worker/*.py`).
  - **Formatting**: all 27 new/updated C++ files formatted with `.clang-format.compact`.
  - **Benchmark (`benchmarks/native_phase0.py --rounds 150`, `build/modern` with `PAL_SHELL_LEASE_CHECKING=ON`)**: foreground p50/p95/p99 = `4.013 / 5.124 / 5.602 ms`, background handoff p50/p95/p99 = `1.290 / 1.398 / 1.399 ms`, background read p50 = `14.594 ms`, concurrent 8 p50 = `5.679 ms`, own CPU = `0.248 s`.
  - **Explicitly outside this workstation's scope**: Windows `process_windows.cpp` / Windows async notification / macOS / ARM physical device matrix, cross-repo paired test once `pal-native-core` finishes its active cutover branch, standalone process deployment packaging / OS-level privilege helpers, Jacquard upstream license clarification, and live production packaging/activation/push.

### Third-pass deep closure: zero `shared_ptr` across all production C++, Jacquard `WireDfa`, and pure C++ StandaloneWorker + HubSidecar (2026-12-07)

- **Eliminated final two `std::make_shared` in `module.cpp`**:
  - Replaced `Runtime::bind_owned`'s `std::make_shared<Callback>` and `std::make_shared<Event>` with move-only `std::unique_ptr` captured directly in `flux_foundry::task_wrapper_sbo`.
  - Static audit across **all 122 production C++ files** (`native/**/*.hpp`, `module.cpp`, `rpc_transport.h`, `rpc_module.cpp`, `host_module.cpp`): **0** uses of `shared_ptr`, `make_shared`, `weak_ptr`, `std::mutex`, `condition_variable`, `std::promise`, `std::future`.
- **Jacquard DFA Peer Protocol Validator (`ShellWireDfa`)**:
  - Added `native/domain/wire_dfa.inc` and `native/domain/wire_dfa.hpp` (DFA states `AwaitHello -> AwaitAuth -> Multiplexed -> Rejected / Closed`) enforcing exact protocol version, bounded frame sizes, monotonic request IDs, and fail-closed rejection on any out-of-order/malformed peer frame (`0` heap allocations).
  - Verified base (`ShellWireDfa.tla`), guarded safe (`ShellWireDfaGuards.tla`), and unsafe mutant (`ShellWireDfaUnsafe.cfg`, `NoTrafficBeforeAuth` counterexample) with pinned TLC 2.19 (`shell_wire_dfa_tlc`) and `-fno-exceptions` unit test `tests/wire_dfa.cpp`.
- **Zero-`shared_ptr` Portal Typed RPC Invocation & Pure C++ StandaloneWorker + HubSidecar**:
  - Added value-typed `typed_rpc_transport::invoke<Method>(Transport*, limits, cb, args...)` in `native/service/typed_rpc_transport.hpp` using Portal's `prepared_request<Method>` + `async_round_trip_into` + `decode_response<Method>` with zero `shared_ptr` and `-fno-exceptions`.
  - Built pure C++ `native/service/standalone_worker.hpp` (`ShellWireDfa` + `CommonWorker` + Portal `typed_rpc::router` over FF/libuv `local_host::Channel`) and `native/service/hub_sidecar.hpp` (`HubRegistry` + per-target `RemoteGate` + `SlotRequests` + `TypedRpcTransport`).
  - Verified end-to-end pure C++ `HubSidecar -> Portal Typed RPC -> StandaloneWorker` over real Unix `socketpair()` + FF/libuv (`tests/standalone_worker.cpp`, `tests/hub_sidecar.cpp`), including idempotent replay, conflict rejection, output release, draining, binding mismatch, and fail-closed `WireDfa` rejection of malformed frames.
- **Pass 3 Verification (2026-12-07)**:
  - **Modern CTest + TLC (`build/modern`)**: **155 / 155 passed (100%)**.
  - **ASan + UBSan (`-fno-exceptions -UNDEBUG -fsanitize=address,undefined`)**: **6 / 6 passed** (`wire_dfa`, `standalone_worker`, `hub_sidecar`, `common_worker`, `hub_registry`, `typed_rpc_transport`), 0 errors, 0 leaks (cumulative **9 / 9** across all new native suites).
  - **Release Valgrind (`--leak-check=full --show-leak-kinds=definite,indirect`)**: `shell_wire_dfa_test` (0 allocs), `shell_standalone_worker_test`, `shell_hub_sidecar_test` **3 / 3 passed, 0 errors, 0 definite/indirect/possible lost bytes** (cumulative **9 / 9**).
  - **Worker Pytest**: **243 passed, 2 skipped, 0 failed**; **Pal Host spot-check (`test_host`, `test_bunshin`, `test_host_owners`, `test_remote_readiness`)**: **44 passed, 0 failed**.
  - **Formatting**: all modified/new C++ files formatted with `.clang-format.compact`.

### Fourth-pass verification closure: real-Engine StandaloneWorker (all 15 RPCs), `-fno-exceptions` Engine core, async libuv SnapshotStreamer, and fault-verified HubSidecar (2026-12-07)

- **Stage 1 + 3 — Real-Engine `StandaloneWorker` wired to all 15 `shell_service.def` Portal Typed RPC methods**:
  - Replaced the stub session map in `native/service/standalone_worker.hpp` with a real `std::unique_ptr<portal::pal_shell::Engine>` (reactor callbacks marshaled onto the FF/libuv loop via lock-free `uv_executor::dispatch`, deterministic shutdown order `engine_->try_close()` -> drain -> `channel_->stop()` + join).
  - Implemented all 15 `shell_service.def` methods end-to-end (`Observe`, `Query`, `DeliveryReceipt`, `ReleaseOutput`, `ReadSession`, `ReadEvents`, `Submit`, `Watch`, `Extend`, `Unwatch`, `Resize`, `WriteInput`, `Terminate`, `ReleaseSession`, `ReadOutput`) over `Channel` + `WireDfa` + `CommonWorker`.
  - Verified real OS execution in `tests/standalone_worker.cpp`: foreground stdout/stderr + non-zero exit code 7 + async `ReadOutput` (`uv_fs_read`) + `Query`/idempotent replay/conflict rejection + `ReleaseOutput`, `stdin` pipe (`cat`), background `sleep 30` with `Observe`/`DeliveryReceipt`/`Extend`/`Watch`/`Unwatch`/`ReadSession`/`Terminate`/`ReadEvents`/`ReleaseSession`/`ReleaseOutput`, interactive PTY `Resize` + `WriteInput`, `draining` rejection, and fail-closed `WireDfa` malformed frame rejection.
- **Stage 2 — Compiler-enforced `-fno-exceptions` POSIX Engine core**:
  - Guarded the 6 defensive `try`/`catch` wrappers in `runtime.cpp` with `#if defined(__cpp_exceptions)` (zero business `throw` statements on POSIX; `runtime_compat.cpp` remains the sole throwing compatibility layer for legacy Python API methods).
  - Added static library `pal-shell-engine-noexcept` (`runtime.cpp` + `process_posix.cpp` compiled with `-fno-exceptions`) and linked `shell_standalone_worker_test` and `shell_hub_sidecar_test` against it directly.
- **Stage 5 — True FF + libuv asynchronous `SnapshotStreamer` (zero `::pread`)**:
  - Replaced synchronous `::open`/`::pread`/`::close` in `native/service/snapshot_streamer.hpp` on POSIX with the formally verified FF + libuv `pal::shell::io::output_chunk_blueprint` (`uv_fs_open(O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK)` -> `uv_fs_fstat(S_ISREG)` -> `uv_fs_read` -> `uv_fs_close`), gaining symlink/FIFO rejection and adding a non-blocking `async_next_chunk(uv_loop_t*, uv_executor*, cb)` entry point.
  - Note: `snapshot_delivery.py` retains `asyncio.to_thread` solely to invoke Pal Core's synchronous `runtime.result_snapshots.capture_chunks(iterable)` disk-write/fsync/link protocol; all shell output file reads inside `_native_receipt_chunks` now execute via native FF + libuv `OutputChunkBlueprint`.
- **Stage 4 — Fault-verified `HubSidecar` (`native/service/hub_sidecar.hpp` + `tests/hub_sidecar.cpp`)**:
  - Added monotonic per-slot connection `generation`, `disconnect_target`, `reconnect_target` (epoch transition & stale epoch refusal), explicit `cancel_operation` (immediate `operation_canceled` + `RemoteGate` `unknown` outcome + zero-double-callback late-reply absorption), abrupt mid-flight disconnect -> `unknown` outcome verification, full RPC forwarding (`submit`, `query`, `observe`, `read_session`, `read_events`, `read_output`, `release_output`, `terminate`, `release_session`), and deterministic `close_all()` join against real-Engine `StandaloneWorker`.
- **Pass 4 Verification (2026-12-07, isolated dev worktree — NOT activated in production)**:
  - **Modern CTest + TLC (`build/modern`)**: **155 / 155 passed (100%)** (including `pal-shell-engine-noexcept`, `shell_standalone_worker`, `shell_hub_sidecar`, `shell_snapshot_streamer`, `shell_snapshot_stream_tlc`).
  - **ASan + UBSan (`-fno-exceptions -UNDEBUG -fsanitize=address,undefined`)**: compiled `runtime.cpp` + `process_posix.cpp` + `snapshot_streamer`, `standalone_worker`, `hub_sidecar` with `-fno-exceptions`: **3 / 3 passed, 0 errors, 0 leaks**.
  - **Release Valgrind (`--leak-check=full --show-leak-kinds=definite,indirect`)**: `shell_snapshot_streamer_test`, `shell_standalone_worker_test`, `shell_hub_sidecar_test` **3 / 3 passed, 0 errors, 0 definite/indirect/possible lost bytes**.
  - **Worker Pytest**: **243 passed, 2 skipped, 0 failed**.
  - **Full Pal Host Pytest (`tests/pal_host/`)**: **342 passed, 4 skipped (1 `sshd`, 3 optional `_pal_native_resident`), 0 failed**.
- **Honest remaining gaps (not claimed complete)**:
  - Production Python `RemoteHub`/`RemoteSlot` (`pal_shell_remote/`) and `python/pal_shell_worker/worker.py` still run the v3 JSON-over-`_pal_shell_rpc` production path until standalone binary rollout & v3 wire cutover are switched over.
  - `adapter.py` / `observation_owner.py` / `files.py` still retain asyncio `Future` bridges and host-side payload dicts where Pal host asyncio interfaces require them.
  - External gates unchanged: Windows/macOS/ARM physical device matrix (including Windows `process_windows.cpp` async notifications), cross-repo paired acceptance with `pal-native-core` after its active cutover branch completes, Jacquard upstream license clarification, and authorized production rollout/activation.

### Fifth-pass closure: mutual Ed25519 `Hello`/`Authenticate` handshake on `WireDfa` and standalone C++ `pal-shell-standalone-worker` binary (2026-12-07)

- **Cryptographic Mutual Auth Handshake (`native/contract/auth_wire.hpp`)**:
  - Added Portal Typed RPC connection-level handshake methods `Hello` (`0x201`) and `Authenticate` (`0x202`) (keeping `shell_service.def`'s 15 ordinary process methods untouched).
  - Implemented wire-identical canonical auth payload `["pal-shell-auth-v1","<nonce>","<worker_id>","<epoch>","<client_id>"]` (matching `python/pal_shell_worker/protocol.py::auth_message`), OpenSSL 3.5 Ed25519 keygen/sign/verify (`-fno-exceptions`, RAII `unique_ptr`), and owner-private `0600` non-symlink key file loading (`lstat` + `O_NOFOLLOW` + `fstat`).
  - Wired `StandaloneWorker` (`WireDfa`: `AwaitHello -> AwaitAuth -> Multiplexed / Rejected`) with deferred inline reply/stop flush for frames arriving during `Channel` construction, and wired `HubSidecar::authenticate_target` + `connect_unix_socket`.
- **Standalone C++ Worker Binary (`standalone_worker_main.cpp` -> `pal-shell-standalone-worker`)**:
  - Built standalone `-fno-exceptions` executable linked against `pal-shell-engine-noexcept`, `uv_a`, and `OpenSSL::Crypto`, creating `0600` Unix domain sockets (`umask(0077)` + `chmod(0600)`), accepting concurrent authenticated clients on libuv, and performing clean `SIGINT`/`SIGTERM` graceful drain & join.
  - Verified across two real OS processes in `tests/standalone_cross_process.cpp`: `0600` key & socket permission enforcement, unauthenticated pre-auth `Submit` fail-closed rejection by `WireDfa`, forged Ed25519 signature rejection (`auth_failed`), full mutual Ed25519 auth -> real command (`exit 3`) -> async `ReadOutput` -> `ReleaseOutput`, and clean `SIGTERM` exit `0`.
- **Pass 5 Verification (2026-12-07, isolated dev worktree — NOT activated in production)**:
  - **Modern CTest + TLC (`build/modern`)**: **156 / 156 passed (100%)**.
  - **Cross-Process ASan + UBSan (`-fno-exceptions -UNDEBUG -fsanitize=address,undefined`)**: both `pal-shell-standalone-worker` (child process) and `HubSidecar` client (parent process) **PASSED, 0 errors, 0 leaks**.
  - **Release Valgrind (`--leak-check=full --show-leak-kinds=definite,indirect`)**: `shell_standalone_cross_process_test` **PASSED (8,397 allocs, 8,395 frees, 0 errors, 0 definite/indirect/possible lost)**.
  - **Static Audit**: **124 production C++ files -> 0** `shared_ptr` / `make_shared` / `weak_ptr` / `std::mutex` / `condition_variable` / `std::promise` / `std::future`; formatted with `.clang-format.compact`.


### Matched native endpoint integration in progress (2026-12-07)

User resumed Phase 6 work and removed the mixed-version compatibility requirement.
This work is in the existing isolated development worktree; no activation, rollout,
push, or OS authorization change has occurred. Earlier 156/156 results predate
these edits and must not be presented as verification of this current source.

- Replaced application-owned request Futures in the local adapter, remote worker,
  transport, approval and role observation presentation with a GC-visible native
  Jacquard retained result and an OS notification descriptor. A cancelled wait
  preserves the producer's result; focused cancellation/GC/bridge checks passed
  (`retained-reply-boundaries-focused.log`: 74 passed, 1 skipped; actual local host
  execution `retained-reply-host-focused.log`: 19 passed).
- Found and fixed a real standalone lifetime gap: the old binary created a fresh
  Engine/journal for each accepted connection. A Worker now owns the single Engine,
  journal, epoch, outputs and events across authenticated peers, with per-peer
  generated WireDfa and native correlation stamps. Cross-process reconnect retains
  the original query/output (`worker-reconnect-focused.log`).
- Added the installed `_pal_shell_service` Portal FFI endpoint. Production
  `pal_shell_worker.client.Connection` and `Worker.start` now use its FF/libuv/Lease
  Peer/Server, rather than the former JSON-over-string-RPC connection path. Ordinary
  requests use `shell_service.def` typed records and execute in the C++ Worker.
  Metadata, shared Pal file adapters and protected helpers use a fixed authenticated
  cold boundary. The old client exists only in the explicit test oracle directory.
- Added exact submit/control fingerprints, immutable control receipts, signed
  native output tokens/proofs, actual session/output identities, timing/observation
  metadata and bounded output reads. Query/event waits reuse the existing generated
  HostRecovery Park/Notify/Join FF awaitable with an optional native deadline; there
  is no Python retry/sleep loop or separately handwritten timer state machine.
- Unified file/helper and ordinary operation admission under the same native
  OperationIndex through owning Portal values. Protected output reservations now
  share the C++ budget. The protected compatibility Runtime is lazy and ordinary
  commands do not construct its second Engine. File/helper callbacks quiesce while
  the shared index is still alive, before native endpoint destruction.
- A real client/Worker smoke check completed authentication, metadata, an actual
  command (exit 3), binary output reading and release. Focused production network
  checks passed (`portal-network-focused.log`: 5 passed); selected file worker checks
  passed (`portal-file-focused.log`: 4 passed). The host's published file tools pass
  via native ordinary/file authority lookup. These are incremental results, not
  final combined acceptance.
- Still in progress: remaining native/public projection differences, migration of
  tests that inspect former Python internals, packaging verification for the new
  DSO, focused native sanitizer/formal verification after these edits, and the one
  final combined acceptance run. Role transport/reference branches and declared
  platform profiles still require audit. Do not mark Phase 6 complete yet.


### Phase 6 matched Linux acceptance and ownership closure (2026-12-07)

This section supersedes the earlier progress counts for the matched Linux
implementation. It does not turn earlier source snapshots into current evidence.
The final combined run is recorded below when complete.

- Ordinary execution now enters `_pal_shell_service`'s owning Portal records and
  one C++ Worker/Engine across authenticated connections. Reconnection keeps the
  original operation journal, snapshots, outputs, quota and event cursor. Submit
  and control replay bind the entire typed request, including timing and stdin
  presence. Cached refusals cannot become executable after capacity returns.
- Client requests each use an actual FF cancellation control and the existing
  Jacquard HostRecovery InFlight/Draining/Join relation. Cancellation abandons one
  presentation without closing unrelated calls. The native request keeps one of
  32 bounded slots until its response or physical disconnect joins it. Closing
  the connection joins all accepted FF callbacks before releasing its resources.
- The matched wire is protocol 4. A previous Hello is rejected before ordinary
  dispatch. Protected helpers use a distinct, single-use Portal grant method;
  signature, exact approval, epoch, expiry and consumed-grant checks stay in the
  protected authority. The new GrantPending topology is generated from Jacquard;
  its generated relation, guarded safe case and monotonic-ID mutant pass TLC.
  This is client Ed25519 authentication over the existing private Unix/SSH
  boundary, **not a new claim of mutually signed server authentication**.
- Both resident and Bunshin now use the same native observation/session/pending
  owners, FF recovery waits, output-cache owner and streaming implementation.
  Bunshin loads these from `_pal_shell_local`, which contains no remote registry,
  credentials, privileged route, Engine or OpenSSL dependency. The real bwrap
  negative-import test continues to exclude the remote SDK/host/service images.
- Production Python no longer explicitly creates application Futures or asyncio
  queues. Its retained reply bridge uses a GC-visible native result and an OS
  wake descriptor. Python keeps owning DTO/task/callback associations and the
  necessary configuration, human approval, protected-helper and Pal delivery
  adapters. Legacy request clients are test-only oracles. The old mutex/CV
  Engine/writer branches remain behind the explicit legacy build profile.
- The Pal file engine remains a single exported implementation. Pal's exporter
  now includes its extracted `file_edit_contracts` values, and its two changed
  Python adapters are regenerated into the Worker. Source-hash conformance passes;
  no Shell-specific file authorization implementation was introduced.

Paired acceptance is fixed to Pal Python revision
`6ba41909` and the independently built native image in
`build/phase6-paired-core`. The adjacent Pal working branch continued changing
its manifest ABI during this run; it is deliberately not used as a moving
acceptance input. That native build uses the existing Pal Portal checkout at
revision `7ae55b01` plus its Python bool-converter changes; the two exact header
hashes are in `build/phase6-final-artifacts/provenance.json`. Shell's infrastructure
continues to use its checksum-pinned build roots and explicit bool ABI converters.
This is a matched new-plugin/new-kernel pair, not a mixed-version compatibility
claim. All artifacts are private staging outputs; no activation, deployment,
privileged installation or push has been performed.

Focused evidence after the final ownership changes:

- `phase6-role-output-focused.log`: 108 passed, including native Bunshin ledger,
  session/pending ownership, real sandbox isolation, output cleanup and production
  delivery boundaries.
- `phase6-installed-wheel-focused.log`: 55 passed / 1 opt-in idle test skipped,
  using only the installed wheel for Worker, native reply, request oracle,
  transport and file-worker imports.
- `phase6-final-paired-artifact-host.log`: 7 passed, including real NativeCoreHost
  loading the actual assembled `.palpkg`, file authority independence in both DSO
  import orders, and dependency boundaries.
- `phase6-final-rpc-receipts-focused.log`: 111 passed / 1 skipped. Its remaining
  failure was the test helper import under pytest importlib mode; with the helper
  directory supplied, `phase6-final-delivery-ack-focused.log` passes the original
  channel/ACK-only retry case without changing its assertions.
- The first complete CTest run was 155/156. Its packaging fixture lacked the new
  service/local images; the corrected fixture passes in
  `phase6-package-contract-focused.log`. The added native Portal endpoint test
  also passes, covering old-protocol rejection, independent FF cancellation,
  retained capacity, late return and shutdown join.
- Native endpoint ASan/UBSan and unsuppressed Valgrind are clean in
  `phase6-portal-asan-focused.log` and `phase6-portal-valgrind.log`. The standalone
  Worker/reconnect/typed-transport sanitizer cases pass separately. Models and
  production use the same generated topology; these are bounded-model results,
  not a proof of every runtime guard or OS behavior.

The wheel and `.palpkg` hashes, paired native images, platform and exact
infrastructure inputs are recorded in `build/phase6-final-artifacts/provenance.json`.
The assembled package is `build/phase6-final-artifacts/plugin-remote-0.9.2.palpkg`;
the wheel is `build/phase6-artifacts/pal_shell_native-0.9.2-cp313-cp313-linux_x86_64.whl`.

Performance evidence uses `benchmarks/portal_phase6.py`, the frozen `710cd25`
Worker and its pre-migration native artifacts as the offline baseline, 150 rounds,
three alternating samples. Medians of the three samples on this Linux host:

| Same-process Worker + client workload | Prior mixed owner | Native Worker owner |
| --- | ---: | ---: |
| CPU seconds for the workload | 0.5258 | 0.3596 |
| Journal query p50 / p95 (ms) | 0.0720 / 0.0967 | 0.0653 / 0.0902 |
| Eight concurrent queries p50 / p95 (ms) | 0.3582 / 0.6426 | 0.2399 / 0.2942 |
| Submit + read both streams + release p50 / p95 (ms) | 6.6086 / 7.6857 | 6.3525 / 7.1187 |
| Light-workload peak RSS (KiB) | 37,692 | 41,156 |

The native path needs 1,054 public RPC calls versus 1,204 for the same workload,
primarily because confirmed initial submit receipts avoid an extra query. This
is part of the measured API flow, not evidence that every individual crossing is
cheaper. A separate instrumented 32-round Python tracemalloc sample has a higher
peak in the new process (1,812,935 versus 1,405,405 bytes); it does not count native
heap allocations. The Engine-only benchmark remains close and is slightly slower
in this sample. No blanket speedup or memory-reduction claim is made, and these
local samples do not replace a dedicated release performance campaign.

Platform scope remains explicit: Linux x86_64 / CPython 3.13 is exercised here;
macOS, ARM and other supported Python ABIs have not been physically validated in
this run. The previous experimental Windows worker has not acquired the new
Portal/uv notification adapter; retaining it in this migration requires additional
implementation and Windows validation. The user has been asked whether this
prototype is part of this pass. Do not call the Windows path complete, or infer
permission to remove it, from the Linux results. Phase 7 activation/rollout remains
separate and requires its original authorization and release gates.


Final installed-artifact combined run:
`phase6-final-combined.log` / `phase6-final-combined.xml`: **597 passed, 4 skipped**
in 299.14 seconds. This run used only the installed final wheel for native/Worker
imports, the real assembled `.palpkg`, the fixed Pal Python snapshot and the
matching independently built Core image. It includes the Bunshin, lifecycle,
file, remote, authorization-negative and delivery regressions together.
The skips were the Windows collection on Linux, isolated SSH (sshd unavailable),
the opt-in 95-second idle test, and Telegram provider source absent from the
initial paired snapshot. The provider fixture is restored from the same exact
Pal revision and checked separately below; no live messaging is used.
This is the final combined run after the focused fixes, not a summation of
unrelated green counts. `git diff --check` and both generated bridge/file export
consistency checks pass. The first full CTest run plus its corrected packaging
case and the new endpoint case cover all 157 current CTest entries; no repeated
full native/formal run was used for unchanged models.

`phase6-final-telegram.log` / `phase6-final-telegram.xml`: **1 passed** after
restoring `providers/telegram` from the same `6ba41909` snapshot. The callback test
uses a fake token and mocked transport, with no external messages. The remaining
three skips are explicit Windows-on-Linux, unavailable isolated SSH tools and the
opt-in long idle test. No existing approval assertion was weakened.


### Existing live Python-kernel compatibility audit (2026-12-07)

The running service is PID 1514830 with an explicit `--python-core` flag,
`/usr/bin/python3` (3.13.5), and source/native paths from the immutable trial
snapshot `4f34d23877c33e9eed7f8a9e4fb4a38625208104`. Its working directory points
at a different Pal checkout; that checkout's HEAD was not used as evidence of
loaded code. The installed remote plugin remains 0.9.1 with archive SHA-256
`944576df5ee62a110aa409c4685ce32f2fe0ffc9267a4dc512e1b8705924eb66`.

The new 0.9.2 package is compatible with that existing **Python PalCore mode**:

- The real verification hook passes against that snapshot, reporting local
  protocol 1 and remote protocol 4.
- The same system interpreter and source paths, with the new wheel staged
  separately, pass 40 production/lifecycle tests and another 23 Bunshin,
  approval, file-tool and stdin boundary tests, without skips or failures.
- The actual assembled `.palpkg` installs and attaches in a fresh temporary
  runtime using `compose_runtime(native_core=False)`. Foreground execution,
  background session/read and normal signal-driven application shutdown pass.
  All 49 audited Python payload files match the sources tested above.
- Evidence: `build/modern/live-python-core-compatibility.{log,json}`,
  `live-python-core-boundaries.{log,json}` and
  `live-python-core-package-final.{log,json}`. The initial ad-hoc smoke used task
  cancellation for exit; this older Pal app waits inside its wake/stop cleanup
  under that harness. Repeating with its normal SIGTERM shutdown contract passes;
  no production workaround or Pal source patch was applied.

This audit did not restart the live service, install/reload its plugin, or alter
its runtime configuration. A diagnostic dump from the isolated first smoke was
appended to the shared default `/tmp/pal/pal-debug.log`; subsequent smoke logging
uses a private audit directory. The live PID and installed 0.9.1 archive identity
were rechecked afterward. Native-core mode on this old snapshot is not implied by
these Python-mode results. Remote workers still need the matched protocol-4
version; this audit does not claim compatibility with old protocol-3 workers and
does not probe or upgrade the user's configured remote machines.

### Module split and pre-push review (2026-12-08)

On `migration/native-shell-phase6`, the changes after `9d841e4` separate
implementation responsibilities while preserving public entry points and wire
versions:

- Engine implementation declarations move to `native/engine/engine_impl.hpp`;
  reactor/ingress/shutdown and session IO/timers/process completion move to
  separate translation units. Both normal and exception-disabled CMake targets
  compile the new sources.
- Worker connection/framing/authentication state moves to `standalone/peer_table.hpp`;
  parked FF recovery waits move to `standalone/read_waiter.hpp`; shared records
  move to `standalone/types.hpp`. Worker shutdown still physically joins Engine,
  channels and read waits before their callback targets retire.
- Python separates the shell owner, router IO, observation acknowledgement and
  model-context projection into dedicated modules. Existing runtime/observation
  imports remain available. The moved projection has the same AST after the
  receiver parameter rename; the router mixin explicitly preserves superclass
  output-release dispatch.

Pre-push validation uses current compiled modules and the fixed paired Pal
source/native snapshot described above. Native focused tests pass **13/13**,
including exit races, physical join, output release, ingress, typed transport,
retention, streaming, Worker, endpoint and cross-process behavior. The matching
ASan/UBSan build passes **6/6** focused tests. No further full native/formal run
was needed after the existing **157/157** run for these sources.

Actual temporary plugin-package loading in NativeCoreHost, import boundaries,
compatibility exports and remote readiness pass **12 tests**; evidence is
`build/modern/prepush-modular-package.{log,xml}`. This package is assembled from
the current plugin source and current compiled native artifacts, without
installing or activating it in the live runtime. It is not a newly published
release wheel. The broader focused Python regression run passes **169 tests**
with **1 skip**, covering production host behavior, observations, Bunshin,
package lifecycle, session contexts, output cleanup, remote routing, passive
projection and the Portal service. The skip is isolated SSH integration because
sshd is unavailable. Evidence: `build/modern/prepush-modular-focused.{log,xml}`.

The older **597 passed / 4 skipped** installed-wheel combination is historical
acceptance for the prior artifacts, not a claimed rerun for this split. The
generated Python bridge and shared file-engine export consistency checks pass.
`LoopRef` intrusive lifetime retention and required callback routing pointers
remain; this split does not claim their removal. Existing Windows/other-platform
gaps and Phase 7 cleanup/activation remain open.
