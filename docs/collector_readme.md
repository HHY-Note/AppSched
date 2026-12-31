# 客户端与 MySQL 服务端采集模块设计与实现

[项目概览](../README.md) · [线程分类](classifier_readme.md) · [负载生成](mysql_workload_readme.md) · [调度器](scheduler_readme.md) · [采集配置](../config/collector.yaml)

客户端记录一笔事务或一项分析作业用了多久，以及其中每条 SQL 的发送和返回时间。服务端按请求记录 MySQL 处理了多久、线程等了多久、期间发生了哪些锁等待和文件操作。两个采集器各自在本机写文件。分析时，先用实验编号和 `work_id` 找到业务，再用 `request_id` 对应同一条 SQL。

## 1. 目录和职责

```text
collector/
├── output.h                         # 结果目录、文件同步、批量读表和删除
├── mysql_workload/
│   ├── workload_collector.cpp       # 客户端入口，挂载负载程序的探针并导出结果
│   ├── workload_collector.h         # 客户端任务状态、请求键和记录格式
│   ├── work.bpf.c                   # 任务提交、开始和结束
│   └── request.bpf.c                # SQL 发送、响应和错误码
└── mysql/
    ├── mysql_collector.cpp / .h     # 读取配置、创建请求表、启动采集线程、交接批次
    ├── collect.bpf.h                # 查询当前请求，声明模块独立使用的统计表
    ├── span.h                       # 统计函数调用次数、总时长和最长一次耗时
    ├── request/
    │   ├── request.h                # 请求起止时间、业务类型和调度类别
    │   ├── request.bpf.h            # 定义请求表，在命令入口登记，返回时标记完成
    │   └── request.cpp              # 导出已结束的命令，等各模块完成后回收表项
    ├── cpu/                         # 运行、就绪等待、阻塞、迁移和可选的首次唤醒
    ├── lock/                        # InnoDB 数据锁等待及阻塞线程
    ├── block/                       # 请求线程的文件操作和整机块设备活动
    ├── userspace/                   # MySQL 提交、日志、页访问和内部事件等待
    ├── offcpu/                      # 因阻塞离开 CPU 时的用户栈和内核栈
    ├── background/                  # 后台线程和 InnoDB 实例状态
    └── scheduler/                   # AppSched 调度器的决策统计
```

[mysql_collector.cpp](../collector/mysql/mysql_collector.cpp) 中的 `collect()` 启动服务端采集。主线程负责 `request`，其余每个启用的模块各用一个线程。文件和设备同属 `block`，两个入口可以分别开启。未启用的模块不启动线程、不加载对应探针，也不创建该模块的结果文件。

[分类器](classifier_readme.md)维护 `thread_map` 和当前命令的 `context_map`。服务端采集器创建、固定、读取和回收 `request_map`。[请求采集函数](../collector/mysql/request/request.bpf.h)编译进分类器的命令探针，直接使用已经解析好的查询属性。每条 SQL 只解析一次，所有模块采用同一对命令起止时间。服务端按 SQL 记录，完整事务和分析作业的耗时由客户端统计。

## 2. 配置与运行

### 2.1 选择采集内容

在 [config/collector.yaml](../config/collector.yaml) 中设置 `experiment.name`、`output_dir` 和 `flush_interval_ms`。默认每轮导出后等待 100 毫秒。事件时间由探针在发生时记录。`mysql.classifier_config` 相对于本配置文件解析，`output_dir` 和客户端 `executable` 相对于采集器的启动目录解析。

| 配置项 | 默认状态 | 开启后记录的内容 |
| --- | --- | --- |
| `mysql_workload.collect_work` | 开 | 负载端事务和分析作业 |
| `mysql_workload.collect_requests` | 开 | 负载端每条 SQL |
| `mysql.request.enabled` | 开 | 服务端每条带有完整标签的命令 |
| `mysql.cpu.enabled` | 开 | 命令入口至返回期间的运行、等待、切换与换核 |
| `mysql.cpu.collect_wakeup` | 关 | 单独记录读取命令期间的首次唤醒和切入，需同时开启 CPU 采集 |
| `mysql.lock.enabled` | 关 | 数据锁等待。可另开 `collect_dependency` 采样锁依赖 |
| `mysql.block.enabled` | 关 | `collect_file` 记录普通文件操作，`collect_device` 记录整机块设备事件 |
| `mysql.userspace.enabled` | 关 | 开启模块后默认跟踪解析、执行和提交，可另选 redo、binlog、取页和内部事件等待 |
| `mysql.offcpu.enabled` | 关 | 按 `user_stack`、`kernel_stack` 和 `min_blocked_us` 选择栈与最短阻塞时长 |
| `mysql.background.enabled` | 关 | 后台线程调度、文件等待和实例状态 |
| `mysql.scheduler.enabled` | 关 | AppSched 自定义调度器的逐 CPU 统计，有请求关联时另记逐请求动作 |

CPU、锁、MySQL 内部阶段、阻塞栈和普通文件统计都依赖 `mysql.request.enabled`。仅观察后台线程或块设备时可关闭请求采集，同时关闭所有依赖项。只看设备时还需将 `block.collect_file` 设为 `false`。仅观察调度器累计量时无需请求表，但调度器本身仍需分类器提供 `thread_map`。两端各自关闭全部采集项后直接退出。

锁依赖、后台状态和调度器快照使用各自的 `interval_ms`，默认分别为 100、1000 和 1000 毫秒。第一次诊断可只开默认项。若慢请求的阻塞时间较长，再有针对性地打开锁、文件、阶段或阻塞栈。只有需要分析命令入口前的等待时才开启 `collect_wakeup`。数据页访问频繁，取页探针适合短时间排查。

### 2.2 运行条件

服务器使用与 [mysql_classifier.yaml](../config/mysql_classifier.yaml) 一致的 mysqld 路径、PID 文件、套接字及账号。分类器和服务端采集器通过 [MySQLSession](../common/mysql_session.h) 查询本机实例。分类器只在初始化时连接一次。锁依赖和后台模块各自使用一条独立连接。

| 功能 | 需要读取的对象 |
| --- | --- |
| 初始线程登记 | `performance_schema.threads` |
| 等待者与阻塞者的关系 | `performance_schema.threads`、`performance_schema.data_lock_waits` |
| 后台线程和实例状态 | `performance_schema.threads`、`performance_schema.events_waits_summary_by_thread_by_event_name` 和 `SHOW GLOBAL STATUS` |

开启相应功能前，确认 Performance Schema 已启用且账号可读取这些对象。文件等待还取决于对应 instrument 是否启用及计时。MySQL 用户态探针按 8.4 的 C++ 符号挂载。内核需支持相应 BTF、调度跟踪点、环形缓冲区，文件探针另需支持目标 VFS 函数的 fentry 和 fexit。分类器和 MySQL 阶段入口探针需要内核提供 `bpf_preempt_disable` 和 `bpf_preempt_enable`。只有运行自定义调度器时才依赖 sched_ext。

```bash
cmake -S . -B build
cmake --build build -j4
```

[CMakeLists.txt](../CMakeLists.txt) 分别编译采集对象，在 `build/generated/` 生成 Skeleton。程序位于 `build/bin/`。以下命令从 AppSched 根目录执行，示例编号 `first_01` 在两端保持一致。

### 2.3 启动与停止

1. 启动 MySQL。设置查询账号对应的 `APPSCHED_MYSQL_PASSWORD` 环境变量，在服务端启动采集器。

   ```bash
   sudo --preserve-env=APPSCHED_MYSQL_PASSWORD build/bin/mysql_collector config/collector.yaml first_01
   ```

2. 开启请求采集时，看到 `request_map 已固定` 后，在另一个已设置相同环境变量的终端启动分类器。

   ```bash
   sudo --preserve-env=APPSCHED_MYSQL_PASSWORD build/bin/classifier config/classifier.yaml
   ```

3. 等待服务端显示采集已就绪。使用自定义调度时，在这一步启动 `sudo build/bin/scheduler config/scheduler.yaml`。使用 Linux 默认调度时，关闭 `mysql.scheduler.enabled` 并跳过调度器。
4. 在负载机启动客户端采集器。等它显示就绪后，再在另一个终端启动负载。

   ```bash
   sudo build/bin/workload_collector config/collector.yaml first_01
   ```

   ```bash
   build/bin/mysql_workload config/mysql_workload.yaml
   ```

5. 等负载程序结束。先停止调度器，再用 Ctrl+C 停止两个采集器，待导出完成后停止分类器。再次实验时更换编号，按本节顺序重新启动。运行中的分类器与调度器不会自动绑定后来创建的新表。

不传 `first_01` 时，采集器以配置名称加本机启动时间生成编号。分机运行时，可将服务端打印的编号作为客户端的第二个参数。两端分别写入 `results/first_01_mysql/` 和 `results/first_01_mysql_workload/`，同一端不覆盖已有目录。

## 3. 客户端如何记录一项业务

[workload_collector.cpp](../collector/mysql_workload/workload_collector.cpp) 的 `main()` 读取配置，`collect()` 分别加载选中的 eBPF 对象，`attach()` 按同名函数在负载程序上挂载 Uprobe。任务和 SQL 分别使用 `client_work_map` 和 `client_request_map`。只开一项时由主线程导出。两项都开时，主线程导出 SQL，另一个线程导出任务。`export_loop()` 在停止时先卸载本项探针，再读取最后一批数据。

### 3.1 事务和作业

[work.bpf.c](../collector/mysql_workload/work.bpf.c) 通过 `work_id` 关联三个事件。OPEN 模式下，提交任务和执行任务的线程可能不同，因此这里使用任务号识别同一项工作。

1. `work_submit(work_id, business_type, task_type, accepted)` 一次登记任务号、业务大类、具体业务和提交结果，并记录 `submit_ns`。已接收的任务进入 `WORK_PENDING`，未接收的任务直接进入 `WORK_REJECTED`。
2. `work_begin(work_id)` 按任务号找到已有记录，只填写 `begin_ns`。排队和执行中的任务都保持 `WORK_PENDING`。要区分这两个阶段，可以看 `begin_ns` 是否仍为零。
3. `work_end()` 在记录副本中填入 `end_ns`、`request_count` 和执行结果，使用 `BPF_EXIST` 整条替换原记录。用户态读到完成状态时可以同时取得结束时间和请求数。

`write_work()` 只输出以下三类结果。提交后尚在排队和正在执行的任务留在表中。

| 文件中的 `state` | 含义 | 统计处理 |
| --- | --- | --- |
| `SUCCESS` | 业务执行成功 | 用于计算成功任务的响应时间和完成量 |
| `FAILED` | 已执行但失败 | 保留实际起止时间和已经发出的请求数，单独统计 |
| `REJECTED` | 提交时未被接收 | 保留 `submit_ns`、`business_type` 和 `task_type`。`begin_ns` 和 `end_ns` 为 `null`，请求数为 0 |

`business_type` 为 1 时表示 OLTP，为 2 时表示 OLAP。具体业务编号见[六种业务的定义](mysql_workload_readme.md)。成功任务的响应时间为 `end_ns - submit_ns`，其中提交后至开始执行的等待为 `begin_ns - submit_ns`，业务执行耗时为 `end_ns - begin_ns`。OPEN 模式的提交时间取实际触发提交事件的时刻，不包含计划提交之前的时间。

### 3.2 单条 SQL

[request.bpf.c](../collector/mysql_workload/request.bpf.c) 使用 `work_id` 和任务内从 1 开始的 `request_id` 定位请求。键结构中的 `reserved` 固定为零，只用于内存对齐。

- `request_begin()` 在负载程序完成查询属性绑定、准备发送 SQL 时创建记录，写入 `begin_ns`。
- `request_end()` 在结果读取结束或请求失败时写入 `end_ns` 和 `error`。错误码为 0 表示成功。
- `write_request()` 只输出 `end_ns` 已赋值的记录。单条 SQL 在客户端的耗时为 `end_ns - begin_ns`。即使事务最终回滚，已经发出的请求仍然保留。

## 4. 服务端如何识别一条已结束的请求

### 4.1 从线程号找到当前命令

[mysql.bpf.c](../classifier/mysql/mysql.bpf.c) 的 `request_begin()` 在 `dispatch_command` 入口取得查询属性。以 TID 1001 执行任务 701 的第 2 条 SQL 为例，`collect_request_begin()` 用请求键 `(1001, 2, 701)` 在 `request_map` 中记录开始时间、业务类型和调度类别，结束时间暂为零。登记成功后，才将这个 16 字节的键写入 `context_map[1001]`。开始时间只存一份。

[Server::open_probe()](../collector/mysql/mysql_collector.h) 打开各模块的逐请求探针，并在加载前绑定分类器创建的 [context_map](../common/mysql_context.bpf.h)。调度事件使用被切出、切入或唤醒的目标 TID。运行在请求线程上的函数探针可直接调用 [current_request()](../collector/mysql/collect.bpf.h)。取得有效关联后，探针才更新本模块的表。等待锁时，线程即使暂时没有运行，它和请求之间的关联也会保留。

命令返回时，`collect_request_end()` 先查到请求记录，再短暂禁止抢占，读取结束时间、删除 `context_map` 中的关联、写入 `end_ns`，随后恢复抢占。这样可以避免 CPU 探针在结束时间之后继续记录该请求的运行起点。专用连接保留本条命令的业务类别，混用连接恢复 `CONNECTION`。`request_map` 中的 `task_class` 保留本条命令入口识别出的类别。分析已结束的请求时，应读取 `request.jsonl`，不能用线程表中的当前类别反推。

### 4.2 哪张表由谁维护

| 表 | 键 | 更新者和回收时机 |
| --- | --- | --- |
| `thread_map` | TID | 分类器登记和更新线程，线程退出时删除 |
| `context_map` | TID | 命令入口写入完整请求键，命令结束时删除关联 |
| `request_map` | 完整请求键 | 采集器创建，命令探针调用采集函数登记并标记完成，主线程等逐请求模块输出后删除 |
| `cpu_map` | 完整请求键 | 首次切出时建立，CPU 线程导出后删除 |
| `lock_map`、`io_map`、`userspace_map` | 完整请求键 | 各自的探针在首次命中时建立，所属线程导出后删除 |
| `sched_requests` | 完整请求键 | 采集器创建，调度回调按需累计，调度统计线程导出后删除 |
| `wake_map`、`offcpu_map` | TID | 分别临时配对命令唤醒和阻塞区间，配对结束后删除 |
| `stack_map` | 栈编号 | 只存一份相同的地址序列，停止时导出用到的栈 |
| `block_map` | 块请求对象 | 内核配对排队、下发和完成事件，最后一段完成后删除 |
| `background_map` | TID | 用户态登记，调度事件累计，线程退出时删除 |
| `sched_stats` | 数组下标 0，按 CPU 分区 | 调度器累计，采集器周期读取，停止后释放 |

完整请求键由 `tid`、`request_id` 和 `work_id` 组成。`request_map` 和各逐请求统计表的容量分别为 65,536 条。请求表中包括正在执行的请求和已经结束但尚未导出的请求。`context_map` 只保存正在执行的请求，最多关联 16,384 个线程。客户端两张表各有 65,536 个位置。

如果请求键重复或请求表已满，分类器不为这条 SQL 建立关联。若请求已登记但关联写入失败，分类器立即撤销新登记的记录。这样，逐请求模块只会为登记成功的 SQL 建立统计。`work_id` 在一轮实验中唯一，`request_id` 在同一项业务中唯一。重启负载程序会重新分配任务编号，应另开一轮实验。

### 4.3 逐请求导出和独立采样

[collect_requests()](../collector/mysql/request/request.cpp) 每轮扫描一次 `request_map`。`end_ns` 为零的记录留在表内，已经结束的请求组成一个只读批次。没有完成请求时，主线程跳过本轮分发。停止时仍会发送最后一批，通知各模块完成输出。

1. 主线程写入 `request.jsonl`。CPU、锁、普通文件、MySQL 内部阶段和逐请求调度统计按启用情况接收同一批请求键。
2. 各模块用 `export_rows()` 按键查询自己的 Map，写文件后调用 `flush_file()`。写入成功才通过 `erase_records()` 批量删除已经输出的记录。没有发生锁等待的 SQL 不产生锁记录。
3. 主线程等逐请求模块全部确认后，再删除 `request_map` 中的这批键。某个模块导出失败时，主线程报告错误并保留本批请求所在的共享表。其他已成功导出的模块可能已经回收了自己的表项。
4. 后台线程、阻塞栈、只采集设备的 I/O 模块以及只采集累计量的调度统计独立工作，无需确认请求批次。同一模块同时负责请求和采样时，先确认当前批次，再执行到期的采样。主线程退出前等待全部模块结束。

[Server::consume()](../collector/mysql/mysql_collector.cpp) 分别记录已就绪的线程数和参与批次确认的模块数。`read_events()` 按 `flush_interval_ms` 读取命令唤醒、阻塞区间和块设备事件。即使没有 SQL 结束，仍按周期读取。停止时先解除对应探针，再读完缓冲区内的事件。锁依赖、后台线程及调度器快照按各自的 `interval_ms` 取样。

客户端 `export_completed()` 和服务端逐请求导出使用相同的写入顺序。每批调用 `fflush`，确认数据已从程序的缓冲区交给操作系统后再删除表项。正常退出时，即使最后一批为空，也对数据文件调用 `fdatasync`。这样可减少采集器在实验期间产生的同步写盘操作。异常断电时，尚未写到存储设备的数据可能丢失。

## 5. 服务端各模块的统计方法

### 5.1 CPU 运行、就绪和阻塞

[collect_cpu()](../collector/mysql/cpu/cpu.cpp) 复用分类器的 `context_map` 和采集器的 `request_map`。默认只创建一张专用统计表 `cpu_map`。[cpu.bpf.c](../collector/mysql/cpu/cpu.bpf.c) 监听 `sched_switch` 和 `sched_wakeup`。[cpu.h](../collector/mysql/cpu/cpu.h) 中的 `account()` 先结算上一段状态，再由事件处理函数设置下一段状态。每条完成请求在 `cpu.jsonl` 中对应一行。

| 事件 | 如何结算 |
| --- | --- |
| 命令开始 | 连接线程正在运行。首次切出时，`on_out()` 从 `request_map` 读取 `begin_ns`，结算第一段并创建 `cpu_map` 记录 |
| `switch_out()` | 结算运行时间。非抢占且线程不可运行时进入阻塞，否则进入重新排队状态 |
| `wake_up()` | 结束阻塞，开始累计唤醒后的就绪等待 |
| `switch_in()` | 结束就绪等待，比较上一次运行的 CPU，开始新的运行段 |
| 命令结束 | [write_cpu()](../collector/mysql/cpu/cpu.cpp) 在读出的副本上补齐最后一段，终点取命令结束时间 |

正常记录满足下面的关系。

```text
服务端 end_ns - begin_ns = running_ns + ready_ns + blocked_ns
ready_ns = wakeup_ready_ns + requeue_ready_ns
```

`running_ns` 表示线程处于调度运行状态的时间。`switch_in_count` 只数命令期间重新切入的次数。`preempt_count` 只数内核明确标记的抢占。`cpu_change_count` 比较相邻运行段所在的 CPU。`max_*_ns` 表示对应状态最长的单次持续时间。`max_ready_ns` 在导出时取 `max_wakeup_ready_ns` 和 `max_requeue_ready_ns` 中较大的值，后台线程同样按这两个值计算 `max_ready_since_start_ns`。

短 SQL 可能从入口到返回都没有切出。此时内核无需分配 `cpu_map` 表项，导出时仍按请求键写一行，`switch_observed=false`，运行时间等于命令耗时，等待和切换次数均为零。若 `cpu_map` 已发生写入失败，之后导出时找不到表项的记录会标为 `observed=false`，不推算运行时间。首次唤醒记录的写入失败单独计数，不影响此项判断。

`collect_wakeup` 默认为关闭。开启后才加载 `do_command` 入口、返回和线程退出探针，创建 `wake_map` 与环形缓冲区 `wakeups`。入口按 TID 登记本轮命令，调度事件记录首次唤醒和首次切入，命令返回时输出配对成功的事件并清除表项。线程退出时也会清除遗留记录。

`wakeup.jsonl` 中的事件可能来自未带标签的命令。分析时要求 TID 相同，且满足 `wake_ns ≤ run_ns ≤ 请求开始 ≤ 请求结束 ≤ command_end_ns`。匹配成功后，用 `run_ns - wake_ns` 单独表示进入命令处理前的就绪等待。它不计入 `cpu.jsonl` 的请求耗时，未匹配时也不补零。

### 5.2 InnoDB 锁等待

[lock.bpf.c](../collector/mysql/lock/lock.bpf.c) 在 `lock_wait_suspend_thread` 入口和返回处计时。`lock.jsonl` 给出 `lock_count`、`lock_ns`、`max_lock_ns` 和结束时尚未配对的 `open_calls`。该值表示进入 InnoDB 数据锁等待路径的耗时，不覆盖所有 MySQL 互斥量和元数据锁。

开启 `collect_dependency` 后，[dependencies()](../collector/mysql/lock/lock.cpp) 查询 `data_lock_waits`，分别把等待方和阻塞方的内部线程号转换成 Linux TID。`lock_dependency.jsonl` 每行记录一次采样看到的一对线程及两个锁标识。同一等待可能连续出现，短等待也可能发生在两次采样之间。因此只能用快照查找当时的阻塞关系，等待次数和时长以函数探针为准。

### 5.3 普通文件与块设备

- [io.bpf.c](../collector/mysql/block/io.bpf.c) 在 `vfs_read`、`vfs_write`、`vfs_fsync_range` 入口和返回处统计请求线程对普通文件的访问。`io.jsonl` 给出读、写、同步的次数和耗时、实际读写字节数、最长调用和错误数。套接字回包和管道写入已排除。缓存命中也可能执行文件接口，其他线程代办的异步 I/O 不计入这条请求。
- [block.bpf.c](../collector/mysql/block/block.bpf.c) 监听 `block_rq_insert`、`block_rq_issue`、`block_rq_requeue` 和 `block_rq_complete`。`block.jsonl` 记录设备号、操作、字节数、累计排队和下发后的时间、重新排队次数及完成状态。直接下发时可能没有插入事件。分段完成的请求只在最后一段结束时输出一次。

设备记录覆盖整机，包括其他进程和采集器自身的 I/O。可比较相同时间段内是否出现更多排队。完成事件所在的线程不一定是最初发起读写的线程，因此设备记录不直接填写 SQL 编号。

### 5.4 MySQL 内部阶段

[collect_stages()](../collector/mysql/userspace/userspace.cpp) 只为勾选的函数挂载入口和返回探针。挂载时用 cookie 标明阶段，[入口和返回探针](../collector/mysql/userspace/userspace.bpf.c) 据此更新各阶段的统计。MySQL 8.4.13 的部分调用会绕过外层函数，取页和事件等待直接跟踪执行相应操作的成员函数。

| 开关 | 函数 | 时间的含义 |
| --- | --- | --- |
| `collect_parse` | `parse_sql` | SQL 解析函数耗时 |
| `collect_execute` | `mysql_execute_command` | 执行已解析命令所用时间，可能包含提交 |
| `collect_commit` | `ha_commit_trans` | 进入存储引擎提交路径的时间，普通查询也可能经过该函数 |
| `collect_redo` | `log_write_up_to` | 请求线程推进或等待 redo 到达目标位置的时间 |
| `collect_binlog` | `MYSQL_BIN_LOG::sync_binlog_file` | binlog 同步函数耗时 |
| `collect_page` | `Buf_fetch_normal::get`、`Buf_fetch_other::get` | 数据页获取函数耗时，包含可能的缓存命中 |
| `collect_event_wait` | `os_event::wait_low`、`os_event::wait_time_low` | InnoDB 内部事件等待函数耗时 |

`stage_enter()` 调用 `record_stage()`，首次命中时将该阶段的起点和请求记录一次写入 `userspace_map`。入口探针使用与分类器相同的抢占保护，防止另一条连接在同一 CPU 上覆盖尚未写入表中的阶段记录。探针返回前即恢复抢占。

后续进入和返回都只更新相应阶段。解析、执行和提交可以嵌套，分别保留起点，避免内层函数覆盖外层计时。`userspace.jsonl` 只列出这条请求实际进入的阶段。每个阶段包含完整调用次数 `count`、累计时间 `total_ns`、最长时间 `max_ns` 和未返回的调用层数 `open_calls`。[span.h](../collector/mysql/span.h) 只结算同类嵌套的最外层调用。不同阶段可以相互包含，例如执行期间进入提交函数，提交函数又触发 binlog 同步，三段时间不能直接相加。没有命中探针的路径不会产生对应字段。

### 5.5 阻塞时的调用栈

当 `blocked_ns` 较高，锁和文件记录仍无法解释阻塞原因时，可以单独开启此项。常规采集不抓栈。[offcpu.bpf.c](../collector/mysql/offcpu/offcpu.bpf.c) 在请求线程因阻塞切出时记录起点和栈编号。唤醒时得到阻塞长度，达到 `min_blocked_us` 的区间写入 `offcpu.jsonl`。默认阈值为 100 微秒。阻塞时长只有在唤醒后才能确定，提高阈值可以减少输出，抓栈仍发生在切出时。

[write_stacks()](../collector/mysql/offcpu/offcpu.cpp) 在停止时将用到的非负栈编号去重后写入 `stack.jsonl`，每个栈最多保存 64 层地址。`mysqld.maps` 和 `kallsyms` 分别保存当次运行的用户地址映射和内核符号快照。栈编号只在本轮有效。负值不作为有效栈编号使用。离线还原函数名需要对应版本的程序、库和可用的符号信息。用户栈的完整性也取决于程序构建方式。

### 5.6 后台线程与 InnoDB 状态

[background.cpp](../collector/mysql/background/background.cpp) 从 `performance_schema.threads` 中选择 `TYPE='BACKGROUND'` 且有 Linux TID 的线程。`background_map` 只跟踪这些线程，不依赖是否有前台请求。内核从登记后的第一个可观察调度事件开始计时，线程退出时删除表项。

- `background.jsonl` 按 MySQL 内部 `thread_id` 对照两次快照，输出该段时间的运行、就绪、阻塞、唤醒、抢占、换核，以及 Performance Schema 文件事件次数和等待时长增量。首次见到线程只建立基准。`max_ready_since_start_ns` 是登记以来最长的就绪等待。
- `innodb.jsonl` 保存同一轮的 `SHOW GLOBAL STATUS` 数据，包括脏页数、缓冲池读入、等待可用页、日志等待、行锁等待及待处理读写等。保留 MySQL 原始单位，例如 `Innodb_row_lock_time` 为毫秒。累计计数需要对相邻快照求差，脏页数等当前值可直接比较。

文件事件耗时和调度状态来自不同观测点。后台线程可能同时处在文件调用和睡眠区间。线程在两次采样之间创建又退出时，可能没有完整的区间记录。

### 5.7 调度器统计

[collect_scheduler()](../collector/mysql/scheduler/scheduler.cpp) 在 AppSched 调度器启动前创建统计表。[bind_stats()](../scheduler/scheduler.cpp) 在加载时绑定相同的表。调度参数仍来自 `scheduler.yaml`，统计结果不会反向修改优先级、时间片或预算。

- `scheduler.jsonl` 每次按 CPU 记录累计数据。对同一 CPU 的相邻样本求差，可查看各来源运行时间、就绪时间、直派、请求抢占、跨核取任务、迁移、入队、续跑及时间片调整次数。`mixed` 是本地派发时两类都有候选的仲裁次数。`latency_wins`、`debt_wins`、`protected_wins` 依次表示响应型胜出、因响应型领先超限选择 BATCH、因最短运行保护选择 BATCH。
- `latency_depth` 和 `batch_depth` 的四个区间分别为 0、1、2～3、4 及以上。`batch_epochs` 按初始额度的 1、2、4 倍划分四个区间，依次为不超过 1 倍、超过 1 倍至 2 倍、超过 2 倍至 4 倍和超过 4 倍。
- 同时启用请求采集时，`scheduler_request.jsonl` 只记录关联期间确实经历相关回调的请求。`mixed_latency_runs` 表示响应型线程开始运行时本核 BATCH 队列仍有等待者。`class_changes` 记录时钟节拍发现的两类之间的变化。某条 SQL 若在两次回调之间就处理完，可能没有单独的调度记录。

按 CPU 统计反映调度器回调的执行情况。发出抢占请求与真正发生上下文切换是两个事件，可以结合 `cpu.jsonl` 中的 `preempt_count` 和 `switch_in_count` 检查请求期间实际发生的抢占和切入次数。

## 6. 怎样检查一轮结果

1. 先读两端 `metadata.json`。`map_insert_failures` 统计写表失败次数，包括客户端登记和完成更新、服务端分类和请求登记，以及各模块创建统计记录时的失败。`unfinished_records` 统计停止时仍在执行或等待配对的记录，可能包含同一请求的不同事件。服务端 `modules` 只列出启用的模块。`records` 是该模块所有 JSONL 文件的总行数，`dropped_events` 为环形缓冲区写入失败次数，`stack_errors` 为抓栈错误次数。
2. 以客户端 `work.jsonl` 为起点，按 `work_id` 检查实际发出的 SQL 数是否等于 `request_count`。再用 `work_id` 和 `request_id` 关联两端 `request.jsonl`。两台机器的单调时间起点不同，应各自计算持续时间，不能直接相减两端时间戳。
3. 在服务端加上 `tid` 关联模块记录。先核对 `running_ns + ready_ns + blocked_ns`，再检查最长等待。锁、文件、内部阶段和逐请求调度记录允许缺行，需结合开关、覆盖范围和丢失计数解释。
4. 对同一请求，可将锁等待函数、阻塞区间与调用栈相互核对。一次持锁测试中，任务 15 的第 2 条 SQL 在服务端用时约 1,234.46 毫秒。CPU 统计显示运行约 0.39 毫秒、就绪等待约 2.71 毫秒、阻塞约 1,231.36 毫秒。锁等待函数耗时约 1,234.11 毫秒，依赖快照同时给出了阻塞线程。锁等待函数包含休眠和唤醒后重新排队的时间，不能把它再加到请求总时长上。这条 SQL 的主要等待发生在锁冲突期间。

## 7. 已验证的范围

### 7.1 混用连接的功能验证

在 Linux 6.18.15 和 MySQL 8.4.13 上联合运行分类器、默认服务端采集器和调度器。5 条带标签的 SQL 分别产生 5 条请求记录和 5 条 CPU 记录，逐条核对了类别和命令耗时。3 条 OLAP 在返回后恢复连接默认类别，文件中仍记为吞吐型。未带标签的命令不计入请求记录。导出后请求表和关联表均为空，写表失败、事件丢失与未完成记录均为零。

混用连接单独运行分类器时，命令返回探针仍负责恢复默认类别。专用连接只有在开启请求采集时才加载该探针。两种模式下，单独运行分类器都不创建 `request_map` 和 `context_map`。测试过程见[线程分类模块](classifier_readme.md#8-验证范围)。

### 7.2 此前的采集组合测试

以下结果来自调整连接类别恢复时机之前的测试。使用本机套接字提交带查询属性的 SQL，按以下四种配置各运行两次。

| 配置 | 验证结果 |
| --- | --- |
| 只启动分类器 | 仅固定 `thread_map`，不创建请求表 |
| 只采集请求 | 5 条带标签的 SQL 各导出一行，未创建 `cpu_map` |
| 默认采集 | 5 条 SQL 各有一条请求记录和一条 CPU 记录，包含 3 条未发生调度切换的短查询 |
| 开启全部服务端模块和调度器 | 8 条 SQL 的请求、CPU 和内部阶段记录逐条对应。行锁等待、普通文件写入分别关联到对应的更新和导出命令，两次分别有 4 条、5 条 SQL 触发了被统计的调度动作 |

每轮开启 CPU 采集的两组测试共处理 13 条带标签的命令。逐条核对后，运行、就绪和阻塞时间之和均等于命令耗时。导出后检查了请求表、线程关联表和 CPU 统计表，均无遗留记录。各模块写表失败、事件丢失、抓栈错误和未完成记录均为零。本次使用内存文件系统，未产生块设备事件。

### 7.3 此前的专项测试

在双核 QEMU 虚拟机内使用 Linux 6.18.15 和 MySQL 8.4.13，分别运行纯分类、仅请求、CPU 基础统计、默认配置、无请求的独立采样，以及各项同时开启的配置。客户端另测了只记录任务和只记录 SQL。服务端等候分类器期间停止后，临时固定路径能正常清理。

- 一轮 OPEN 混合负载完成 30 笔在线事务和 2 项分析作业。48 条 SQL 在客户端、服务端及 CPU 文件中逐条对应，运行、就绪和阻塞之和等于各自的命令耗时。导出后请求表为空。
- 使用默认采集配置运行一轮 CLOSED 连续负载，客户端 SQL、服务端请求和 CPU 统计各有 574 条记录，按 `work_id` 和 `request_id` 逐条核对一致。另用持锁连接、临时表读写和虚拟块设备读取分别检查锁依赖、普通文件和设备事件。
- 开启 binlog 的全模块测试中，48 条 SQL 均记录了解析和执行，其中 44 条进入目标取页函数，7 条进入内部事件等待函数。4 条提交命令同时记录了 binlog 同步和普通文件写入。补充的建表、索引和更新测试覆盖全部七类 MySQL 函数。
- 全模块测试中逐一核对了 8 个模块的文件行数与 `metadata.json`。写表失败、环形缓冲区丢失、抓栈错误及停止时未完成的记录数均为 0。

另用独立实验验证请求登记和回收。

- 在同一条连接上，上一条记录尚未导出时，刻意重复一次任务号和请求号。旧记录保留，写表失败计数增加 1。
- 分别填满 `request_map` 和 `context_map`，各提交一条 SQL。两次失败各计 1 次，关联失败时新建的请求记录已撤销。释放容量后，下一条 SQL 正常导出。导出结束时，请求表和 CPU 统计表均为空。
- 在一条 SQL 执行期间停止采集。该请求没有写入已完成记录，`unfinished_records` 为 1。

用户态单独验证了批次交接和写入顺序。暂停只做周期采样的线程后，逐请求线程仍完成了 500 批交接。用 `/dev/full` 模拟文件写满时，客户端导出函数报告写入失败，没有调用批量删除接口。

这些测试用于检查采集路径和数据的一致性。采集开销、长时间运行时的丢失率，以及调度方案对实际业务延迟的影响，仍需在目标实验机上测量。
