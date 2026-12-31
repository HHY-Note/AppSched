# AppSched 双类 CPU 调度模块设计与实现

[项目概览](../README.md) · [线程分类](classifier_readme.md) · [性能采集](collector_readme.md) · [调度配置](../config/scheduler.yaml)

`scheduler` 根据分类器写入的线程类别，决定线程在哪个 CPU 上排队、何时获得 CPU、一次可以运行多久。目标是缩短在线请求的就绪等待，同时让分析作业和数据库内部工作持续推进。

调度模块沿用 `MySQL_sched_opt` 的每核双队列、加权运行时间、条件抢占、响应型续跑限制和 BATCH 运行额度。原项目按线程名匹配规则，AppSched 直接使用分类器的 `thread_map`。加载器改用 C++17 和 libbpf，队列长度由内核提供，运行时间按内核为线程累计的执行时间结算。

**使用范围**　当前版本在 Linux 6.18.15 x86-64 上验证，采用 sched_ext 全量接管模式。即使只配置一个 MySQL 实例，系统中其他受 sched_ext 管理的线程也会参与调度。建议在专用实验机或虚拟机中运行。

## 1. 文件与职责

```text
AppSched/
├── common/
│   ├── mysql_context.bpf.h             # 分类器、采集器和调度器共用的 context_map 声明
│   ├── task.h                          # 线程表的值、应用标识和三个通用类别
│   └── thread_map.bpf.h                # 分类器和调度器共用的线程表声明
├── config/
│   ├── mysql_classifier.yaml           # 实例 PID 文件、bpffs 路径和分类规则
│   └── scheduler.yaml                  # 要读取的分类配置、两类权重及时间参数
├── scheduler/
│   ├── scheduler.cpp                   # 定位共享表，加载、挂载、等待退出和汇总统计
│   ├── policy.cpp                      # 读取固定参数，转换时间单位，写入 BPF 只读区
│   ├── scheduler.h                     # 内核态和用户态共享的策略及统计结构
│   └── bpf/
│       ├── sched_main.bpf.c            # 调度器入口，注册回调，处理运行状态变化
│       ├── scx.bpf.h                   # 当前版本使用的 sched_ext 类型、常量和内核函数
│       ├── sched_state.bpf.h           # 调度状态、Map、分类转换和队列编号
│       ├── runtime.bpf.h               # 结算 CPU 时间，调整排序位置和 BATCH 额度
│       ├── class_policy.bpf.h          # 选择类别，判断是否抢占，限制时间片
│       ├── cpu_queue.bpf.h             # 选核、直接派发、按类别入队
│       └── dispatch.bpf.h              # 比较队首、续跑、本地派发和跨核取任务
└── CMakeLists.txt                      # 编译 eBPF，生成 Skeleton，构建 C++ 加载器
```

所有 `.bpf.h` 文件由 `sched_main.bpf.c` 引入，编译成一个 eBPF 对象。内核在选核、入队、派发等时机调用不同的函数。用户态加载器不逐次参与调度，也没有单独管理每个队列的工作线程。

## 2. 调度器如何取得线程类别

### 2.1 两个程序访问同一张表

分类器创建一个最多登记 16384 个线程的哈希表。键是 32 位 Linux TID，值是 `appsched_thread_info`，包含 `app_id` 和 `task_class`。分类器负责登记、更新和删除。调度器只查询 `task_class`，不修改表项。

以 PID 为 1234 的 MySQL 实例为例，默认共享路径为 `/sys/fs/bpf/appsched-1234/thread_map`。PID 用于找到实例的表，表内使用目标线程的 TID 查找分类。唤醒一个线程时，执行回调的可能是另一个线程，因此 `task_source(p)` 使用参数 `p->pid`。

两个程序包含同一份头文件，只能保证表的定义相同。要让调度器读到分类器实时写入的数据，加载器还要在加载前通过 `bpf_map__reuse_fd()` 绑定分类器已经创建的内核对象。调度算法只用 `thread_map` 查询线程类别。只有同时采集请求和调度动作时，调度器才额外绑定 `context_map`，以 TID 取得当前请求键 `(tid, request_id, work_id)`。调度器始终不访问 `request_map`。

### 2.2 三种分类，两种调度方式，四种统计来源

| 分类器给出的值 | 按默认规则对应的线程 | 调度类别 | 退出时的统计名称 |
| --- | --- | --- | --- |
| `TASK_LATENCY` | 主监听线程、尚未识别业务的连接工作线程、执行 OLTP 的线程、四个 Redo 写入及通知线程 | LATENCY | `LATENCY` |
| `TASK_THROUGHPUT` | 已识别的报表专用连接、执行 OLAP 的混用连接 | BATCH | `THROUGHPUT` |
| `TASK_DEFAULT` | 检查点、其他日志工作、数据页刷新、清理、普通 I/O 和未识别角色 | BATCH | `DEFAULT` |
| 无表项或类别无法识别 | 其他进程、未登记线程和由 sched_ext 接管的普通内核线程 | BATCH | `OTHER` |

`sched_class()` 只把 `TASK_LATENCY` 映射为 `CLASS_LATENCY`，其他来源映射为 `CLASS_BATCH`。LATENCY 内部共享响应型调度额度，BATCH 内部也按类别共享额度。分类器中的 `ACCEPTOR`、`CONNECTION` 和 `REDO` 都可单独配置，不增加调度队列。

主监听线程分配连接时，新建工作线程在首次运行前登记为 LATENCY。专用报表连接读到首条 OLAP 标签后切换为 THROUGHPUT，等待下一条 SQL 时保留该类别，因此下次唤醒便可按 BATCH 调度。专用在线连接保持 LATENCY。若混用连接，则关闭分类器的 `dedicated_connections`，让每条命令返回时恢复连接默认类别。

### 2.3 类别变化何时生效

- **唤醒与入队。** `sched_select_cpu()` 和 `sched_enqueue()` 分别读取当前分类，入队使用内核最终选定的 CPU。
- **排队期间。** 写入 Map 不会触发调度回调，也不会把已经排队的线程自动移到另一条队列。`sched_running()` 在开始执行时重新取值，按最新类别设置运行额度。
- **正在运行。** `sched_tick()` 发现来源改变时，先按旧来源结算，再记录新来源。跨类别时重设类内排序位置和运行额度。`DEFAULT` 与 `THROUGHPUT` 之间切换仍属于 BATCH，继续使用原有的排序和剩余额度。
- **时间片耗尽。** `sched_dispatch()` 在允许原线程续跑前再次检查分类。来源已变化时，跳过沿用旧类别直接续跑的分支。

MySQL 连接线程先被唤醒并取得 CPU，进入 `dispatch_command()` 后分类器才读到这条命令的标签。首次识别前及混用连接等待新命令时使用默认类别，专用连接可以沿用上一次识别的业务类别。在一条 SQL 执行期间，调度器可能多次读取业务类别，也可能遇到整条 SQL 在两次回调之间执行完毕的情况。因此，采集到的请求数不能用来推断优先调度实际发生了多少次。

## 3. 用户态启动与退出

### 3.1 启动顺序

[scheduler.cpp](../scheduler/scheduler.cpp) 中的 `main()` 按以下顺序完成加载。

1. 读取调度配置。[policy.cpp](../scheduler/policy.cpp) 中的 `read_policy()` 分别解析 `latency`、`batch` 和 `balance`，通过 `ns()` 将微秒换算为纳秒。
2. `thread_map_path()` 按 `classifier.config` 找到分类器配置，再读取 `classifier.module` 指定的配置段。使用其中的 `pid_file` 和 `bpffs_root` 组成共享路径，避免在两处维护同一个实例的配置。
3. `libbpf_num_possible_cpus()` 取得系统可能使用的 CPU 数量。加载器阻塞 `SIGINT` 和 `SIGTERM`，随后调用 `sched_main_bpf__open()` 打开编译时生成的 Skeleton。
4. `thread_map_id()` 打开已固定的线程表，取得 Map ID，复用文件描述符，并核对表类型及键值大小。分类器没有准备好时，启动会报错，避免在空表上接管整机。
5. `apply_policy()` 写入只读参数，扫描数量最多为 CPU 数减一。加载器设置 `cpu_ctxs` 的容量，再调用 `sched_main_bpf__load()`，由内核验证 eBPF 程序。
6. `init_cpus()` 借助 `cpu_property()` 读取每个 CPU 的相对算力、缓存编号和 NUMA 节点。最大算力归一化为 1024。缺少拓扑信息时，以相同的默认算力、各自的 CPU 编号和节点 0 初始化。
7. `bpf_map__attach_struct_ops()` 注册名为 `appsched` 的调度器。加载器持有返回的链接，输出可能的 CPU 数量和共享表的 Map ID，随后进入 `wait_for_exit()`。

### 3.2 退出和重启

`wait_for_exit()` 等待停止信号，每秒检查一次内核退出信息和共享表的 Map ID。这个周期仅用于检查运行状态。用户态不会按秒调整权重。

收到中断或终止信号后，加载器先释放调度链接，再由 `print_stats()` 汇总各 CPU 的数据。分类器删除或替换共享表时，调度器报错退出并释放链接。重新启动分类器后，应等新表就绪再启动调度器。若分类器异常停止但原表仍固定在原路径，仅检查 Map ID 无法识别数据是否仍在更新。

## 4. 内核保存的状态

| 对象 | 保存位置 | 主要用途 |
| --- | --- | --- |
| `thread_map` | 分类器共享的 HASH | 按 TID 读取当前应用分类 |
| `task_storage` | BPF 线程本地存储 | 每个线程的排序键、已结算时间、就绪起点、运行额度和上次运行位置 |
| `cpu_ctxs` | 以 CPU 编号索引的 ARRAY | CPU 拓扑、两类虚拟时间、当前运行类别、BATCH 已获服务时间和跨核扫描位置 |
| `sched_stats` | 只有一个键的 PERCPU_ARRAY | 每个 CPU 独立累计四种来源的时间和调度动作，退出时求和 |
| `policy` 和 `cpu_count` | BPF 只读数据区 | 本轮固定策略和 CPU 数量 |
| `exit_reason` 和 `exit_message` | BPF 全局可写数据区 | 将内核退出信息交给用户态 |

`sched_init()` 为每个可能的 CPU 创建两个自定义调度队列（DSQ）。`dsq_id()` 用 `2^32 + 2 × CPU 编号 + 类别编号` 生成队列编号，LATENCY 和 BATCH 的内部编号分别是 0 和 1。`queued()` 直接向内核查询队列中等待的线程数，运行中的线程另外计算。

`sched_init_task()` 在线程加入调度器时分配 `task_storage`，`sched_enable()` 初始化线程的历史状态。内核在线程销毁时回收该存储。`task_state()`、`cpu_state()` 和 `stats()` 分别访问线程状态、指定 CPU 的状态和执行回调的 CPU 上的统计区。

## 5. 从线程就绪到获得 CPU

### 5.1 唤醒与选核

[sched_main.bpf.c](../scheduler/bpf/sched_main.bpf.c) 中的 `sched_runnable()` 记录就绪起点。线程从睡眠中被唤醒时，清零响应型线程本轮已用的连续运行时间。因时间片到期重新排队时，这项记录保留。

[cpu_queue.bpf.h](../scheduler/bpf/cpu_queue.bpf.h) 中的 `sched_select_cpu()` 先调用 `scx_bpf_select_cpu_dfl()`，由内核根据亲和性和之前的运行位置推荐一个 CPU。

- 响应型线程选到空闲 CPU 时，`empty_cpu()` 检查该 CPU 的两个自定义队列和内核本地队列。三个队列都为空时，可以直接插入本地队列，跳过 `sched_enqueue()`。
- BATCH 线程选到空闲 CPU 时直接采用推荐位置。若 CPU 忙，且线程最近没有迁移，`batch_pick_cpu()` 在允许使用的在线 CPU 中比较有限个候选。

`cpu_load()` 先用两个队列的线程数和各自基础时间片估算工作量，把当前正在执行的线程也计入，再按 CPU 相对算力折算。`migration_cost()` 根据两个 CPU 是否共享末级缓存、是否位于同一个 NUMA 节点估算迁移代价。只有候选 CPU 的负载估计加上迁移代价低于当前选择时才更换位置。这是选核时使用的估计值，与采集器测得的实际等待时间分开。

### 5.2 入队与抢占

`sched_enqueue()` 取得目标 CPU 和线程当前类别，调用 `rebase_vruntime()` 确定线程在新队列中的排序位置。通常通过 `scx_bpf_dsq_insert_vtime()` 插入该 CPU 对应的自定义队列。若内核标记它为本核最后一个可运行线程（`SCX_ENQ_LAST`），直接放入本地队列。调度状态不可用时，由内核全局队列接收该线程。

普通入队后，`arbitrate_cpu()` 同时考虑当前线程、已经等待的线程和刚提交的线程。新插入的线程可能还没有出现在内核报告的队列长度中，因此需要单独把它纳入比较。

1. `decide_class()` 判断当前应该优先运行哪一类，以及下次需要重新比较的时间。
2. 如果当前 BATCH 仍有运行额度，再比较当前线程和同类候选的排序键。当前线程的虚拟时间超过最小候选值与让行粒度之和时，按当前线程本次已运行的时间计算剩余保护。吞吐型线程可以立即让行，普通和未登记线程保留尚未用完的保护时间。
3. 类别预算和同类让行限制同时生效时取较小值。若剩余额度大于零且短于当前时间片，缩短时间片。
4. 需要立即让行时，调用 `scx_bpf_kick_cpu(..., SCX_KICK_PREEMPT)` 请求内核重新调度。最终运行哪个线程由后续派发决定。

因此，在线请求就绪时可能直接得到空闲 CPU，也可能只缩短当前线程的剩余时间片。即使是响应型线程，也不会在每次唤醒时都抢占正在运行的线程。

入队仲裁完成后，调度器再决定是否额外通知空闲 CPU。普通唤醒带有 `SCX_ENQ_WAKEUP` 标记。如果入队回调就在目标 CPU 上执行，内核随后会检查是否需要重新调度，AppSched 省去这一次 `SCX_KICK_IDLE`。跨核唤醒和其他入队沿用原有条件，只有缺少 `SCX_ENQ_CPU_SELECTED` 标记且目标线程没有运行时才发送空闲通知。前面已经发出的 `SCX_KICK_PREEMPT` 不受影响。

### 5.3 本地派发、原线程续跑和跨核取任务

[dispatch.bpf.h](../scheduler/bpf/dispatch.bpf.h) 中的 `sched_dispatch()` 在 CPU 需要选择下一个线程时执行。原线程可能仍然就绪，但尚未重新入队。此时先调用 `charge_runtime()` 结算它已用的时间，再让它与两条队列里的线程共同参与比较。

- **原线程可续跑。** 原线程所在类别胜出、来源没有变化时，`try_keep_running()` 检查同类队首和本轮额度。`head_vruntime()` 通过内核迭代器读取队首排序键。允许续跑时，直接更新原线程的 `scx.slice`。
- **需要换线程。** 通过 `scx_bpf_dsq_move_to_local()` 将优先类别中的可运行线程移到内核本地队列。若没有可取的线程，再尝试另一类。最终由内核从本地队列选择线程执行。
- **本核没有工作。** 若没有可以继续运行的原线程，并且开启了扫描，`steal_task()` 按类别检查其他 CPU。先从预计排队量较大且值得迁移的队列取任务，取不到再尝试另一类。每轮改变扫描起点，实际移动仍受 CPU 亲和性等内核约束。

### 5.4 运行、切出和睡眠

`sched_running()` 在真正上 CPU 时结算本轮就绪等待，记录实际运行位置、线程来源和累计执行时间。CPU 的 `running_source` 保存本段运行时采用的来源，`running_class()` 据此区分 LATENCY、BATCH 和空闲状态。若与上次执行位置不同，更新迁移时间和迁移次数。`start_slice()` 根据当前类别、线程额度和仍在等待的竞争者设置时间片。

`sched_tick()` 发现来源改变时先结算旧段，再更新 `running_source`。即使两个来源都属于 BATCH，运行保护也会按新来源判断。

`sched_stopping()` 在线程切出时结算运行时间，并将 CPU 的来源清为 `SOURCE_NR`。线程仍可运行时，从此刻记录下一轮就绪等待。线程因睡眠离开运行队列时，`sched_quiescent()` 根据 `SCX_DEQ_SLEEP` 保存响应型线程的相对排序位置，或重置 BATCH 的连续运行额度。暂时离队或迁移不按睡眠处理。

这些回调由内核根据实际事件触发。空闲直派会跳过普通入队，原线程续跑也可能没有一次完整的切出和切入。内核侧的调用顺序可对照 [Linux 6.18 的 `balance_one()`、`set_next_task_scx()` 和 `put_prev_task_scx()`](https://github.com/torvalds/linux/blob/v6.18/kernel/sched/ext.c#L1900-L2212)。

## 6. 两类线程怎样分配 CPU 时间

### 6.1 先比较类别，再比较同类线程

[runtime.bpf.h](../scheduler/bpf/runtime.bpf.h) 中的 `charge_runtime()` 读取 `p->se.sum_exec_runtime`，减去上次结算时保存的 `exec_start`。差值就是本次新增的 CPU 运行时间。结算后立即更新起点，避免派发时已经计过的时间在切出时被重复计入。

同一段运行时间有两种用途。

| 比较范围 | 使用的权重 | 计算方法 |
| --- | --- | --- |
| 同一个 CPU 上的两个类别 | 配置中的类别权重 | 类别虚拟时间增加量 = 实际运行时间 × 100 ÷ 类别权重 |
| 同一个队列中的线程 | 内核提供的 `p->scx.weight` | 线程排序键增加量 = 实际运行时间 × 100 ÷ 线程权重 |

默认 LATENCY 权重为 200，BATCH 为 100。两类各实际执行 1 ms 后，LATENCY 的虚拟时间增加 0.5 ms，BATCH 增加 1 ms。因此，在其他条件相同时，响应型可以获得较多的运行机会。权重在每个 CPU 上分别参与比较，既不指定两类请求的数量比例，也不保证整机 CPU 时间严格按 2∶1 划分。

`advance_task_vtime()` 维护类内队列的时间基准。新线程以该基准为起点。换核时，`rebase_vruntime()` 根据线程在原队列中的位置对齐到新队列。

`activate_class()` 处理整个类别重新参与本核竞争的情况。响应型最多保留两个基础时间片折算出的虚拟时间优势。BATCH 还要与 `latency.max_debt_us` 取较小值。这样，BATCH 空闲期间积累的优势不会单独触发响应型超出预算的判定。两类持续竞争时仍按实际运行时间与权重结算。

### 6.2 类别预算与最短运行保护

[class_policy.bpf.h](../scheduler/bpf/class_policy.bpf.h) 中的 `decide_class()` 返回优先类别和本轮可运行额度。记响应型和 BATCH 已累计的虚拟时间分别为 `VL` 和 `VB`，最大允许领先量为 `D`。

1. 只有一类可运行时，直接选择该类，不额外限制类别额度。该类内部仍按线程时间片轮转。
2. 两类都有候选且 `VL > VB + D` 时，优先选择 BATCH。把超出的虚拟时间按 BATCH 权重换算为本轮实际运行额度。
3. 当 `VL ≤ VB + D` 且当前运行的是 BATCH 时，`batch_protection()` 读取当前来源。吞吐型的额外保护为零。普通和未登记线程采用 `min_run_us`，若本核自上次响应型运行后累计给 BATCH 的时间还不足这个值，BATCH 可以先补足差额。
4. 其他情况下优先选择 LATENCY。按剩余的虚拟时间差和响应型权重计算运行额度。代码在相等边界上保留一个虚拟纳秒，并向上取整，避免给胜出类别分配零时间。

例如，某个 CPU 上 `VL = 5.5 ms`，`VB = 4 ms`，`D = 1 ms`。响应型比允许值多用 0.5 ms 虚拟时间。按默认 BATCH 权重 100，下一轮优先给 BATCH 约 0.5 ms，再根据实际运行情况比较。若 BATCH 主动阻塞且没有同类候选，LATENCY 可以继续运行。

入队时正在执行的线程可能尚未切出，`arbitrate_cpu()` 会用当前时刻与运行起点之差估算这段用量。最终记账仍以实际累计执行时间为准。配置的时间片是内核下一次作出调度决定的依据，执行中可能遇到时钟节拍、阻塞和其他抢占，不能将其当作精确的切换时刻。

### 6.3 单个线程能运行多久

**响应型线程。** 默认基础时间片为 1 ms。时间片用完后，若仍有竞争者，调度器还要检查类内排序和本轮已经连续使用的额度。达到默认 2 ms 的续跑上限后，不再直接续跑。没有其他候选时允许继续执行，避免 CPU 空闲。这个限制约束的是续跑机会，一条 SQL 可以跨越多次调度。

**BATCH 线程。** `reset_batch_epoch()` 将目标额度设为 1 ms。`charge_batch()` 在本轮额度耗尽且线程仍能运行时，把下一轮目标依次增至 2、4、8 ms。提前被抢占只扣减已使用的部分。例如获得 4 ms、执行 1.5 ms 后被抢占，若仍属于 BATCH 且没有睡眠，再次运行时从剩余 2.5 ms 继续计算。

`batch_start_epoch()` 在开启新一轮时按同类候选数量限制额度。下式使用默认参数，`N` 为本核 BATCH 自定义队列中的等待数加上当前线程。

```text
本轮额度 = min(目标额度, max(1 ms, 16 ms ÷ N))
```

例如有 8 个 BATCH 候选，即使目标已经增长到 8 ms，本轮也最多获得 2 ms。类别间竞争还可能进一步压缩时间片。线程因等待事件进入睡眠后，下一轮重新从最小额度开始。

**当前实现的边界**　内核会按竞争情况调整本轮运行额度，用户态的两类权重始终固定。`policy.cpp` 预留了后续策略调整的位置，目前不读取任务完成量、剩余工作量或期限，不按业务进度重新分配预算。

## 7. 参数配置

[scheduler.yaml](../config/scheduler.yaml) 中 `classifier.config` 默认指向同目录的 `mysql_classifier.yaml`，`classifier.module` 取该文件中的 `mysql` 配置段。业务分类规则由分类器读取。调度器只需要其中的 `pid_file` 和 `bpffs_root`。

以下时间参数统一以微秒为单位。修改调度参数后重新启动调度器即可，已经运行的分类器可以继续使用。

| 参数 | 默认值 | 用途 |
| --- | ---: | --- |
| `latency.weight` | 200 | 响应型类别权重 |
| `latency.slice_us` | 1000 | 响应型基础时间片 |
| `latency.burst_us` | 2000 | 有竞争时，判断响应型线程能否继续运行的累计用量上限 |
| `latency.max_debt_us` | 1000 | 响应型允许领先 BATCH 的虚拟时间 |
| `batch.weight` | 100 | 分析作业、普通型和未登记线程共享的类别权重 |
| `batch.min_epoch_us` | 1000 | BATCH 开始一轮连续计算时的初始额度 |
| `batch.max_epoch_us` | 8000 | BATCH 目标额度增长上限 |
| `batch.round_us` | 16000 | 根据 BATCH 候选数量限制每轮额度的参考时间 |
| `batch.min_run_us` | 500 | 普通和未登记线程的额外运行保护。吞吐型线程的保护为零 |
| `batch.preempt_granularity_us` | 500 | BATCH 同类线程比较排序位置时允许的差距 |
| `balance.scan` | 8 | 一轮扫描最多检查的其他 CPU 数量，允许 0 至 32，0 关闭额外扫描 |
| `balance.cooldown_us` | 500 | 刚换核的 BATCH 线程在此期间跳过唤醒时的额外选核 |
| `balance.same_llc_us` | 250 | 共享末级缓存时的迁移代价 |
| `balance.same_node_us` | 500 | 同一 NUMA 节点内跨末级缓存的迁移代价 |
| `balance.remote_node_us` | 1000 | 不同 NUMA 节点之间的迁移代价 |

两类权重、响应型基础时间片和 BATCH 初始额度均须大于零。响应型续跑上限不能小于基础时间片。BATCH 的最大额度和参考时间不能小于初始额度，最短运行保护不能超过初始额度。

例如，当前 CPU 上 BATCH 已累计获得 200 微秒，响应型仍有预算。若此时正在运行的是清理历史版本的普通线程，类间判断还会给 BATCH 约 300 微秒。若正在运行的是报表线程，调度器可以立即请求让行。只有一条报表在计算、没有竞争者时，它仍能用原来的额度继续执行。

默认分类规则只将 OLAP 标记为 `THROUGHPUT`。如果修改规则，所有被标记为吞吐型的线程都会适用相同的保护策略。将 `min_run_us` 设为 0 可关闭其余 BATCH 来源的额外保护。同类让行粒度仍为 500 微秒，它约束的是虚拟时间差。筛选依据见运行保护与调度开销（本地实验记录）。

## 8. 构建、运行与停止

### 8.1 运行环境

当前使用 x86-64 的 Linux 6.18 接口。内核需要启用 sched_ext、BPF 和 BTF，分类器还需要挂载 bpffs。项目使用 `scx.bpf.h` 中的精简类型声明和 CO-RE 读取必要字段，无需生成整份 `vmlinux.h`。CO-RE 能处理字段偏移变化，切换版本时仍需核对内核函数、调度标志和迭代器布局。

`appsched` 未设置 `SCX_OPS_SWITCH_PARTIAL`。`SCHED_NORMAL`、`SCHED_BATCH`、`SCHED_IDLE` 和 `SCHED_EXT` 任务进入 sched_ext，实时和截止期调度类不在本模块接管范围内。此处的 `CLASS_BATCH` 是 AppSched 内部的分类，与 Linux 的 `SCHED_BATCH` 策略含义不同。接管范围及退出行为见 [Linux 6.18 sched_ext 文档](https://docs.kernel.org/6.18/scheduler/sched-ext.html)。

### 8.2 编译

在 AppSched 根目录执行以下命令。构建时需要 CMake、C++17 编译器、支持 BPF 目标的 Clang、bpftool、libelf 和 zlib 开发文件。

```bash
cmake -S . -B build -DAPPSCHED_BUILD_CLASSIFIER=ON -DAPPSCHED_BUILD_SCHEDULER=ON
cmake --build build --target classifier scheduler -j4
```

[CMakeLists.txt](../CMakeLists.txt) 中的 `appsched_bpf()` 通过 Clang 编译 `build/generated/sched_main.bpf.o`，再通过 bpftool 生成 `build/generated/sched_main.skel.h`。`appsched_loader()` 将加载器与项目内的 libbpf、yaml-cpp 链接，生成 `build/bin/scheduler`。运行时不需要单独指定 BPF 对象路径。

初次配置时 `APPSCHED_BUILD_SCHEDULER` 默认跟随 `APPSCHED_BUILD_CLASSIFIER`，可以单独指定开关。若还要使用负载程序和两端采集器，启用 `APPSCHED_BUILD_COLLECTORS` 后构建整个项目。

### 8.3 启动

先按[分类模块说明](classifier_readme.md)确认 MySQL 实例、权限、符号和实验账号配置。只验证调度时，启动 MySQL 后直接运行分类器。需要记录请求时，在分类器启动前先按[采集模块说明](collector_readme.md)启动服务端采集器，等它输出 `request_map 已固定`。

1. 在已设置 `APPSCHED_MYSQL_PASSWORD` 的终端中启动分类器。等到分类器打印共享表目录。

   ```bash
   sudo --preserve-env=APPSCHED_MYSQL_PASSWORD build/bin/classifier config/classifier.yaml
   ```

2. 如果启用了服务端采集，等它打印已就绪。随后在服务端另一个终端中启动调度器。需要记录客户端耗时时，在负载程序启动前打开客户端采集器。

   ```bash
   sudo build/bin/scheduler config/scheduler.yaml
   ```

3. 确认内核状态为 `enabled`，调度器名称为 `appsched`。用分类器输出的实际目录替换下例中的 `appsched-1234`，将查询到的 Map ID 与加载器打印的编号核对。

   ```bash
   cat /sys/kernel/sched_ext/state
   cat /sys/kernel/sched_ext/root/ops
   sudo bpftool map show pinned /sys/fs/bpf/appsched-1234/thread_map
   ```

4. 启动负载。负载结束后，先在调度器终端按 Ctrl+C，确认 `/sys/kernel/sched_ext/state` 恢复为 `disabled`。随后停止采集器，最后停止分类器。

测试 Linux 默认调度时，关闭 `mysql.scheduler.enabled` 并跳过调度器，保持相同的数据、分类器、其他采集选项和负载参数。若负载程序与 MySQL 在同一台机器上，负载线程也会作为未登记线程进入 BATCH。正式对照实验要核查客户端排队情况，或将负载程序放在另一台机器上。

## 9. 如何读退出统计

正常退出后，`print_stats()` 分别输出 `DEFAULT`、`LATENCY`、`THROUGHPUT`、`OTHER` 四行。各字段是调度器本次挂载期间已经结算的累计量。

| 字段 | 统计含义 |
| --- | --- |
| `runtime_ns` | 按运行段来源累计的实际 CPU 时间 |
| `ready_ns` | 线程开始运行时，按当时来源结算的就绪等待时间 |
| `runs` | 进入 `sched_running()` 时按当时来源累计的次数 |
| `direct` | 响应型唤醒时直接派往空闲 CPU 的次数 |
| `preempts` | 发出主动重新调度请求的次数，实际切换次数需另行观测 |
| `grows` | BATCH 线程的下一轮目标额度增长次数 |
| `steals` | 空闲 CPU 成功从其他 CPU 的自定义队列取任务的次数 |
| `migrations` | 相比上次实际运行位置，线程更换 CPU 的次数 |

同一个线程可以先以 `LATENCY` 身份上 CPU，再在执行中被识别为 `THROUGHPUT`。若 `sched_tick()` 观察到了变化，后续运行时间会计入 `THROUGHPUT`，却没有新的上 CPU 事件。因此某个来源可能有 `runtime_ns` 而 `runs` 为零。逐笔事务耗时和每条 SQL 的调度时间仍由采集器记录。

### 可选的调度决策统计

`collector.yaml` 中的 `mysql.scheduler.enabled` 默认关闭。此时调度器沿用自身的逐 CPU 计数，退出时打印汇总，不创建逐请求调度表。开启后，[调度统计线程](../collector/mysql/scheduler/scheduler.cpp)预先固定 `appsched-<PID>-stats`。`bind_stats()` 在加载调度器前绑定这张表，调度器退出后采集器仍能读取最后一轮累计值。

- `sched_dispatch()` 在本地派发时记录两个队列的长度分布。两类都有候选时，只统计本轮仲裁结果，区分响应型胜出、响应型领先过多以及 BATCH 最短运行保护。入队时的试算不重复计数。
- `arbitrate_cpu()`、`try_keep_running()` 和 `batch_start_epoch()` 分别补充实际缩短的时间片、续跑与连续额度限制，以及 BATCH 新一轮额度分布。`sched_tick()` 记录跨调度类别的变化。
- 同时启用请求采集时，采集器再固定 `appsched-<PID>-decisions`。`decisions(p)` 用目标线程的 TID 直接从 `context_map` 取得请求键，仅在请求仍有效且发生相关回调时建立 `sched_requests` 记录。采集器按完成键导出并删除记录。请求被分类与实际发生调度动作可能存在时间差。

这些统计只记录调度器已经作出的选择。逐 CPU 的 `scheduler.jsonl` 和逐请求的 `scheduler_request.jsonl` 如何核对，见[采集模块说明](collector_readme.md)。

## 10. 已完成的验证

### 10.1 构建、挂载与恢复

项目全量构建和关闭分类器、采集器目标后的调度器独立构建均已通过。运行验证使用 QEMU 单核和双核虚拟机，内核为 `6.18.15+deb13-cloud-amd64`。验证时未改变宿主机的调度策略。

- 单核和双核均通过内核验证器并成功挂载。持续计算负载下，四种来源均记录到运行时间。双核测试观察到了跨核取任务和迁移。
- 分别用 `SIGTERM` 和 `SIGINT` 停止加载器，确认调度状态恢复为 `disabled`。
- 用相同路径下的新表替换原线程表。加载器识别到 Map ID 改变后退出，重新启动时成功使用新表。

### 10.2 固定权重对照

在单核虚拟机中，先将持续计算的测试线程分别标记为 `TASK_LATENCY` 和 `TASK_THROUGHPUT`，再同时放行。每组运行 6 秒，交换两类权重后使用同一批线程复测。读取 `/proc/<TID>/stat` 中用户态和内核态 CPU 时间之和，以运行前后差值计算占比。分母只包括表中两组测试线程，不计入其他系统线程。

| 响应型与吞吐型线程数 | LATENCY 与 BATCH 权重 | 响应型所占 CPU 时间 | 吞吐型所占 CPU 时间 |
| --- | --- | ---: | ---: |
| 1 和 1 | 200∶100 | 53.6% | 46.4% |
| 1 和 1 | 100∶200 | 33.4% | 66.6% |
| 2 和 2 | 200∶100 | 67.0% | 33.0% |
| 2 和 2 | 100∶200 | 33.3% | 66.7% |

两类各有两个候选时，调换权重后 CPU 时间分配随之改变。两类各只有一个持续计算线程时，响应型线程用完续跑额度后，同类队列里没有其他候选，调度器可以转而派发 BATCH。这个场景说明类别权重之外还要考虑线程数和续跑限制。以上为一次功能对照，不能据此估计 MySQL 延迟收益。

### 10.3 MySQL 联调

此前的联调在双核虚拟机内运行 MySQL 8.4.13、分类器、调度器、两端采集器及负载程序。使用小型订单数据集，OPEN 模式下安排 2 个在线工作线程和 1 个分析工作线程，持续 3 秒。两类提交速率分别为每秒 10 笔在线事务和每分钟 40 项分析作业，每项作业分成 3 条 SQL。

| 核对内容 | 本轮结果 |
| --- | --- |
| 分类器与调度器的线程表 | 两端指向同一个 Map ID |
| 客户端任务 | 30 笔在线事务和 2 项分析作业均成功 |
| SQL 请求 | 客户端和服务端各 48 条，按 `work_id` 和 `request_id` 逐条匹配，无遗漏或重复 |
| 服务端分类 | 42 条在线请求、6 条分析请求，类别与测试规则一致 |
| 服务端请求时间 | 逐条核对运行、就绪等待、阻塞之和，均等于请求结束与开始时间之差 |
| 采集结果 | 两端的 `map_insert_failures` 和 `unfinished_records` 均为 0 |

另一次直接启动分类器，未启动两端采集器。确认分类器只固定了 `thread_map` 后，调度器成功挂载，负载正常结束，退出后恢复默认调度。

此前还用相同的 8 条带标签的 SQL 校验了两次调度统计。两次分别有 4 条、5 条 SQL 在命令处理期间触发了被统计的调度回调，逐请求记录都能通过完整请求键关联到对应的命令。

加入连接分配和 Redo 分类后，在双核虚拟机中重新启用调度器，核对新建工作线程首次切入时的类别、各请求执行中的类别、命令返回和线程复用时的类别。停止后确认 sched_ext 恢复为 `disabled`。详细结果见[分类模块验证](classifier_readme.md#8-验证范围)。

上述联调验证程序能否协同运行。后续性能实验固定数据集、连接数、到达速率和 CPU 资源，分开比较 Linux、第一阶段和按来源保护的第二阶段。详见D 组正式对照（本地实验记录）与跨负载验证（本地实验记录）。
