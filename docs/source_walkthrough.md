# AppSched 源码导读

本文按当前工作区的 AppSched 源码讲解。阅读时先追一笔业务，弄清各进程交换的是什么数据，再看单个模块。文末的源码索引按文件列出了入口、结构体和函数所在行。所有示例中，除注明来自 M2 的记录外，线程号和分段时长均为讲解用的假设值。

| 想弄清的问题 | 从这里开始 |
|---|---|
| 哪些程序常驻，谁先启动 | [1. 进程和启动顺序](#start) |
| 业务号、请求号、线程号如何关联 | [2. 公共数据与共享表](#identity) |
| 数据库有哪些表，任务如何生成、发送 | [3. 数据与负载](#workload) |
| 线程创建、识别、恢复及退出 | [4. 分类器](#classifier) |
| 一笔业务和每条 SQL 的耗时怎么测 | [5. 客户端采集](#client) |
| 为什么服务端先建表，各模块怎样协调删除 | [6. 服务端采集](#server) |
| 运行、就绪、阻塞和换核如何计时 | [7. CPU 采集](#cpu) |
| 锁、阶段、文件、设备、调用栈、后台和调度统计 | [8. 专项采集](#detail) |
| 谁选 CPU，谁决定时间片和抢占 | [9. 调度器](#scx) |
| 怎样从慢事务追到具体等待 | [10. 从记录复盘](#trace) |
| 如何定位配置、构建和每个符号 | [11. 工程文件](#project) · [12. 源码索引](#index) |

<a id="start"></a>

## 1. 先分清进程、线程和探针

以“修改订单配送时段”为例。用户只提出一次修改。负载程序把它作为一个 `Work`，先后向 MySQL 发出四条命令。服务端在同一条持久连接上逐条处理。每条命令执行期间，操作系统可能让该线程运行多次，中间还可能有锁等待、日志等待或排队。

```text
一笔业务 Work
    ├─ 请求 1  START TRANSACTION
    ├─ 请求 2  SELECT ... FOR UPDATE
    ├─ 请求 3  UPDATE ...
    └─ 请求 4  COMMIT
                  └─ 运行 → 睡眠 → 被唤醒 → 等 CPU → 再运行 → 返回
```

这里有三个观察尺度。客户端看整笔业务，服务端看每条命令，内核调度器看每次线程运行。一个工作线程可以先后处理很多命令，单用一个线程号无法把它们区分开。

### 1.1 谁在运行

| 程序或对象 | 在哪里工作 | 常驻期间负责什么 |
|---|---|---|
| `mysql_workload_init/init.py` | Python 用户进程 | 一次性建表、写数据，随后退出 |
| `mysqld` | 外部 MySQL 服务进程 | 监听连接、执行 SQL、管理 InnoDB 后台工作。项目不重新实现 MySQL |
| `classifier` | 服务端 C++ 父进程 | 按配置启动和回收分类子进程 |
| `mysql_classifier` | 服务端 C++ 子进程 | 装载分类 eBPF，登记已有线程，发布共享表，随后等待退出 |
| `mysql_collector` | 服务端 C++ 多线程进程 | 主线程管理请求表，各启用模块有自己的工作线程 |
| `scheduler` | 服务端 C++ 加载器 | 绑定共享表、设置策略、挂载 sched_ext，等待停止或调度器退出 |
| `workload_collector` | 负载机 C++ 进程 | 观察负载程序，导出业务和 SQL 的客户端时间 |
| `mysql_workload` | 负载机 C++ 多线程进程 | 生成工作、维护持久连接、调用 MySQL 客户端库 |
| 各个 eBPF 程序 | Linux 内核 | 指定函数、内核事件或调度回调发生时执行，处理后返回 |

`build/bin` 下有六个本项目的可执行程序。服务端和负载端可以同机，也可以分机。分机时，两端各自使用本机的 eBPF Map，三个查询属性随 MySQL 协议传输。应用、分类器、采集器和调度器之间没有另一条专门同步线程类别的网络连接。

**三个容易混淆的“线程”**　负载端的 `worker` 负责发 SQL。MySQL 的连接工作线程执行 SQL。采集器的 `cpu` 等线程负责把结果写到文件。CPU 每次切换触发的是内核里的 BPF 回调，采集线程不用为每一次切换醒来，也没有专门的用户线程管理每个 DSQ。

### 1.2 完整采集时的启动顺序

1. 先准备数据库、账号和数据，启动目标 MySQL 实例。给各程序的实例参数必须指向同一台机器上的同一个 mysqld。负载端通过 TCP 访问它。
2. 服务端启用 `mysql.request.enabled` 时，先启动 `mysql_collector`。它创建并固定 `request_map`，打印等待分类器的消息。此时继续启动分类器，不能等采集器完全就绪后才启动分类器。
3. `classifier` 启动 `mysql_classifier`。子进程发现请求表，绑定它，加载探针，补登记已有线程，公布 `context_map` 和 `thread_map`。服务端采集器随后启动启用的各项采集。
4. 等待“服务端采集已就绪”。如果开启了调度统计，这时对应统计表已经创建。使用 AppSched 的实验再启动 `scheduler`，使用默认调度的对照组跳过它。
5. 客户端的 `workload_collector` 挂好探针后，再启动 `mysql_workload`。客户端与服务端采集器建议显式传入同一实验编号，例如 `R01`，以便数据配对。
6. 正常收尾先等负载停止提交、执行完队列中已接收的业务。客户端采集器可在负载退出后停止。服务端建议先卸载调度器，再停分类器，使请求不再新增，最后停止服务端采集器导出余下数据。不要在有请求执行时提前去掉返回探针。

**只要分类与调度时**，可以直接启动分类器，再启动调度器。此时分类器不创建请求跟踪表。只计客户端 P99 时加上客户端采集器即可。若分类器已按这种方式启动，事后打开服务端请求采集需要按上面的顺序重新启动相关程序。开关在加载前决定。

### 1.3 读 BPF 源码需要知道的四个动作

- `open` 打开嵌入程序的 BPF 对象，用户态可设置 `rodata`、绑定现有 Map、关闭某些程序或 Map 的自动加载。
- `load` 将程序与所需 Map 交给内核。通过校验后，程序还需要绑定到具体事件。
- `attach` 建立挂载关系。`uprobe` 在指定用户函数入口触发，`uretprobe` 在其返回时触发。`tp_btf`、`raw_tp` 观察内核事件。`fentry/fexit` 观察内核函数进出。`struct_ops` 让内核调用项目的调度函数。
- `detach/destroy` 解除挂载、释放对象引用。固定到 bpffs 的表还有路径引用。解除固定只删除该路径，其他进程已持有的引用仍可使用。

<a id="identity"></a>

## 2. 贯穿全项目的编号和数据结构

### 2.1 先看一笔真实业务

上次实验的 [原始记录](../results/load_calibration_kvm/records.tar.gz) 中，`records/reference/results/M2_mysql_workload/work.jsonl` 有下面这一行。为方便阅读调整了排版。

```json
{
  "work_id": 48169,
  "business_type": 1,
  "task_type": 3,
  "submit_ns": 259982477039,
  "begin_ns": 259982496605,
  "end_ns": 259983330248,
  "request_count": 4,
  "state": "SUCCESS"
}
```

这笔交易从提交到完成共 **853.209 微秒**。提交后等工作线程领取用了 **19.566 微秒**，从开始执行到业务结束用了 **833.643 微秒**。同一组的 `work_id=48167` 是一份报表，发了 30 条 SQL，总耗时 62.808389 毫秒。

M2 的 `metadata.json` 显示只开了 `collect_work`。因此这两笔业务的总时间与请求数有原始记录，下面用于解释的服务端 TID、每条 SQL 的分段耗时不能从这份记录中还原。

| 编号 | 谁产生 | 有效范围 |
|---|---|---|
| `order_id` | 初始化数据中的订单主键 | 一笔订单可以被多次查询和修改 |
| `work_id` | 负载进程的 `Run::next_id` | 一次运行从 1 开始，OLTP 与 OLAP 共同分配。重启后可重复 |
| `request_id` | `execute_request` | 每个 Work 内从 1 开始，成功绑定一次查询属性后递增一次 |
| `business_type` | `Task.business_type` 对应业务组 | 1 是 OLTP，2 是 OLAP，发送给服务器 |
| `task_type` | `TaskType` | 客户端具体业务。例如 3 是修改配送时段，6 是按分类统计。这个值没有随 SQL 发送 |
| `tid` | Linux | 目标线程号。服务端使用执行 SQL 的线程号。线程退出后号码可以被复用 |
| `THREAD_ID` | MySQL Performance Schema | MySQL 内部编号。用 `THREAD_OS_ID` 找到 Linux TID |
| 实验编号 | 采集器接受的参数或名称加时间 | 跨轮合并结果时应作为最外层键。当前假定每轮一个负载进程 |

### 2.2 common 下的五个文件

| 文件 | 定义和实际用途 |
|---|---|
| [task.h](../common/task.h) | `app_type` 取 `APP_UNKNOWN=0` 或 `APP_MYSQL=1`。`task_class` 取 `TASK_DEFAULT=0`、`TASK_LATENCY=1`、`TASK_THROUGHPUT=2`。`appsched_thread_info` 只有两个 32 位字段 `app_id` 和 `task_class` |
| [thread_map.bpf.h](../common/thread_map.bpf.h) | 定义线程表的键、值、容量。分类器、调度器都包含这个头文件 |
| [mysql_request.h](../common/mysql_request.h) | 定义 `mysql_business_type`、`request_context`、`request_key` 和 `REQUEST_CAPACITY=65536` |
| [mysql_context.bpf.h](../common/mysql_context.bpf.h) | 定义 `context_map`，用 TID 找到当前 SQL 的完整键 |
| [mysql_session.h](../common/mysql_session.h) | `MySQLSession` 构造时从 YAML 读账号、套接字和密码环境变量名，`db` 用智能指针持有本机查询连接。`query(sql, read)` 执行查询、取完整结果、逐行调用回调，随后释放结果。用于已有线程登记、锁依赖和后台采样 |

`request_context` 是负载准备发出的三个属性，在内存中依次为 `work_id:u64、request_id:u32、business_type:u32`。`request_key` 是服务端用于保存记录的键，在内存中依次为 `tid:u32、request_id:u32、work_id:u64`。两种结构都是 16 字节，含义与字段顺序不同。协议发送的是命名属性，接收方逐个读取。业务类型保存在请求记录的值中。

### 2.3 三张核心表

假设第 48169 笔业务由 MySQL 工作线程 7421 处理，目前正在执行第 3 条 SQL。

```text
thread_map[7421]  →  {app_id=APP_MYSQL, task_class=TASK_LATENCY}

context_map[7421] →  K = {tid=7421, request_id=3, work_id=48169}

request_map[K]    →  {begin_ns, end_ns=0, business_type=1, task_class=1}

cpu_map[K]        →  如果发生过切出，保存 CPU 分段统计
lock_map[K]       →  如果进入过指定锁等待函数，保存累计时间
```

| 内核 Hash 表 | 创建和发布 | 谁写 | 谁读和回收 | 容量 |
|---|---|---|---|---:|
| `thread_map` | 分类器 | 用户态补登记，分类 BPF 在连接、命令和线程事件中更新 | 调度器按目标 TID 读取，线程退出探针删除 | 16,384 |
| `context_map` | 启用请求跟踪的分类器 | 分类 BPF 在 SQL 入口写，返回或退出时删 | 逐请求探针和可选调度统计读取 | 16,384 |
| `request_map` | 服务端采集器 | 分类器挂载的命令探针调用采集模块的内联函数写起止时间 | CPU 模块读起点，采集主线程确认批次完成后删除 | 65,536 |

核心区别在于**当前关联**和**尚未导出的历史记录**。同一连接工作线程按顺序处理命令。第 3 条返回后，`context_map[7421]` 消失，第 4 条开始时可立即填入新键。第 3 条和第 4 条的 `request_map` 记录可以同时存在，等下一批导出。没有给一个 TID 存多条并发执行的请求，也没有服务端事务表。这种做法依赖当前连接模型和串行执行的假设。

### 2.4 多个进程如何真正共用一张表

同一个头文件只能保证布局相同。创建同名 Map 也可能得到两个独立的内核对象。项目通过固定路径和文件描述符共享同一个对象。令 `D=/sys/fs/bpf/appsched-<mysqld进程号>`，其中根路径可配置。

| 路径 | 创建方 | 用途 |
|---|---|---|
| `D/thread_map` | 分类器 | 发布线程类别，也是分类器完成初始化的信号 |
| `D/context_map` | 分类器 | 按 TID 找当前请求，按需创建 |
| `D/request_errors` | 分类器 | 固定分类 BPF 的 `.bss`，采集器读取键 0 处的写表错误计数 |
| `D-requests` | 服务端采集器 | 请求总表。注意它与 D 同级 |
| `D-stats` | 调度统计采集线程 | 每 CPU 的调度统计 |
| `D-decisions` | 调度统计采集线程 | 按 SQL 记录调度动作，要求同时启用请求跟踪 |

创建者用 `bpf_obj_pin` 或 `bpf_map__pin` 发布对象。使用者用 `bpf_obj_get` 获得 fd，在 BPF 对象加载前调用 `bpf_map__reuse_fd` 绑定。后面写入的内容对持有这张表的程序直接可见。读取线程分类不需要每次调用另一个进程。

`BPF_NOEXIST` 要求键原先不存在，适合新登记。`BPF_EXIST` 只更新已有行，适合完成记录。`BPF_ANY` 可新增也可覆盖，适合分类变更。容量限制约束同时留在表里的行数，包括已完成但还未导出的记录。

<a id="workload"></a>

## 3. 数据库初始化与负载生成

### 3.1 mysql_workload_init 只在准备数据时运行

[dataset.sql](../mysql_workload_init/dataset.sql) 创建四张 InnoDB 表。数据库 `sched_database` 和可访问它的账户需要事先存在。程序不创建账号，也不负责启动 MySQL。

| 表 | 列、索引及关联 | 访问方式 |
|---|---|---|
| `customers` | 主键 `customer_id`，另有 `customer_name、region` | 为订单提供合法客户。查最近订单直接查 orders |
| `products` | 主键 `product_id`，另有 `product_name、category_id、price` | 查商品名和商品类别 |
| `orders` | 主键 `order_id`，外键 `customer_id`，另有 `order_time、status、delivery_slot、total_amount、updated_at` | `customer_orders(customer_id,order_time,order_id)` 支持按客户找最近订单。`order_date(order_time)` 支持按日期范围筛选 |
| `order_items` | 联合主键 `(order_id,line_no)`，`order_id、product_id` 分别是订单和商品外键，另有 `quantity、unit_price` | 一笔订单多行商品，成交单价独立保留。做销售额分析时使用成交价 |

[init.py](../mysql_workload_init/init.py) 使用 Python 的 `ctypes` 调用项目内的 `libmysqlclient.so.24`。`ROOT` 指项目根目录，`BATCH=1000` 控制每次组织多少个编号。批量构造 INSERT 和提交数据库事务是两个不同操作。

1. `main` 从 `--config` 读 MySQL 连接，从 `--dataset` 读数据规模。`connect` 初始化客户端并连接到目标库，最后由 `finally` 关闭。
2. `initialize` 逐条调用 `execute` 执行建表 SQL。`has_rows` 使用 `SELECT 1 ... LIMIT 1` 检查四张表，有数据就停止导入，避免重复叠加。随后开启一个事务生成数据，完成后提交。表结构在此事务之前创建。
3. `batches` 分段生成连续编号，`create_catalog` 先批量插入客户，再插入商品并返回以商品号为下标的价格表 `prices`。价格用整数分计算，`money` 格式化成两位小数。
4. `create_orders` 按历史和近期划分订单。为每笔订单随机选客户、日期、时段和若干不同商品，数量为 1 至 5，先累计订单总额，每批先插入订单头再插入明细。主随机源使用 `seed`，配送时段独立用 `seed+1`。
5. [默认数据集](../config/mysql_workload_init.yaml) 有 10,000 个客户、1,000 种商品、20 个品类和 100,000 笔订单，每笔 1 至 5 行。截止日期为 2026-01-01，不含当天。过去 365 天内，前 335 天分布 75,000 笔已完成订单，最近 30 天有 25,000 笔，每五笔中 3 笔已付款、1 笔待付款、1 笔已取消。可循环修改的已付款订单有 15,000 笔。

状态码 0、1、2、3、4 分别表示待付款、已付款、已发货、已完成、已取消。初始化逻辑没有产生状态 2。配送时段 1、2、3 对应上午、下午、晚间。当前基准只改变配送时段，不消耗可更新的订单集合。

### 3.2 负载端的六个核心对象

把 `Task` 看成“一种业务的定义”，`Work` 看成“本次具体要执行的那一笔业务”。其余对象分别负责配置、线程及队列。

| 定义 | 字段怎样使用 |
|---|---|
| [workload.h](../mysql_workload/workload.h) 的 `Task` | `name` 对应配置名，`business_type` 是业务大类，`task_type` 是具体业务编号，`execute` 是可调用的 C++ 函数指针 |
| 同文件的 `Work` | `tags` 传业务号、请求序号和类别，`task` 指向 Task，`target` 存客户号、订单号或报表起始日，`range_days、batch_days` 指定整份报表和每条 SQL 所覆盖的天数 |
| [runner.h](../mysql_workload/runner/runner.h) 的 `Load` | `type、workers、tasks` 决定任务组、连接数和比例表。`rate、capacity` 是固定速率模式下的发送速率与等待队列容量。`range_days、batch_days` 属于报表 |
| 同文件的 `Plan` | `open` 选择到达模式，`seed` 控制随机序列，`seconds` 为预热加正式时长，`loads` 存一组或两组 Load |
| [runner.cpp](../mysql_workload/runner/runner.cpp) 的 `Order、Group` | `Order{id,customer}` 是轻量候选行。Group 的 `load、random、clients` 保存计划、随机数源、持久连接。`orders、paid、next_paid` 用于在线选目标。`first_day、last_start` 限定报表日期。`issued` 统计生成数，`mutex、ready、queue、done` 管理队列与同步 |
| 同文件的 `Run` | `open、start、deadline` 管理模式和整个提交时段，`next_id` 原子分号，`failed` 传递失败，`fail` 仅首次报告错误并通知停止生成 |

### 3.3 从 YAML 到一条可以发送的业务

[runner/main.cpp](../mysql_workload/runner/main.cpp) 的 `main → read_plan → read_load` 构造计划，最后调用 `run_workload`。

- `tasks[]` 固定登记六种业务，包含 YAML 名称、业务大类、编号和实际函数。`positive` 检查要求为正的数量参数。
- `read_plan` 决定 OLTP、OLAP 或 MIX，决定 OPEN 或 CLOSED。它将预热与正式时间相加，运行期间没有重建连接或清空采集表的分界事件。分析数据时要另行排除预热。
- `read_load` 根据业务名称和大类查任务。50、30、20 的占比转换为带 50、30、20 个对应 Task 指针的 100 项数组。MIX 只覆盖两组连接数，速率和每组内部的比例仍取自各自配置。
- `run_workload` 为每组建立指定数量的持久 TCP 连接。`load_targets` 用本组第一条连接提前查询参数，直接调用 `query`，这些准备查询没有三个业务标签。
- 在线组读取 `status <> 3` 的订单号和客户号。若启用更新，再收集 `status=1` 的订单号并只在启动时打乱一次。分析组查询已完成订单的最早和最晚日期，限制报表起始日，使完整区间落在已有历史数据内。
- `select_oltp_target` 为查询随机选一笔候选订单，取该行客户号或订单号。因而查状态时，近期订单更多的客户被抽中的机会也更大。修改业务沿 `paid` 循环取号，走到末尾回到下标 0。
- `make_work` 每生成 100 个任务重新打乱一次比例表。它从两组共用的 `next_id` 取出一个业务号，把 `request_id` 初始化为 0。分析组随机选起始日。随机序列由 `seed + 业务大类` 派生。
- 一条连接对应一个 `worker`。多个线程通过 `shared_future` 等待统一开始信号。工作线程调用 `mysql_thread_init`，再循环执行 `take_work → work_begin → task->execute → work_end`，退出前调用 `mysql_thread_end`。业务异常时先写失败结束标记，交给 `Run::fail` 处理。

### 3.4 OPEN 与 CLOSED 究竟差在哪里

| 行为 | OPEN | CLOSED |
|---|---|---|
| 谁创建下一笔 | 主线程 `submit` | 空闲的工作线程在 `take_work` 内自己创建 |
| 提交依据 | 事先确定的时间表 | 上一笔已执行完 |
| 等待地点 | 每个 Group 有一个 `deque<Work>` | 不经过这条等待队列 |
| 负载受什么控制 | 速率决定到达量，连接数限制并发 | 连接数和执行速度共同决定提交量 |
| 截止时 | 停止新提交，`done=true` 唤醒消费者排空已接收的任务 | 领任务前检查截止时刻，已开始的一笔继续执行 |

OPEN 的 `next_arrival` 使用从启动算起的绝对时间。第 n 项下标从 0 开始，周期 T 对在线是一秒，对分析是一分钟，速率为 R。

```text
到达偏移 = (n 整除 R) × T + ((n 对 R 取余) × T 整除 R)
```

`submit` 选两组中计划时间更早的一组，`sleep_until` 等到该时刻，再生成一项。以每秒 3,200 笔在线事务、每分钟 660 份报表为例，在线间隔约 312.5 微秒，报表间隔约 90.91 毫秒。主线程晚醒时会尽快追上计划。`work_submit` 标的是实际尝试提交时间，计划到实际的迟到未包含在普通响应时间里。

提交时在组锁内先调用 `work_submit`，成功才入队、释放锁并通知一个消费者。队列已满或实际时间已超截止，仍保留 `REJECTED` 记录。消费者取出任务后立即释放组锁，执行 SQL 时其他连接可以并行工作。`Clock` 是 C++ 的稳定时钟，`Ns` 是纳秒时长类型。两组的等待队列是 C++ 对象，和调度器中的线程 DSQ 相互独立。

### 3.5 在线与分析业务实际执行什么

[oltp.h](../mysql_workload/oltp/oltp.h) 和 [olap.h](../mysql_workload/olap/olap.h) 声明业务函数。[oltp.cpp](../mysql_workload/oltp/oltp.cpp) 和 [olap.cpp](../mysql_workload/olap/olap.cpp) 组织 SQL。

| TaskType 编号 | 函数 | 正常执行路径 |
|---:|---|---|
| 1 | `query_order_status` | 按客户查询最近订单。先按时间倒序，同一秒按订单号倒序，取第一行 |
| 2 | `query_order_detail` | 用订单号连接订单、明细和商品三表，按明细行号返回每件商品 |
| 3 | `update_delivery_slot` | 开事务，锁住已付款订单并读时段，按 `原值 % 3 + 1` 更新，检查影响一行，再提交。中间失败会尝试回滚，回滚本身也会走 SQL 请求接口 |
| 4 | `sales_summary` | 按日汇总订单金额。直接读订单头，避免连接多行明细造成重复累计 |
| 5 | `product_sales` | 连接明细，按日、商品汇总数量 |
| 6 | `category_sales` | 再连接商品表，按日、类别汇总销量和成交金额 |

后三种都调用 `run_report`。它只处理已完成订单，按左闭右开的日期段串行查询。30 天、每次 1 天产生 30 条 SQL，每次 7 天则是 5 条，最后一次仅 2 天。任务结束代表所有分段查询均返回，程序没有把分段结果合成为面向用户的报表文件，也没有显式把 30 条查询包进同一数据库事务。

**版本边界**　主工程的 `TaskType` 只到 6。前一轮新订单和付款登记使用归档中 `records/harness/orders.py` 生成的临时副本，编号为 7、8。当前仅修改正式 YAML 无法启用这两种任务。

### 3.6 三个属性如何到达 MySQL

[mysql_client.h](../mysql_workload/mysql_client.h) 用 `Connection` 和 `Result` 包装数据库连接和结果集，离开作用域时分别调用 `mysql_close`、`mysql_free_result`。[mysql_client.cpp](../mysql_workload/mysql_client.cpp) 有三层调用。

1. `connect_mysql` 调用 `mysql_init`、`mysql_options`、`mysql_real_connect`，指定经典 TCP 和 `CLIENT_QUERY_ATTRIBUTES`，并检查服务端能力。连接在任务之间复用。
2. `execute_request` 为本次 SQL 准备 `MYSQL_BIND values[3]`。`business_type` 为 4 字节，`work_id` 为 8 字节，`request_id` 为 4 字节，都按无符号整数发送。`mysql_bind_param` 成功才推进请求序号，随后调用客户端 `request_begin`。
3. `query` 调用 `mysql_real_query` 发送命令，`mysql_store_result` 收齐结果。没有返回行的 UPDATE、COMMIT 可以正常成功。`execute_request` 随后调用 `request_end`，成功传 0，查询异常时传 MySQL 错误码并重新抛出。

事务号 48169 的 4 条命令对应 `(1,48169,1)` 至 `(1,48169,4)`，这里按发送顺序列出业务类型、任务号、请求号。服务器根据属性区分 OLTP 和 OLAP，即使两者都是 SELECT 也能分类。代码没有分析 SQL 文本长短。当前识别依赖客户端配合传递约定的属性。

<a id="classifier"></a>

## 4. 分类器怎样把业务映射到线程

报表连接刚建立时按响应型调度。首条带标签的报表 SQL 到达后，分类器把线程设为吞吐型。专用连接在命令返回时保留类别，下一次唤醒即可按吞吐型调度。一份报表的 30 条 SQL 都会核对标签，只有类别改变时才写线程表。

### 4.1 公共入口与 MySQL 加载器

[classifier.cpp](../classifier/classifier.cpp) 的 `main` 读取 [classifier.yaml](../config/classifier.yaml) 的 `classifiers` 列表。程序路径相对于 `/proc/self/exe` 指向的可执行文件目录，模块配置相对于入口配置所在目录。`start_classifier` 通过 `fork` 建子进程，子进程恢复信号接收后 `execl` 运行 `mysql_classifier`。父进程用 `children` 保存子进程号，`sigwait` 等待停止和子进程退出通知，`waitpid` 回收已退出的进程。普通 SQL 的处理不经过父进程。

[mysql_classifier.h](../classifier/mysql/mysql_classifier.h) 的 `mysql_type` 与 `mysql_business_type` 共享下标空间。`mysql_config` 里只有 `pid`、`track_requests`、`dedicated_connections`、`classes[10]`。`classes` 将业务或角色转换成调度类别，在加载时填入 BPF 只读区。当前没有规则 Hash 表或运行时规则刷新线程。

| 下标 | 规则 | 当前配置 | 实际应用的时刻 |
|---:|---|---|---|
| 0 | UNKNOWN | DEFAULT | 未识别 MySQL 线程 |
| 1 | OLTP | LATENCY | 识别到在线命令 |
| 2 | OLAP | THROUGHPUT | 识别到报表命令 |
| 3 | ACCEPTOR | LATENCY | 已有主监听线程 |
| 4 | CONNECTION | LATENCY | 新建或接手连接、无标签命令、混用连接的命令返回 |
| 5 | REDO | LATENCY | 日志写入、刷盘、写入通知、刷盘通知四种线程 |
| 6 | LOG | DEFAULT | 其他日志工作，如检查点 |
| 7 | FLUSH | DEFAULT | 数据页刷新 |
| 8 | PURGE | DEFAULT | 历史版本清理及相关工作线程 |
| 9 | IO | DEFAULT | 数据页 I/O 线程 |

[mysql.cpp](../classifier/mysql/mysql.cpp) 中的 `main` 完成下面的步骤。

| 顺序 | 函数或操作 | 做了什么 |
|---|---|---|
| 1 | `read_config` | 读取 [mysql_classifier.yaml](../config/mysql_classifier.yaml) 中的 PID 文件和十项规则，将字符串转成整数。`mysqld_path` 是挂探针的二进制，PID 是要观察的实例 |
| 2 | `signalfd、pidfd_open` | 分别等待停止信号和目标 mysqld 退出。它们不处理 SQL 数据 |
| 3 | `mysql_bpf__open → configure_bpf` | 尝试打开 `D-requests`。存在时复用请求表并设 `track_requests=1`。不存在时禁止自动创建 `context_map、request_map` 和请求错误计数的 `.bss`。监听状态 `accepting` 仍在 `.data` 中 |
| 4 | `mysql_bpf__load → attach_probes` | 先挂线程退出、改名和创建事件，再挂连接分配、接手连接、命令入口和按需启用的返回探针。专用连接未开启请求采集时不加载命令返回程序。成对的探针先挂返回端，减少有开始无结束的机会 |
| 5 | `register_existing_threads` | 查询已有 MySQL 线程，补齐实时探针尚未登记的 TID |
| 6 | `pin_maps` | 先按需发布 `request_errors、context_map`，最后发布 `thread_map` |
| 7 | `wait_for_exit` | `poll` 等待进程退出或停止信号。随后解除探针、删除固定路径并释放描述符 |

`check` 把负错误码转成有操作名称的异常，`checked_link` 检查挂载句柄，`attach_uprobe` 传入可执行文件、具体符号和是否在返回点触发。加载器中的三个长字符串是 MySQL C++ 函数编译后的符号名，分别对应 `Per_thread_connection_handler::add_connection`、`thd_prepare_connection`、`dispatch_command`。代码用 `pid=-1` 按可执行文件挂载，探针内部再筛选实例。

### 4.2 已有线程在用户态补登记

[mysql_init.cpp](../classifier/mysql/mysql_init.cpp) 的 `register_existing_threads` 通过 `MySQLSession` 执行一次查询。

```sql
SELECT THREAD_OS_ID, NAME
FROM performance_schema.threads
WHERE THREAD_OS_ID > 0
```

`mysql_thread_type` 识别完整的 MySQL 线程名。`thread/sql/main` 是主线程，`thread/sql/one_connection` 是连接工作线程。它先匹配四种 Redo 专用名，再把其余 `thread/innodb/log_` 前缀归为 LOG，另外匹配页面刷新、清理工作和 I/O。

用户态用 `BPF_NOEXIST` 写 `thread_map`。探针已分类的 TID 会得到 `EEXIST`，不覆盖。刚写入后再用 `tgkill(pid,tid,0)` 检查该线程是否仍属于目标进程，已退出时撤销登记。这里信号号为 0，不会终止线程。启动前已经开始的 SQL 无法回溯其入口，这次查询只能提供线程角色。

### 4.3 运行中由哪些事件改变类别

[mysql.bpf.c](../classifier/mysql/mysql.bpf.c) 中，`current_mysql_tid` 取 `bpf_get_current_pid_tgid()` 的高 32 位校验进程号，低 32 位是当前 TID。`set_class(tid,type)` 查 `config.classes[type]`，类别相同直接返回。首次登记或发生变化才用 `BPF_ANY` 更新 `thread_map`。开启请求跟踪时，写表失败会累加 `insert_failures`。

| 事件 | 代码入口 | 实际动作 |
|---|---|---|
| 主线程进入连接分配函数 | `accept_begin` | 仅当 TID 等于目标进程号，才将本实例的 `accepting` 设为真 |
| 内核创建线程 | `new_thread` | 检查新线程的 tgid。若主线程正在分配连接且父 TID 是主线程，则提前登记 CONNECTION。其他新线程先记 UNKNOWN |
| 分配连接函数返回 | `accept_end` | 清除 `accepting`。这是一个针对当前主监听模型的布尔标记 |
| 工作线程开始准备连接 | `connection_begin` | 当前 TID 设为 CONNECTION，覆盖线程缓存复用等路径。复用时可能没有新的 fork 事件 |
| Linux 线程改名 | `rename_thread` | 取最多 16 字节的内核线程名，`background_type` 只对已知 InnoDB 名称更新分类，普通改名不覆盖当前业务 |
| 进入命令分发 | `request_begin` | 检查 COM_QUERY，读三个属性，按业务设置类别，满足条件时建立请求记录 |
| 命令分发返回 | `request_end` | 采集开启时按 TID 结束请求。仅混用连接恢复 CONNECTION |
| Linux 线程退出 | `thread_exit` | 收尾尚未结束的当前请求，删除 `thread_map[tid]`。此处结束时间代表线程退出，不代表业务成功 |

`background_type` 处理运行期短名称。`ib_log_writer、ib_log_flush、ib_log_wr_notif、ib_log_fl_notif` 对应 REDO。其余 `ib_log_` 对应 LOG，`ib_pg_flush` 对应 FLUSH，`ib_srv_purge、ib_srv_wkr` 对应 PURGE，`ib_io_` 对应 IO。初始化查的是 Performance Schema 的长名称，改名事件读的是 Linux 的短名称。两条路径分别补足已有线程和运行时的新线程。

**接收新连接与处理下一条 SQL 分开理解。** 主监听线程接到新 TCP 连接时会参与分配工作线程。已经建立的持久连接以后发送 SQL，由该连接的工作线程继续处理。主监听线程不会在每条 SQL 到达时重新挑一个工作线程。新建时可以提前确定“这是连接线程”，此时通常还没有本条 SQL 的业务标签。

### 4.4 内核里的 eBPF 怎样读 MySQL 进程的参数

[mysql.bpf.h](../classifier/mysql/mysql.bpf.h) 描述 MySQL 8.4 在当前 Linux x86-64 目标上的用户态内存布局。

- `mysql_query` 对应普通命令载荷。`sql、length` 描述文本，`parameters、parameter_count` 指向属性数组及元素数。当前只使用后两项做业务判断。
- `mysql_param` 对应单个属性。`is_null、type、is_unsigned` 是属性标志，`value、length` 是值地址与长度，`name、name_length` 是名称地址与长度。保留部分未参与判断的字段，是为了让后续字段处于正确偏移。
- `request_begin` 暂时禁止抢占，调用 `classify_request` 读取标签并登记请求，返回 MySQL 前恢复抢占。`classify_request` 用 `PT_REGS_PARM3` 取得命令编号，普通查询 `COM_QUERY=3`。`PT_REGS_PARM2` 得到 `COM_DATA*`，它是用户进程地址。寄存器只给出了指针，还要通过 `bpf_probe_read_user` 复制指向的内容。
- `read_tags` 最多处理三个属性。若总数超过三个，直接返回。循环按名称长度分组，再调用 `read_integer` 检查实际名称、非空、类型和字节数。`MYSQL_TYPE_LONG=3` 表示 4 字节，`MYSQL_TYPE_LONGLONG=8` 表示 8 字节。字段可换序。当前未按 `is_unsigned` 额外过滤。
- 只分类时找到 `business_type` 即可。开启跟踪后，还要获得非零的 `work_id、request_id` 才建表。有合法业务类别却缺少编号时仍可分类，无法逐请求采集。属性缺失或业务类型未知时，入口不做该次业务覆盖。

这些结构依赖目标 MySQL 的函数签名、编译符号和用户空间布局。项目的内核 CO-RE 字段适配不能替 MySQL 校正用户态结构。当前没有实现通过 SQL 文本识别任意客户端，也没有在预处理语句执行协议上复制这条路径。

### 4.5 谁负责写 request_map

采集模块定义 [request.h](../collector/mysql/request/request.h) 和 [request.bpf.h](../collector/mysql/request/request.bpf.h)。其中两个 `static inline` 函数被编进分类 BPF，复用已经解析过参数的 `dispatch_command` 探针。服务端采集器创建、输出和删除请求表，分类探针在事件发生时更新它。这是源码中两个目录都能看到 `request_map` 的原因。

`request_stats` 有四个字段。`begin_ns` 在命令入口读时间，`end_ns` 初始为 0，`business_type` 记录应用标签，`task_class` 保留本条命令进入时选择的调度类别。这里没有客户端成功标记，执行成败要看客户端记录。

```text
入口 collect_request_begin
    K = {tid, request_id, work_id}
    新建 request_map[K]，把 end_ns 留为 0
    新建 context_map[tid] = K
    如果创建当前关联失败，回收刚创建的请求，记录写表错误

返回 collect_request_end
    从 context_map[tid] 找 K，取得 request_map[K] 的值
    暂时禁止抢占，读取结束时间
    删除 context_map[tid]
    把结束时间写入 request_map[K].end_ns，恢复抢占

返回 request_end
    专用连接保留业务类别，混用连接恢复默认类别
```

先建请求再公布关联，可以保证 CPU 模块首次看到关联时已经有起点。结束时从读取时间到撤销关联、标记完成期间保持禁止抢占，避免调度探针在结束时间之后又给这条请求记一次运行起点。命令返回后线程仍然存活，`thread_map` 保留。

<a id="client"></a>

## 5. 客户端怎样测整笔业务和单条 SQL

### 5.1 负载程序只留观测点

`work_submit、work_begin、work_end` 在 [runner.cpp](../mysql_workload/runner/runner.cpp)，`request_begin、request_end` 在 [mysql_client.cpp](../mysql_workload/mysql_client.cpp)。它们是有明确参数的短函数，通过 `WORKLOAD_PROBE` 宏使用 `extern "C"`、`noipa` 或 `noinline` 和带参数的 `nop` 保留可挂载入口。CMake 将这些符号导出。实际取时间、建表、写文件都在采集端完成。

客户端的五个探针全部挂在函数**入口**。其中 `request_end` 是负载程序主动调用的结束标记。服务端分类器同名的 `request_end` 是挂在 MySQL 命令函数返回点的 uretprobe。两端名字相同，观测边界不同。

### 5.2 客户端两张独立的 Hash 表

[workload_collector.h](../collector/mysql_workload/workload_collector.h) 中定义的键和值，与 [work.bpf.c](../collector/mysql_workload/work.bpf.c)、[request.bpf.c](../collector/mysql_workload/request.bpf.c) 一一对应。两张表容量各为 65,536，均由客户端采集器按开关独立加载。

| 表 | 键 | 值 |
|---|---|---|
| `client_work_map` | 64 位 `work_id` | `work_stats` 保存 `submit_ns、begin_ns、end_ns、business_type、task_type、request_count、state` |
| `client_request_map` | `client_request_key{work_id,request_id,reserved}`，末字段固定为 0，保证键布局和内容一致 | `client_request_stats{begin_ns,end_ns,error}`。错误码 0 表示成功，结束时间 0 表示尚未完成 |

`work_state` 有四种取值。`work_submit` 新建 PENDING 或 REJECTED 记录，`work_begin` 补开始时间，`work_end` 复制整条记录、填写结束时间、请求数和 SUCCESS 或 FAILED 后以 `BPF_EXIST` 替换。被拒绝的任务没有执行，输出的开始、结束时间为 null。SQL 表由 `request_begin` 新建，`request_end` 将起点、终点和错误码一起替换进去。

### 5.3 用户态怎样加载、输出和回收

[workload_collector.cpp](../collector/mysql_workload/workload_collector.cpp) 的 `main → collect` 读取配置。`attach` 按 BPF 程序同名符号挂到 `executable` 指定的文件。先挂结束点，再挂开始点。挂载使用 `pid=-1`，同一机器上多份相同二进制同时从 1 编号会互相干扰。

- 仅启用一个开关时，主线程处理该表。两个同时开，`std::async` 处理任务表，主线程处理 SQL 表。两个都关直接返回。
- `export_loop` 周期调用 `export_completed`。`write_work` 跳过 PENDING，`write_request` 跳过 `end_ns=0`。成功输出后才批量删除。停止时先解除该对象的探针，再导出最后一批。导出异常时 `keep_map` 尝试将该表固定到 bpffs，保留现场。
- 结果位于 `<编号>_mysql_workload/work.jsonl` 和 `request.jsonl`。`metadata.json` 记录启用开关、写表失败数与结束时未完成数。每行是一个 JSON 对象，哈希表扫描顺序没有时间含义。

任务总耗时取 `end_ns - submit_ns`，排队取 `begin_ns - submit_ns`，执行阶段取 `end_ns - begin_ns`。单条客户端 SQL 从绑定完属性到收齐结果或失败，包含客户端库和网络耗时。服务端只观测 `dispatch_command` 的执行区间。两者的差值还包含命令读取、协议处理和客户端动作，不能直接叫作网络延迟。

<a id="server"></a>

## 6. 服务端如何组织多个采集模块

### 6.1 主线程从哪里开始

从 [mysql_collector.cpp](../collector/mysql/mysql_collector.cpp) 的 `main → collector::collect` 进入。主线程负责请求总表。子模块共享只读的已完成请求批次，每个启用的模块有一个 C++ 线程，分别持有探针、自己的表和输出文件。`block` 的两套探针共用一个工作线程。模块间不会互相扫描对方的统计表。

1. 读 [collector.yaml](../config/collector.yaml)。按请求采集 CPU、锁、阶段、阻塞栈或请求线程文件操作，需要 `request.enabled=true`。仅设备事件、后台采样或全局调度统计可以独立运行。没有选中服务端项目时直接返回。
2. `Experiment` 建立服务端输出目录。`mysql_pid` 读目标实例进程号，`Server::Server` 确定共享路径。启用请求采集时，若发现已有 `thread_map` 就报告启动顺序错误。否则 `PinnedMap::PinnedMap` 构造函数调用 `bpf_map_create`、`bpf_obj_pin` 建立请求表。
3. 等分类器发布 `thread_map`，再打开 `context_map` 和 `request_errors`。只在后台采样或查询锁依赖时初始化 MySQL 客户端库。其他模块主要读取探针记录。
4. 按 `modules[]` 配置为启用项创建线程，`pthread_setname_np` 设置线程名。其入口依次可能是 `collect_cpu、collect_lock、collect_io、collect_stages、collect_offcpu、collect_background、collect_scheduler`。哪个先完成初始化由实际执行决定。
5. 主线程等到 `ready == threads.size()`，输出就绪信息，进入 `collect_requests`。结束后 `join` 所有线程，汇总每模块的 `Counts`，写 `metadata.json`。出错时 `fail` 保存首个异常并唤醒等待线程。批次导出失败且还有请求键时，会尝试保留共享请求表。

### 6.2 这些 C++ 对象如何协同

[mysql_collector.h](../collector/mysql/mysql_collector.h) 中定义协调结构。它们位于采集器用户进程内存中，和内核的 BPF Map 分开。

| 类型 | 字段与职责 |
|---|---|
| `Batch` | `keys[i]` 和 `rows[i]` 分别是一条完成命令的键和 `request_stats`。`last` 表示退出前最后一批 |
| `Counts` | `records` 为本模块写入的各文件总行数，`failures` 为写表失败，`dropped` 为丢事件，`stack_errors` 为抓栈失败，`unfinished` 为退出时尚未结束的记录。一个模块可以写多个文件 |
| `PinnedMap` | `path、fd、keep` 分别表示固定路径、持有的描述符和出错后保留标志。`PinnedMap::~PinnedMap` 析构时一般解除固定并关闭 fd |
| `Server` 实例信息 | `run、mysql、pid、directory` 标识本轮和目标实例，`context` 是共享表 fd，`request_map` 持有请求总表，`batch` 是共享的当前批次 |
| `Server` 协调状态 | `mutex、changed` 用于互斥和通知。`ready` 数已就绪模块，`readers` 数按键导出的模块，`generation` 是批号，`pending` 是本批尚未完成的模块数，`failure` 保留首个异常 |
| 回调类型 | `Module` 是模块线程入口。`Flush` 接收整批请求，`Sample` 接收“是否最后一次”并独立采样。一个模块可以同时有两种回调 |
| 探针和事件对象 | `Link` 持有挂载句柄，`Ring` 持有环形缓冲区读取器。自动释放，分别由 `probe` 和 `events` 构建 |

`Server::open_probe<T>` 打开相应 skeleton，复用分类器发布的 `context_map`。`probe` 挂 MySQL 指定符号，必要时附加 `cookie` 区分阶段。`events` 注册事件回调。`read_events` 返回周期读取函数，最后一轮先解除相应 BPF 探针再排空缓冲。`write_key` 统一写出三个标识字段，`now_ns` 取本机单调时钟。

### 6.3 为什么需要一个完成批次

假设请求 K 已结束，同时有 CPU 和锁两个逐请求模块。主线程如果提前删除请求总表，其他模块可能来不及确认哪笔请求已经结束。当前 [request.cpp](../collector/mysql/request/request.cpp) 的 `collect_requests` 按以下步骤工作。

```text
主线程扫描 request_map，只取 end_ns 非零的记录
        ↓
填好 batch.keys 与 batch.rows
        ↓
持锁设置 pending=readers，generation 加一，通知全部模块
        ├─ 主线程写 request.jsonl，刷新文件
        ├─ CPU 线程查 cpu_map[K]，写 cpu.jsonl，删自己的键，确认
        └─ 锁线程查 lock_map[K]，有记录才写、删，随后确认
        ↓
主线程等 pending 归零，再批量删除 request_map 中这一批键
```

`Server::consume` 里，每个工作线程用局部变量 `seen` 保存上次处理的批号。注册了 Flush 的线程计入 `readers`。发现新批次后解锁进行文件操作，完成再加锁，把 `pending` 减一。最后一个完成者唤醒主线程。主线程收到全部确认后才重用批次数组。慢模块会推迟下一批回收。

只做周期采样的模块也会计入 `ready`，但不增加 `readers`。例如后台线程无需等某条 SQL 返回。既有 Flush 又有 Sample 的模块，会先完成本批确认，再根据时间执行采样。没有完成请求的普通轮次跳过分发，停止时即使是空批次也会通知所有线程退出。

### 6.4 内核通用头文件和数据导出

[collect.bpf.h](../collector/mysql/collect.bpf.h) 定义了 BPF 侧共用的最小 `task_struct{pid,tgid}`、每个 BPF 对象自己的 `insert_failures` 和 `REQUEST_TABLE` 宏。宏生成一张以 `request_key` 为键、上限 65,536 的 Hash 表。`current_request` 用正在运行的线程 TID 查 `context_map`。唤醒事件的当前线程可能是唤醒者，因此 CPU、阻塞栈等探针改从事件参数读取被唤醒者的 TID。

[output.h](../collector/output.h) 是两端共用的 C++ 文件与批处理工具。

| 组件 | 实际动作 |
|---|---|
| `File、Experiment` | `File` 用智能指针关闭文件。`Experiment` 保存 `id、directory、interval_ms`。构造时读取实验名、输出根路径、导出周期，建立新目录。`open_file` 打开数据文件，`metadata` 写公共 JSON 字段 |
| `stopping、stop、wait` | 信号处理只设置原子标记。`wait` 用 poll 等下一轮或停止，默认间隔 100 毫秒。`check` 将 libbpf 错误转换成异常 |
| `scan_map` | 每次最多读取 256 对键值，游标分批前进。最后一次即使返回 ENOENT，也会先处理已有结果。扫描期间不边遍历边删除 |
| `export_completed` | 客户端扫描自己的整张表，由回调决定是否输出，留下未完成记录 |
| `export_rows` | 定义在服务端头文件里。只按 Batch 给出的键查模块私表。一般缺行不输出，CPU 明确启用 `include_empty` |
| `flush_file、erase_records` | 先 `fflush`，最后一批还调用 `fdatasync`。`bpf_map_delete_batch` 删除实际导出的键。普通批次写入系统缓存不等于逐行持久化 |

这里有三种生命周期。**逐请求汇总**等待 SQL 结束才导出。**独立事件**完成配对后立即送 Ring Buffer，用户态按周期读取，配对表在内核中就可以删除。**累计计数**保留在表里定期取样，依靠相邻快照做差。并非所有 Map 都遵循“写文件后删除”的规则。

<a id="cpu"></a>

## 7. 一条 SQL 的 CPU 时间是怎样算出来的

### 7.1 四种状态与同一套计时函数

[cpu.h](../collector/mysql/cpu/cpu.h) 的 `execution_state` 和 `cpu_stats` 供请求与后台线程复用。任何时刻只给一个状态累计时间。

| 状态 | 通俗含义 | 何时结束 |
|---|---|---|
| `RUNNING=0` | 线程正在 CPU 上 | 切出或请求结束 |
| `BLOCKED` | 线程睡眠，等某件事发生 | 收到唤醒事件 |
| `WAKEUP_READY` | 条件已满足，醒来后还在等 CPU | 重新切入 |
| `REQUEUE_READY` | 切出时仍可运行，例如被抢占 | 重新切入 |

`cpu_stats` 的 `state` 记录当前状态，`state_start_ns` 是当前这段的起点。`running_ns、blocked_ns、wakeup_ready_ns、requeue_ready_ns` 是四个累加器。对应的 `max_running_ns、max_blocked_ns、max_wakeup_ready_ns、max_requeue_ready_ns` 保留各自最长单段。

`switch_in_count` 是请求内看到的重新切入次数，`preempt_count` 只计内核明确标记的抢占，`block_count、wakeup_count` 记入睡和唤醒次数，`last_cpu` 暂存上次运行位置，`cpu_change_count` 统计相邻运行片段切换 CPU 的次数。程序没有保存完整 CPU 路径。

- `account(s,now)` 用 `now - state_start_ns` 结算旧状态，更新累计、最大值和起点。
- `switch_out` 先结算运行。`!preempt && prev_state != 0` 表示阻塞，其余进入重新排队。重新排队不一定是抢占。
- `wake_up` 仅在 BLOCKED 时结束阻塞，改为 WAKEUP_READY。
- `switch_in` 结束前一状态，进入 RUNNING，增加切入计数并比较 CPU 编号。

### 7.2 为什么极短的 SQL 也会有输出

[cpu.bpf.c](../collector/mysql/cpu/cpu.bpf.c) 的 `cpu_switch` 在 `sched_switch` 同时取出 prev 和 next。`on_out` 用 prev 的 TID 找当前请求键。第一次切出时，才用 `request_map[K].begin_ns` 建立 `cpu_map[K]`，以当前 CPU 作为首个位置，补算从入口开始的第一段运行。以后直接更新已有行。对 next 则查它自己的上下文和历史，有记录才执行 `switch_in`。

`cpu_wakeup` 收到 `sched_wakeup` 时，查被唤醒线程对应的 K，调用 `wake_up`。这两个事件都是在实际调度时记时，100 毫秒的文件导出周期不会把测量精度限制为 100 毫秒。

[cpu.cpp](../collector/mysql/cpu/cpu.cpp) 的 `collect_cpu` 同时绑定 `context_map` 与 `request_map`，按配置加载首次唤醒探针。输出时 `write_cpu` 对用户态副本调用 `account(...,request.end_ns)` 补齐最后一段。

- 若没有 `cpu_map[K]` 且没有观测到建表错误，程序按从命令入口到返回连续在 CPU 上处理，输出 `switch_observed=false`，重新切入次数为 0。
- 若没有对应记录并且本模块已经出现过插入失败，代码会输出 `observed=false`。这是模块级错误计数，不能精确定位究竟丢了哪条。
- 有记录时 `ready_ns` 是两种就绪等待之和，`max_ready_ns` 是两类最长等待的较大值。这里的运行时间按切换边界估算，可能包含中断、探针等开销，和调度器按 `sum_exec_runtime` 结算的时间口径不同。

### 7.3 手算一个完整例子

假设命令开始时已经运行在 CPU 0。下表全部时间以命令入口为零点，单位为微秒。

| 时刻 | 事件 | 结算结果 | 随后的状态 |
|---:|---|---|---|
| 0 | 进入 dispatch_command | 新建请求，CPU 表尚无记录 | RUNNING |
| 40 | 因等待日志切出 | 第一次建 CPU 记录，运行增加 40 | BLOCKED |
| 140 | 收到唤醒 | 阻塞增加 100 | WAKEUP_READY |
| 170 | 切入 CPU 1 | 唤醒等待增加 30，换核一次 | RUNNING |
| 190 | 被抢占 | 运行增加 20 | REQUEUE_READY |
| 240 | 再次切入 CPU 1 | 重新排队增加 50 | RUNNING |
| 270 | SQL 返回 | 用户态补算最后 30 | 完成 |

总计运行 90、阻塞 100、就绪等待 80，合计 270 微秒。`switch_in_count=2`，`preempt_count=1`，`wakeup_count=1`，`block_count=1`，`cpu_change_count=1`。如果想评估调度优化，先看 30 和 50 两段等待。100 微秒睡眠期间，这个线程本身不在可运行队列里。若要判断它在等日志还是等锁，必须结合其他证据。仅由切换事件看不出原因。

### 7.4 请求入口之前的首次唤醒

默认 `collect_wakeup=false`，加载器关闭 `wake_map、wakeups` 的创建和 `command_enter、command_leave、cpu_exit` 的加载。打开后，`command_enter` 在 MySQL 的 `do_command` 入口用 TID 创建 `command_wakeup{wake_ns,run_ns,command_end_ns,tid,cpu}`。

在尚未出现当前请求关联时，`cpu_wakeup` 记首次唤醒，`cpu_switch` 记其后第一次切入和目标 CPU。`command_leave` 为已配对记录补上返回时刻，发送到 4 MiB 的 `wakeups` 环形缓冲区，随后删除 `wake_map[tid]`。`cpu_exit` 清理异常中断的读取周期。`write_wakeup` 写入 `wakeup.jsonl`，包含 `run_ns - wake_ns`。

这张 Hash 表容量 16,384。事件没有 work_id，需要按 TID 和命令时间区间离线匹配。连接可能已有可读取的数据，也可能因其他事件被唤醒，因此该记录只能作为候选等待。没有事件不能直接填写 0。

<a id="detail"></a>

## 8. 服务端专项采集分别能回答什么

### 8.1 锁等待与持锁者

[span.h](../collector/mysql/span.h) 定义了一种可嵌套的函数计时结构 `span`。`start` 保存最外层入口，`depth` 为当前尚未返回的层数。`enter_span` 在 0 变 1 时设置起点。`leave_span` 在 1 变 0 时才把耗时加入 `total`，更新 `max` 和 `count`。如果同一路径外层用 80 微秒，内层用 20 微秒，最后只记一次 80 微秒。输出中的 `open_calls` 就是未归零的 depth。

[lock.bpf.c](../collector/mysql/lock/lock.bpf.c) 的 `lock_enter、lock_leave` 挂在 InnoDB 的 `lock_wait_suspend_thread`。它们以当前完整请求键 K 查 `lock_map[K] → span`。第一次进入才建表，后面可以重复进入。通过 [lock.cpp](../collector/mysql/lock/lock.cpp) 的 `collect_lock` 导出 `lock.jsonl`，每个有记录的请求给出累计耗时、最大耗时、次数和未闭合层数。

开启 `collect_dependency` 后，`dependencies` 使用独立 MySQL 连接查询 `performance_schema.data_lock_waits`，两次连接 `threads` 将等待者、阻塞者的数据库线程编号映射为 Linux TID。输出 `lock_dependency.jsonl` 的 `sample_ns、waiting_tid、blocking_tid、waiting_lock、blocking_lock`。

这两种数据的含义不同。函数入口与返回给出路径耗时，包含函数内执行、睡眠以及唤醒后等待。周期查询只看查询当时仍存在的等待关系，默认间隔 100 毫秒，短冲突可能完全落在两次查询之间。它没有跟踪所有 mutex、元数据锁或锁释放时刻，也没有将持锁者临时提权。

### 8.2 MySQL 内部函数阶段

[userspace.h](../collector/mysql/userspace/userspace.h) 的 `stage_id` 定义七个下标，`stages` 中保存 `span stage[STAGE_COUNT]`。每条命令只有一个 `userspace_map[K]`，其中不同阶段分别计时。

[userspace.cpp](../collector/mysql/userspace/userspace.cpp) 的 `collect_stages` 选择配置开启的符号。每对入口、返回都带相同的阶段编号 cookie。[userspace.bpf.c](../collector/mysql/userspace/userspace.bpf.c) 用 `bpf_get_attach_cookie` 取编号，进而定位数组元素。`stage_enter` 在禁止抢占的短区间内调用 `record_stage`，保护首次建表时暂存在栈上的阶段记录。后续命中只更新对应阶段，`stage_leave` 在函数返回时结算耗时。

| 配置对应字段 | 实际函数 | 主要用途 |
|---|---|---|
| `parse` | `parse_sql` | SQL 语法解析路径 |
| `execute` | `mysql_execute_command` | 命令执行路径，包括内部调用 |
| `commit` | `ha_commit_trans` | 存储引擎提交相关路径 |
| `redo` | `log_write_up_to` | 等待或推进日志到目标位置的路径 |
| `binlog` | `MYSQL_BIN_LOG::sync_binlog_file` | 二进制日志同步函数 |
| `page` | `Buf_fetch_normal::get、Buf_fetch_other::get` | 数据页获取。命中缓冲池也可能经过 |
| `event_wait` | `os_event::wait_low、wait_time_low` | InnoDB 事件等待函数 |

`userspace.jsonl` 仅写本次实际进入过的阶段。每段输出 `total_ns、max_ns、count、open_calls`。不同阶段可相互嵌套，例如 execute 内部调用 commit，commit 内部调用 redo。三者的累计时间不能直接相加，同样不能再把 CPU 阻塞时间加进去。它们从两种角度描述同一段时间。

### 8.3 请求线程的普通文件 I/O

[block.cpp](../collector/mysql/block/block.cpp) 的 `collect_io` 用一个工作线程独立控制 `collect_file` 和 `collect_device`。前者需要请求总表，后者可以独立工作。两个子项都关闭时不能启用该模块。

[io.bpf.c](../collector/mysql/block/io.bpf.c) 中最小的 `file.f_inode → inode.i_mode` 用于判断是否为普通文件。`read_enter/read_leave` 观察 `vfs_read`，`write_enter/write_leave` 观察 `vfs_write`，`sync_enter/sync_leave` 观察 `vfs_fsync_range`。`operation` 的三个值是 READ_FILE、WRITE_FILE 和 SYNC_FILE。

`io_begin` 先找当前请求，再按文件类型过滤，第一次访问时建立 `io_map[K]`。`io_end` 计算耗时，按照操作种类累加，返回负值时增加错误数并以 0 字节记账。这里用一个 `start` 存当前操作入口，没有维护任意嵌套的操作栈。

[block.h](../collector/mysql/block/block.h) 的 `io_stats` 包含 `start`，三类耗时 `read_ns、write_ns、fsync_ns`，最长一次 `max_io_ns`，字节数 `read_bytes、write_bytes`，调用次数 `read_count、write_count、fsync_count` 和 `errors`。除临时起点外都写入 `io.jsonl`。

这个模块回答“执行该 SQL 的线程自己进入了哪些指定文件函数”。如果连接线程等待后台日志线程刷盘，文件操作实际在另一个 TID 发生，前台 SQL 很可能没有 `io.jsonl` 记录。页缓存命中的文件读取也可能有记录。

### 8.4 整机块设备请求

[block.bpf.c](../collector/mysql/block/block.bpf.c) 的 `request` 是 Linux 块层请求，和项目的 MySQL `request_key` 无关。`request.q → request_queue.disk → gendisk.major/first_minor` 取得设备信息。`cmd_flags` 的低 8 位取得操作码，`__data_len` 用于判断分段完成。

`block_map` 是容量 65,536 的 Hash，键是内核请求指针转成的 64 位值，值是 `device_io`。该指针只用于配对，不写到文件。

| 事件函数 | 如何维护 `device_io` |
|---|---|
| `rq_insert` | 保存最近入队 `insert_ns`。重排后再插入的请求保留已累计的时间 |
| `rq_issue` | 保存 `issue_ns`，有入队时间才增加 `queue_ns`。读取 `major、minor、op`。直接下发的请求可能没有 insert |
| `rq_requeue` | 把刚才下发到退回的时间加到 `service_ns`，重置下发点，更新队列起点，增加 `requeues` |
| `rq_complete` | 累加 `bytes`，保存非零 `status`。中间分段只累计，最后一段补 `end_ns、service_ns`，发出事件后删除配对行 |

4 MiB 的 `completions` 环形缓冲区把事件送到 `write_device`，输出 `block.jsonl`。此路径采集整机设备事件，无法仅凭完成时的线程号归属 SQL。`queue_ns` 为历次排队的累计值，`service_ns` 为历次下发后的累计区间，不能普遍用最后一次下发减最后一次入队复算总值。设备环形缓冲区满会增加 `dropped`。停止后统计仍留在 `block_map` 的在途行数。

### 8.5 哪一段代码让线程睡眠

[offcpu.h](../collector/mysql/offcpu/offcpu.h) 有 `sleep_event{key,begin_ns,end_ns,user_stack,kernel_stack}` 和 `stack_trace{ip[64]}`。前者一行代表一次阻塞，后者保存至多 64 层地址。负栈编号可能是未启用的 -1 或采集错误，要结合配置与错误计数看。

[offcpu.bpf.c](../collector/mysql/offcpu/offcpu.bpf.c) 的 `sleep_begin` 在原始 sched_switch 事件中过滤抢占和仍可运行的切出。若有当前请求，就在被切出线程的上下文中抓取选定的栈。`sleep_end` 用被唤醒线程的 TID 配对，计算直到唤醒的时间。达到阈值才推送事件，不论是否推送都删除配对行。阈值只减少输出，抓栈成本已经发生。

| Map | 类型与容量 | 保存或传递什么 |
|---|---|---|
| `offcpu_map` | Hash，16,384 | TID → 尚未配对的 sleep_event |
| `stack_map` | STACK_TRACE，8,192 | 栈 ID → 地址数组，相同栈可多次引用 |
| `sleeps` | Ring Buffer，4 MiB | 已完成的阻塞区间 |

[offcpu.cpp](../collector/mysql/offcpu/offcpu.cpp) 的 `collect_offcpu` 将微秒阈值转纳秒，按需用 `snapshot` 保存 `/proc/<pid>/maps` 与 `/proc/kallsyms`。`SleepOutput` 持有输出文件和用过的栈编号集合。`write_sleep` 写 `offcpu.jsonl` 并记住非负编号，`write_stacks` 在停止时按编号从表里取出地址写 `stack.jsonl`。`mysqld.maps` 和 `kallsyms` 为以后解析地址提供依据，当前输出仍是地址。

这里 offcpu 只统计**睡眠切出到被唤醒**。如果线程睡了 100 微秒，醒后又排队 30 微秒，阻塞栈对应 100 微秒，CPU 模块另记 30 微秒就绪等待。

### 8.6 后台线程和 InnoDB 实例

[background.cpp](../collector/mysql/background/background.cpp) 的 `collect_background` 维护独立的 `MySQLSession`，先采样一次，以后按周期调用两个函数。它不要求前台线程有请求键。

- `sample_threads` 查询 `TYPE='BACKGROUND'` 的线程，连接 Performance Schema 文件等待汇总。用户态用 MySQL `THREAD_ID` 索引 `Snapshot{cpu,time,io,calls}`。`cpu` 是累计调度快照，`time` 是采样时间，`io` 为文件等待计时除以 1,000 后的纳秒值，`calls` 为事件数。首次遇见只建立基准。
- 内核的 `background_map` 以 Linux TID 为键，值为 `cpu_stats`，容量 16,384。用户态登记目标。[background.bpf.c](../collector/mysql/background/background.bpf.c) 的 `background_switch、background_wakeup` 使用和 CPU 模块相同的计时函数，从能观察到的第一个事件开始记。`background_exit` 删除退出线程。程序不会把登记前的未知时间算成阻塞。
- 用户态在快照副本上补算最后一段，再做相邻采样差。`background.jsonl` 包含线程号、名称、窗口、运行、等待、睡眠、唤醒、抢占、换核和文件事件差值。`max_ready_since_start_ns` 保留自开始以来的最大值，不是每个窗口重新清零。
- `sample_innodb` 查询 `SHOW GLOBAL STATUS`，写 `innodb.jsonl`。脏页数、未完成读写是时点值。缓冲池读入次数、等待空闲页、日志等待、行锁等待次数与时间、日志写入字节等是原始计数，按相邻快照求增量。注意 `Innodb_row_lock_time` 的单位为毫秒，不能按后缀 `_ns` 的字段处理。

这里的 BACKGROUND 是数据库对线程角色的划分。前面的 REDO 线程可以同时是数据库后台线程、AppSched 响应型线程。角色和调度类别可以不同。

### 8.7 调度器统计已经实现到哪一步

[采集端 scheduler.cpp](../collector/mysql/scheduler/scheduler.cpp) 的 `collect_scheduler` 创建统计表，真正写计数的代码在根目录 `scheduler/bpf`。采集线程不再另挂一套调度探针。

- `D-stats` 对应 `sched_stats`，类型为每 CPU 数组，键固定为 0。`write_stats` 写 `scheduler.jsonl`，每个可能 CPU 一行累计值。做区间分析时先按 CPU 和时间排序，再对相邻值做差。`mixed` 为三种有竞争的胜出次数之和。
- 同时启用请求跟踪时，`D-decisions` 对应 `sched_requests[K] → request_decisions`。每条出现相关回调的请求输出 `scheduler_request.jsonl`，包括入队、空闲直派、开始运行、开始运行时有 BATCH 排队的响应型次数、续跑及观察到的类别变化。
- 调度器要在这两张表发布后启动，才能绑定它们。未启动 AppSched 时，创建的表本身不会自动统计 Linux 默认调度器的决策。两种调度方式的共同评价应使用客户端时间和通用 CPU 探针。
- 已经在 CPU 上运行的短命令，可能从入口到返回都没有触发计数回调。表内缺行不代表请求从未执行。首次唤醒直派时若还没有 K，也不能事后把该次直派归到这条 SQL。

<a id="scx"></a>

## 9. sched_ext 如何使用分类结果

### 9.1 整体调度路径

本项目把符合接管条件的普通线程交给 sched_ext，在每个可能的 CPU 上建立两个自定义 DSQ。DSQ 是内核维护的可运行线程派发队列。线程睡眠时不在这里等待。自定义调度器还会使用内核已有的本地 DSQ 和全局 DSQ。队列里存放待运行的线程，既没有 SQL 文本，也不存订单。

```text
线程变为可运行
    ├─ 内核调用选核逻辑，空闲时响应型可以直送本地 DSQ
    └─ 普通入队路径
         读 thread_map[TID] → 选择内部类别 → 计算类内排序键
             ├─ CPU n 的 LATENCY DSQ
             └─ CPU n 的 BATCH DSQ
         新任务到达时评估当前线程是否应缩短时间片或让行
                         ↓
CPU 需要下一项工作时，dispatch 比较类别、同类队首和原线程
    ├─ 允许原线程续跑
    ├─ 从选定 DSQ 移到本地 DSQ
    └─ 本地没有可派发任务时，尝试从其他 CPU 取
                         ↓
实际运行时 running 记录起点，tick 可重新识别类别
停止时 stopping 结算，睡眠时 quiescent 保存必要状态
```

这是一张路径图。直派允许跳过普通入队，续跑也不必发生新的线程切换。代码还专门处理了 `dispatch` 先于旧线程 `stopping` 的情况，不能把所有回调理解成每次都按同一顺序出现。

### 9.2 C++ 加载器与策略配置

[调度端 scheduler.cpp](../scheduler/scheduler.cpp) 的 `main` 读取 [scheduler.yaml](../config/scheduler.yaml)，调用 [policy.cpp](../scheduler/policy.cpp) 的 `read_policy`。`ns` 把微秒乘 1,000。`read_policy` 读取并核对权重、额度、上限和扫描数量。`apply_policy` 把 `sched_policy` 写入只读区，把扫描上限限制为可能 CPU 数减一。当前不会根据 P99、锁或报表进度在线改权重。

| 加载器函数 | 对调度的影响 |
|---|---|
| `thread_map_path` | 按调度配置中的分类文件和模块名读取 PID，拼接 `D/thread_map`。调度器不再解析每条业务规则 |
| `thread_map_id` | 打开固定对象，检查类型和键值布局，首次将已有线程表绑定至 skeleton，返回内核 Map ID |
| `bind_stats` | 检查可选统计表。存在 `D-stats` 就绑定扩展计数，有 `D-decisions` 才再绑定 `sched_requests、context_map`。没有采集器也会保留调度器自身的基础计数 |
| `cpu_property、init_cpus` | 从 sysfs 读取缓存编号、NUMA 节点与 CPU 相对算力，缺少算力时默认 1024，缓存编号回退到 CPU 编号。相对算力按最大值归一至 1024，写入 `cpu_ctxs` |
| `main` 的装载步骤 | 按 `libbpf_num_possible_cpus` 设置数组大小，加载 BPF 后填 CPU 状态，再通过 `bpf_map__attach_struct_ops` 挂上 `appsched`。`check` 统一处理错误 |
| `wait_for_exit` | 每秒检查停止信号、内核退出消息和 thread_map ID。分类器替换表时不能继续使用原来的引用。这里没有每秒重新计算调度策略 |
| `print_stats` | 卸载后取键 0，汇总各 CPU 的四种来源运行、就绪、次数以及直派、抢占请求、额度增长、跨核取任务和实际换核次数 |

[scheduler.h](../scheduler/scheduler.h) 的 `sched_policy` 全部字段及当前参数如下。时间列为配置中的微秒，BPF 侧都转换为纳秒。

| YAML 项 | 结构字段 | 当前值与含义 |
|---|---|---|
| `latency.weight、batch.weight` | `latency_weight、batch_weight` | 200 与 100。影响类间虚拟时间的增长 |
| `latency.slice_us` | `latency_slice_ns` | 1,000，响应型基础时间片 |
| `latency.burst_us` | `latency_burst_budget_ns` | 2,000，有竞争时限制响应型原线程直接续跑 |
| `latency.max_debt_us` | `class_max_debt_ns` | 1,000，允许响应型类别虚拟时间领先的幅度 |
| `batch.min_epoch_us、max_epoch_us` | `batch_min_epoch_ns、batch_max_epoch_ns` | 1,000 至 8,000，连续计算线程初始和目标上限 |
| `batch.round_us` | `batch_round_ns` | 16,000，新一轮按同类人数分配时的参考量 |
| `batch.min_run_us` | `batch_min_run_ns` | 普通和未登记线程默认保护 500 微秒，吞吐型不额外保护 |
| `batch.preempt_granularity_us` | `batch_preempt_granularity_ns` | 500，同类让行的比较余量 |
| `balance.scan、cooldown_us` | `scan、cooldown_ns` | 最多尝试 8 个其他 CPU，迁移冷却 500 微秒。4 个可能 CPU 时最多扫描 3 个 |
| `same_llc_us、same_node_us、remote_node_us` | `same_llc_ns、same_node_ns、remote_node_ns` | 同末级缓存、同节点跨缓存、跨节点的估计迁移成本分别为 250、500、1,000 微秒 |

### 9.3 调度所需的结构体

[scx.bpf.h](../scheduler/bpf/scx.bpf.h) 是当前代码对目标 Linux 6.18 接口的局部声明。`preserve_access_index` 配合 BTF/CO-RE 定位内核字段。它没有在用户态重建内核中的完整线程。

| 内核类型 | 用到的部分 |
|---|---|
| `task_struct` | `pid` 查 TID，`cpus_ptr` 检查允许的 CPU，`cpus_mask` 保留嵌入类型，`se、scx` 取得运行与派发状态 |
| `sched_entity` | `sum_exec_runtime` 为线程实际执行的累计 CPU 时间 |
| `sched_ext_entity` | `flags` 指示队列状态，`weight` 为线程权重，`slice` 为剩余时间片，`dsq_vtime` 为虚拟时间队列的排序键 |
| `cpumask` | 局部声明 `bits[1]` 只用于表达类型，项目经 kfunc 检查位图，不按一个机器字限制 CPU 数 |
| `scx_init_task_args、scx_exit_info` | 前者只声明参数类型，后者读取 `reason、msg` 写入退出诊断 |
| `sched_ext_ops` | 保存回调函数指针及 `flags、timeout_ms、name`。`appsched` 是实际注册的实例 |
| `bpf_iter_scx_dsq` | `__opaque[6]` 是目标接口要求的迭代器存储。项目用 new、next、destroy 查看队首，不自行修改队列内部结构 |

[sched_state.bpf.h](../scheduler/bpf/sched_state.bpf.h) 与 `scheduler.h` 合在一起，提供三层运行状态。

**每个线程一份 `task_ctx`**。保存在 `task_storage`，随内核任务对象回收。`BPF_MAP_TYPE_TASK_STORAGE` 通过 `task_struct*` 操作，使用 `BPF_F_NO_PREALLOC`。程序在 `sched_init_task` 申请存储，之后用 `task_state(p)` 取。不要通过 TID 直接把它当成 `thread_map` 读取。

| 字段 | 它解决的问题 |
|---|---|
| `vruntime、vtime_cpu` | 该线程在同类队列中的排序键，以及它属于哪颗 CPU 的时间基准 |
| `exec_start` | 上次结算时的 `sum_exec_runtime`。差值就是本次尚未结算的实际运行时间 |
| `ready_at` | 这次开始等待 CPU 的时间，running 时计入来源统计 |
| `last_cpu、last_migrate_at` | 比较实际换核，并限制短期重复迁移 |
| `burst_used` | 响应型本轮累计使用时间，限制有竞争时直接续跑 |
| `epoch_target、epoch_left` | BATCH 下一轮希望获得多少、本轮还剩多少 |
| `sleeping、sleep_lag` | 是否经历睡眠，以及响应型睡前相对同类基准的位置 |
| `source` | 这一运行段开始时采用的来源，用于给旧段正确记账 |

**每颗 CPU 一份 `cpu_ctx`**。`cpu_ctxs` 为普通 BPF ARRAY，以 CPU 编号索引。`cpu_state(id)` 既可取当前 CPU，也可估算其他 CPU 负载。

- `llc、node、capacity` 保存硬件拓扑和相对算力。`running_source、running_since` 保存本段运行的线程来源和开始时刻。空闲时来源为 `SOURCE_NR`，`running_class()` 将其映射为 `CLASS_NR`，其余来源映射到 LATENCY 或 BATCH。
- `entity[2]` 中每项是 `cpu_class_ctx`。其 `vruntime` 是**整个类别**获得过的加权运行时间，`task_vtime` 是**类别内部线程**用于对齐的排序基准。
- `batch_service_since_latency` 保存从上一次响应型记账后 BATCH 实际获得的时间。`cursor` 保存下次跨核扫描的相对起点。

**每颗 CPU 一份 `sched_stats`**。它所在的是 PERCPU_ARRAY，固定查键 0 得到当前执行回调的 CPU 对应的副本。`stats()` 返回这个副本。它与可指定任意 CPU 的 `cpu_ctxs` 用途不同。

- `source[4]` 各有 `source_stats{runtime_ns,ready_ns,runs}`。前三个来源直接使用 `task_class` 的值，`sched_source` 追加 OTHER 及总数。依次为 DEFAULT、LATENCY、THROUGHPUT、OTHER。`task_source` 查 TID，找不到或类别越界返回 SOURCE_OTHER。`sched_class` 只把 TASK_LATENCY 转到 CLASS_LATENCY，其余全进 CLASS_BATCH。内部枚举 `sched_class_id` 的 0 是 LATENCY，1 是 BATCH，不能直接把分类表里的数字当队列编号。
- `direct、preempts、grows、steals、migrations` 分别是直派、请求抢占、额度增长、跨核取任务、实际换核运行。请求抢占并不保证当场切换。
- 扩展项 `enqueues[2]、depth[2][4]、epochs[4]` 分别是自定义队列入队数、派发时队长分布、新 BATCH 额度分布。`latency_wins、debt_wins、protected_wins` 记录有两类竞争时的三种决定。`latency_continues、burst_denied、slice_caps、class_changes` 统计直接续跑、续跑受限、缩短剩余片和 tick 观察到的跨类改变。`request_failures` 统计逐请求调度记录插入失败。
- `decisions(p)` 在 `collect_sql` 开启时，用 `context_map[p->pid]` 取 K，为首次命中创建 `sched_requests[K]`。`request_decisions` 的 `enqueues、direct、runs、mixed_latency_runs、continues、class_changes` 随相关回调累加。这些计数用于分析，没有用来反向调整权重。

### 9.4 内核何时调用项目代码

[sched_main.bpf.c](../scheduler/bpf/sched_main.bpf.c) 末尾的 `appsched` 把 12 个函数注册到 `sched_ext_ops`，名称为 appsched，停滞检测配置为 5,000 毫秒。它还设置处理最后一个可运行线程、退出中线程、暂时禁止迁移的线程和排队唤醒的标志。这 5 秒与 SQL 超时或单次运行时间片无关。

| 回调 | 触发后项目做什么 |
|---|---|
| `sched_init` | 每个可能 CPU 调用两次 `scx_bpf_create_dsq`。`dsq_id=(1ULL<<32)+2×cpu+cls`，相邻两个编号属于同一 CPU |
| `sched_init_task` | 为线程创建 task_storage |
| `sched_enable` | 清空旧状态，`last_cpu、vtime_cpu` 设为 -1，表示还没有位置 |
| `sched_select_cpu` | 从内核建议的 CPU 开始做直派或选核 |
| `sched_runnable` | 没有现成起点或收到唤醒标志时记录 `ready_at`，新一轮唤醒将 `burst_used` 清零 |
| `sched_enqueue` | 重新读取目标 TID 的来源，决定类内排序、时间片和入队位置，必要时触发让行 |
| `sched_dispatch` | 有需要时先给仍可运行的原线程记账，再选类别、尝试续跑或移动队首到本地 DSQ |
| `sched_running` | 确认实际 CPU 和线程来源，统计迁移、运行次数和已等时长，调整类内排序，设置 `exec_start、running_source、running_since` 并限制时间片 |
| `sched_tick` | 若当前来源变化，结算旧段，再切换到新类别，更新本段起点，若仍有时间片则重新限制。跨类变化计数只在这里记录 |
| `sched_stopping` | 结算剩余运行时间，按本线程和队首较小的排序值推进基准，清除当前运行来源。若线程仍可运行，重新开始计等待 |
| `sched_quiescent` | 仅对真实睡眠处理。清除就绪起点，BATCH 重置连续额度，响应型保存 `sleep_lag` |
| `sched_exit` | 将内核的原因和信息放进 `exit_reason[96]、exit_message[256]`，供加载器报告 |

**类别变更的时间差**　分类探针改 `thread_map` 时不会直接改当前 CPU 队列，也没有在 `set_class` 内请求抢占。若连接线程以响应型上 CPU，读到 OLAP 标签后，调度器可能到 tick、再次入队或再次运行时才观察到变化。混用连接的短 SQL 可能在两次检查之间完成并恢复原类别。专用连接的后续唤醒可以直接使用已识别的类别。`request.jsonl` 中的 `task_class` 表明分类器设置了什么，不能单独证明整段运行都按此类计费。

### 9.5 选 CPU 与入队

[cpu_queue.bpf.h](../scheduler/bpf/cpu_queue.bpf.h) 中的 `sched_select_cpu` 先请 `scx_bpf_select_cpu_dfl` 推荐 CPU。下面讲的是项目在这个建议基础上的处理。

- 响应型若找到空闲 CPU，且 `empty_cpu` 确认两个自定义队列和目标本地 DSQ 均空，调用 `scx_bpf_dsq_insert` 直派，跳过通常的 enqueue。机器忙时先采用内核推荐的 CPU。
- BATCH 若推荐 CPU 空闲、扫描关闭或刚换核还在冷却中，保留推荐值。否则 `batch_pick_cpu` 在有限数量的其他 CPU 中比较，跳过离线和不满足亲和性的候选。
- `cpu_load` 估计等待工作量。计数含自定义队列和当前运行类别。`migration_cost` 视是否共享末级缓存、NUMA 节点选不同代价。只有候选负载加迁移代价小于当前最好值才换候选。这是启发式估算，没预测真实 SQL 剩余工作量。

```text
估计负载 = (响应型数 × 响应型基础片 + BATCH 数 × 最小额度) × 1024 / CPU 相对算力
```

`sched_enqueue` 使用内核最终选择的 CPU，重新取分类。状态缺失时放全局 DSQ。正常调用 `rebase_vruntime` 对齐排序键。响应型先给基础片，BATCH 先用本轮剩余额度，若已用完就用目标额度。`SCX_ENQ_LAST` 时直接放本地 DSQ。常规路径用 `scx_bpf_dsq_insert_vtime` 按 `task->vruntime` 入队，然后调用 `arbitrate_cpu`。若没有走选核且目标线程未运行，还会请求唤醒空闲 CPU。

`queued` 调用内核接口查询自定义 DSQ 长度，不含正在执行的线程。`head_vruntime` 用 DSQ 迭代器取首项排序键，不弹出线程，队列为空时返回最大无符号值。`min_ns` 是统一取较小上限的辅助函数。

### 9.6 两层虚拟时间为什么要分开

[runtime.bpf.h](../scheduler/bpf/runtime.bpf.h) 中 `weighted_time(runtime,weight)` 返回整数 `runtime × 100 / weight`。`class_weight` 取得当前类别的权重，`base_slice` 取得对应基础片。

| 比较范围 | 存储位置 | 增量按谁的权重算 | 决定什么 |
|---|---|---|---|
| 同一 CPU 的两个类别 | `cpu.entity[cls].vruntime` | YAML 中的 200 或 100 | 两类都有候选时先服务哪类 |
| 同一类的不同线程 | `task.vruntime` | 内核给此线程的 `p->scx.weight` | 同类队列内部的排序 |
| 同类队列的对齐点 | `cpu.entity[cls].task_vtime` | `advance_task_vtime` 只向前推进 | 新线程、迁移、睡眠恢复时的参照 |

举例说明。某个响应型线程实际运行 600 微秒，所在类别的虚拟时间增加 300 微秒。另一个 BATCH 线程运行同样久，所在类别的虚拟时间增加 600 微秒。两条线程各自用于排队的排序键还要按它们自己的内核权重另算。类权重 200 不会把在线线程的每个时间片直接翻倍。

`charge_runtime` 读取本线程的内核累计执行时间，减去 `exec_start`，随即把起点推进到新值。这样 dispatch 先记了一次，稍后 stopping 只补记尚未结算的时间。增量同时更新类内排序、类别虚拟时间和来源运行统计。响应型增加 `burst_used` 并将本 CPU 的 `batch_service_since_latency` 清零。BATCH 增加已服务时长，有剩余额度时再调用 `charge_batch`。

`activate_class` 在某类重新加入本核、且本类既没有在运行也没有排队的线程时，限制它从空闲期带回的虚拟时间优势。上限为两个本类基础时间片折算的虚拟时间。BATCH 还要与 `class_max_debt_ns` 取较小值，避免刚唤醒就因空闲期的时间差得到整段补偿。`rebase_vruntime` 另行处理线程在同类队列里的位置。

1. 线程第一次加入，或从一个内部类别转到另一个，直接对齐目标队列基准，重置 burst 和 BATCH 额度。DEFAULT 与 THROUGHPUT 都属于 BATCH，互换时没有这次跨类重置。
2. 迁移时保留相对于原队列基准的差值。响应型睡眠时保留睡前相对位置。落后时最多补偿一个基础片折算的虚拟时间，领先时也有对应上限。
3. BATCH 睡眠后还会限制可带回的排序优势。最后写入新 `vtime_cpu、source` 并清除睡眠标记。

### 9.7 类别选择、抢占和时间片

[class_policy.bpf.h](../scheduler/bpf/class_policy.bpf.h) 的 `decide_class` 输入当前 CPU 记录、当前类别、未记账估计时间以及两类候选是否存在。返回 `class_decision{winner,protected_run,budget}`。`winner` 是建议类别，`protected_run` 表示是否命中 BATCH 短时保护，`budget` 是按这次比较允许继续运行的时间上限。

只有一类有工作时，直接选它，不额外施加类间预算。两类都在竞争时，先把当前段的估算用量加到对应虚拟时间。令 L 为响应型的虚拟时间，B 为 BATCH 的虚拟时间，阈值 T 为 B 加 `max_debt`。源码的判断顺序很重要。

```text
若 L > T
    让 BATCH 追赶，预算为 ceil((L - T) × batch_weight / 100)
否则，若当前运行普通或未登记线程，且上次响应型运行后 BATCH 累计用时小于 min_run
    继续给 BATCH 补足剩余保护时间
其余情况
    选择响应型，预算为 ceil((T - L + 1 纳秒) × latency_weight / 100)
```

以下三种情况使用同一份配置，L、B 已含当前运行段的估算值。`batch_protection()` 对正在运行的吞吐型线程返回 0，对普通和未登记线程返回配置的保护值。

| L | B | 当前情况 | 结果 |
|---:|---:|---|---|
| 3.5 ms | 3 ms | 响应型就绪，当前运行报表 | 阈值 4 ms，响应型还有约 1 ms 实际预算 |
| 4.4 ms | 3 ms | 两类等待 | 响应型超出阈值 0.4 ms，BATCH 获得 0.4 ms 的追赶预算 |
| 3.5 ms | 3 ms | 响应型就绪，当前运行普通线程，BATCH 累计已运行 0.2 ms | 先让 BATCH 再运行约 0.3 ms 以满足 0.5 ms 保护 |

这说明为什么响应型通常能先运行，也说明何时会等。保护针对当前 CPU 上 BATCH 类的服务历史，不为每一条分析 SQL 承诺固定执行时长。以上都是某次判断的预算。任务主动睡眠、同类竞争、时间片剩余和后续到达都会改变实际运行长度。

**新线程入队时**，`arbitrate_cpu` 把当前运行线程、刚入队线程和已有等待线程都算入候选。当前类别若应让行，预算置 0，调用 `scx_bpf_kick_cpu(...,SCX_KICK_PREEMPT)` 请求重新调度。若仍可继续但剩余时间片过长，就缩短 `p->scx.slice`。BATCH 同类竞争还会比较当前线程的估算虚拟时间与同类队首，差距超过让行粒度时，按当前线程本段已运行时长计算剩余保护。报表可立即让行，普通和未登记线程保留差额。

**线程真正开始执行时**，`start_slice` 按当时还有哪些对手重新比较。当前类别胜出就取线程额度和类别预算的较小值。若重新比较时别类胜出，代码用基础片再限制当前已派发线程。它不会在这里强行把正在启动的线程换掉。已有非零的更短时间片会保留。

### 9.8 为什么 BATCH 能连续计算更久

`reset_batch_epoch` 从最小额度开始，剩余量置零。`batch_start_epoch` 在需要新一轮时才分配实际额度。`charge_batch` 扣去实际使用量，用尽且仍可运行时让下一轮目标翻倍，最高 8 毫秒。被提前抢占时保留剩余量。主动睡眠进入 quiescent 后从最小额度重新开始。

```text
同类人数 = 1 + 本核等待的 BATCH 线程数
按同类人数算出的时间上限 = max(1 ms, 16 ms / 同类人数)
新额度 = min(目标额度, 按同类人数算出的时间上限)
```

例如一个持续计算的线程可把目标从 1 提高到 2、4、8 毫秒。若当前总共有 8 个 BATCH 线程参与，16 除以 8 等于 2 毫秒，即使目标已有 8 毫秒，新一轮也只分到 2 毫秒。随后仍可能被类间预算进一步限制。分成很多短 SQL 的报表，可能频繁睡眠或变更类别，未必有机会增长到最大目标。

### 9.9 CPU 需要下一个线程时

[dispatch.bpf.h](../scheduler/bpf/dispatch.bpf.h) 的 `sched_dispatch` 按下列步骤处理。

1. 如果旧线程仍带 `SCX_TASK_QUEUED` 且 CPU 仍有当前类别，先结算它刚才的实际用量，让尚未回队的旧线程也参加本次比较。
2. 读取本地两条自定义 DSQ 长度，调用 `decide_class`。启用扩展统计时 `count_depth` 分为 0、1、2～3、至少 4 四档，记录真正的派发竞争结果。
3. 若旧线程所属类别胜出且当前分类与记账来源仍一致，`try_keep_running` 比较同类队首。响应型严格比较排序键。BATCH 允许不超过让行粒度的领先。
4. 响应型有竞争且 `burst_used` 已达到 2 毫秒时，拒绝直接续跑。尚有剩余时，最多续一个基础片，同时受剩余 burst 和类间预算限制。BATCH 有同类在等且额度已用完时，也会拒绝直接续跑。有资格时设置剩余 slice，返回内核。
5. 不能续跑就调用 `scx_bpf_dsq_move_to_local`，先尝试胜出类别，取不到再尝试另一类。队首可能刚被其他 CPU 取走。候选类别胜出和具体线程最终获得 CPU 是两个步骤。
6. 本地没取到、没有可续跑的旧线程且允许扫描时，`steal_task` 估计其他 CPU 的排队量，扣掉一份基础片和迁移成本，选有正收益的来源。按偏好先尝试一类，再尝试另一类，实际移动仍受内核约束。最后更新扫描游标。

**四个时间参数不可混用。** 1 毫秒基础片限制单次分配，2 毫秒 burst 限制有竞争时的直接续跑，1 毫秒 max_debt 是类别之间允许的虚拟时间差，min_run 控制普通及未登记线程的额外保护，默认 500 微秒。在队列重新选择、直派或无竞争等路径下，不能把 burst 解读成每个线程永远不能连续运行超过 2 毫秒。运行中的额度会变化，两类的配置权重在这一版中保持不变。

<a id="trace"></a>

## 10. 真正拿到一笔慢事务，怎样把证据串起来

### 10.1 以第 48169 笔修改为例

原始 M2 只有任务时间。下面说明在**同时启用两端请求采集和相关探针**的另一轮里，应该怎样把同样一笔修改找出来。为便于演示，沿用 48169 和假设的服务端 TID 7421。

| 时刻 | 客户端 | 服务端及其映射 |
|---|---|---|
| 主线程提交 | `client_work_map[48169]` 记录提交时间和任务类型 3 | 还没有 SQL 请求 |
| 工作线程领取 | `work_begin` 记录开始时刻 | 持久连接通常已存在，专用连接可能已保留业务类别 |
| 开启事务 | `client_request_map[(48169,1)]` 开始，收到结果后结束 | 建 `K1=(7421,1,48169)`。返回后解除当前关联，K1 待导出 |
| 锁定订单 | 新建 `(48169,2)` | `context_map[7421]=K2`。若发生锁等待，`lock_map[K2]` 记录函数耗时，CPU 模块可同时观察睡眠和再排队 |
| 更新订单 | 新建 `(48169,3)` | 更新只关联 K3，K1、K2 可继续留在总表中。若无切换，导出时补 CPU 行 |
| 提交 | 新建 `(48169,4)` | K4 可能命中 commit、redo、event_wait 等函数。专用 Redo 线程有自己的 TID，不继承 K4 |
| 工作结束 | 客户端记录请求数 4 和 SUCCESS 或 FAILED | `context_map[7421]` 已移除，专用连接保留在线类别，已完成请求等批量导出 |

同一时刻若还有第 48167 份报表，客户端相应记录由另一连接独立处理。首条报表 SQL 进入命令分发时被识别为 OLAP，后续命令唤醒时已保留这个类别。调度器看到的是此刻可运行的线程，既不检查订单号，也不知道这是第几天的报表。

### 10.2 文件之间按什么键关联

```text
<id>_mysql_workload/work.jsonl                         一笔业务
    │ 同轮 work_id
    └─ <id>_mysql_workload/request.jsonl              每条 SQL 在客户端的时长
          │ 同轮 work_id + request_id
          └─ <id>_mysql/request.jsonl                 每条命令在服务器内的时长和 tid
                │ 同轮 work_id + request_id + tid
                ├─ cpu.jsonl                          一条请求的 CPU 状态汇总
                ├─ lock.jsonl / io.jsonl              命中对应路径时才可能有
                ├─ userspace.jsonl                    命中过的阶段及其累计时长
                ├─ scheduler_request.jsonl            已实际观察到的调度动作
                └─ offcpu.jsonl                       一次请求可有多次睡眠
                       └─ stack.jsonl                 按栈 ID 查地址
```

做分析时应保留客户端原始行，对可选表使用左连接。先聚合一对多的阻塞事件，再和每请求一行的 CPU 表连接，避免重复累计。`wakeup.jsonl` 依赖 TID 与命令范围，`lock_dependency.jsonl` 依赖线程号和采样时刻，`background.jsonl、innodb.jsonl、scheduler.jsonl、block.jsonl` 主要按同机时间窗口对照。不要把一条数据库全局计数直接分摊给某个事务。

客户端与数据库分机后，各自的单调时钟原点不同。跨机器按实验编号和业务编号关联，分别在本机计算时长。不要用服务器的开始时间直接减去客户端的提交时间。

### 10.3 确认慢在哪里

1. 看两端 `metadata.json`，先核实启用了哪些项，检查写表失败、事件丢失、抓栈错误和未完成记录。再核对提交、完成、失败、拒绝和跨窗数量。
2. 从成功在线业务中按 `end_ns-submit_ns` 排序。若取最慢 1% 做诊断，保留它们的准确业务号，并拿同类型、同负载下的普通业务作比较。业务 P99 按整笔样本计算，不能把四条 SQL 各自的 P99 相加。
3. 对具体业务先算 `begin_ns-submit_ns`。这里已经很长时，先看发生器、空闲连接和上一笔工作的完成速度。若这里很短，再按客户端请求号找最慢命令。
4. 若某次 COMMIT 很慢，取其服务端 K。先判断命令内 `running_ns、ready_ns、blocked_ns` 各多长。再对照阶段、锁等待和调用栈。单纯看到 commit 与 redo 都很长，不代表出现了两段相互独立的等待。
5. 若 `ready_ns` 很大，区分唤醒等待和重新排队。再看同一批请求的 `scheduler_request.jsonl`、同一时段的各 CPU 竞争统计。若 `blocked_ns` 占主导，优先检查等锁或等日志的证据，以及依赖线程有没有长时间就绪等待。
6. 观察到某个现象和慢事务重合，只能提出解释。用相同业务序列、相同资源和相同采集开关，对照默认调度和 AppSched。打开发生频繁的详细探针后，另测采集本身带来的影响。

**举一个判断例子。** 如果一笔修改共用 3 毫秒，客户端先排队 2.4 毫秒，就不能把整笔 3 毫秒当作 MySQL 线程等 CPU 的时间。如果慢在服务器的 COMMIT，且其中 1.6 毫秒都处于 BLOCKED，直接提高睡眠中的连接线程优先级也不能让它立即运行。此时应查谁负责完成它等待的工作。只有线程已可运行，却迟迟没有被调度时，才有直接缩短这段等待的机会。

### 10.4 用当前代码做研究的边界

- **业务来源与线程角色**已经接入调度，任意 MySQL 客户端都能自动识别其业务意图的功能尚未实现。命令标签需要负载端配合。
- **按线程运行情况改变 BATCH 额度**已经实现。按业务进度、报表交付量或 P99 自动改两类权重仍未实现。`policy.cpp` 的职责止于读取并应用固定策略。
- **锁依赖采样**可辅助定位问题。目前没有完整逐次锁依赖追踪、时间片转让或锁持有者优先级继承。
- **已有数据可复算**，但当时没挂的探针无法事后补出请求级证据。上次 M2 可展示客户端尾延迟变化，不能由它还原每条 SQL 的 CPU 时间分布。

<a id="project"></a>

## 11. 配置、构建和实验文件

### 11.1 六个配置文件

| 文件 | 当前作用及默认设置 |
|---|---|
| [mysql_workload_init.yaml](../config/mysql_workload_init.yaml) | `dataset` 的种子、规模、价格关联所需的商品数、时间跨度与每笔明细数量 |
| [mysql_workload.yaml](../config/mysql_workload.yaml) | `mysql` 的 TCP、库名和登录参数由初始化与负载共用。`runner` 的 MIX、OPEN、预热 60 秒和测量 300 秒。单独运行 OLTP、OLAP 时分别 32 和 8 条连接，混合时 28 和 4。默认每秒 100 笔、每分钟 2 份，等待队列上限 4,096 和 32 |
| [classifier.yaml](../config/classifier.yaml) | 分类器入口的程序和配置文件列表 |
| [mysql_classifier.yaml](../config/mysql_classifier.yaml) | mysqld 路径、PID 文件、bpffs 根目录、查询本机 Performance Schema 的账户与套接字、密码环境变量名及分类规则 |
| [collector.yaml](../config/collector.yaml) | 实验名称、输出目录、刷写间隔。客户端默认开业务和请求。服务端默认开请求与 CPU，首次唤醒、锁、文件与设备、内部阶段、阻塞栈、后台、调度统计默认关。子项为真仍需其父模块 enabled 为真 |
| [scheduler.yaml](../config/scheduler.yaml) | 目标分类器配置、两类权重、时间片、额度、迁移扫描策略。单位微秒，权重和扫描数除外 |

以上是仓库配置。用于举例的 M2 用了独立配置，预热 15 秒、测量 60 秒，8 条在线连接、3 条分析连接，每秒 3,200 笔事务，每分钟 660 份报表。不要把仓库默认值当成上次实验参数。

### 11.2 为什么有 .bpf.c、.bpf.h、.skel.h 和 .cpp

[CMakeLists.txt](../CMakeLists.txt) 使用 C++17。`appsched_bpf` 通过 Clang 按 `bpfel` 和 x86 目标编译 BPF 对象，`bpftool gen skeleton` 生成同名 skeleton 头文件。`appsched_loader` 创建加载程序并链接 libbpf 和 yaml-cpp。三个构建开关分别为 `APPSCHED_BUILD_CLASSIFIER、APPSCHED_BUILD_COLLECTORS、APPSCHED_BUILD_SCHEDULER`。

| 层次 | 以 CPU 模块为例 | 内容 |
|---|---|---|
| 共享定义 | `cpu.h` | 两侧一致的数据字段和状态计算函数 |
| BPF 源码 | `cpu.bpf.c` 及包含的 `.bpf.h` | 在事件触发时由内核执行的程序及 Map 声明 |
| 生成物 | `build/generated/mysql_cpu.bpf.o、mysql_cpu.skel.h` | 编译结果和可供 C++ 打开、配置、加载、挂载的接口 |
| 用户态 | `cpu.cpp` | 决定挂什么探针、复用哪张表，定期取结果并写文件 |

当前生成 11 组 BPF 对象和 skeleton。分类器用 `mysql`，客户端采集用 `client_work、client_request`，服务端采集用 `mysql_cpu、mysql_lock、mysql_userspace、mysql_io、mysql_block、mysql_offcpu、mysql_background`，调度器用 `sched_main`。请求辅助代码内联在命令探针中，调度统计直接由调度器更新，所以没有另外两套独立的请求与调度采集 BPF 对象。

- [libbpf.cmake](../cmake/libbpf.cmake) 调用 `third_party/libbpf` 的 Makefile，生成静态库并安装构建目录内的头文件。libelf 和 zlib 仍由系统提供。
- [mysqlclient.cmake](../cmake/mysqlclient.cmake) 从 `third_party/mysqlclient` 引入头文件，复制官方 `libmysqlclient.so.24` 到 `build/lib`。初始化脚本直接引用第三方目录内的库。
- [yaml-cpp.cmake](../cmake/yaml-cpp.cmake) 将 `third_party/yaml-cpp` 作为静态库依赖，关闭附加工具和测试。Python 初始化脚本另外使用 PyYAML。
- `build/bin、build/lib、build/generated、build/include、build/third_party` 分别存程序、库、BPF 生成物、构建头文件和依赖中间产物。通常从手写的 C/C++ 或 CMake 修改，生成文件会在构建时更新。

### 11.3 项目文档与离线脚本

[README](../README.md) 是项目入口，[DESIGN](../DESIGN.md) 讲整体思路，[DEVELOPMENT](../DEVELOPMENT.md) 包含后续计划。各模块独立文档有 [初始化](mysql_workload_init_readme.md)、[负载](mysql_workload_readme.md)、[分类](classifier_readme.md)、[采集](collector_readme.md) 和 [调度](scheduler_readme.md)。规划内容与已实现代码要分开看。

`analysis/` 与 `scripts/` 当前为空。实验目录已有独立复算脚本，它们针对当时的固定速率、工作类型和记录格式编写，未形成解析所有服务端采集文件的统一分析程序。

| 目录 | 文件及用途 |
|---|---|
| [早期纯在线与混合组](../results/oltp_mix_kvm_3200_11/README.md) | `calibration.csv` 保存标定结果，`runs.csv` 保存各次运行，`summary.csv、diagnosis.csv` 汇总与诊断。`records.tar.gz` 为本轮归档 |
| [连接与 Redo 对照](../results/mix_priority_kvm_3200_11/README.md) | [analyze.py](../results/mix_priority_kvm_3200_11/analyze.py) 的 `read_tasks` 核对业务号、请求数并切掉预热，`percentile、metrics、response` 计算时延和完成数，`diagnostic` 通过 `lines、innodb、cpu、schedstat` 读取计数并核对角色，`one_second` 观察短时波动，`save` 写 `summary.csv、diagnostics.csv、windows.csv`。原始数据在 `records.tar.gz` |
| [负载与权重筛选](../results/load_calibration_kvm/README.md) | [analyze.py](../results/load_calibration_kvm/analyze.py) 的 `read_batch` 读试验计划，`group` 验证调度状态、任务和数据库计数。`quantile、rate_metrics` 计算时延和窗口完成量。`load_cpu` 通过 `read` 取进程和 CPU 快照，`scheduling_metrics` 通过 `redo` 读取日志线程调度统计，`status` 读 InnoDB 状态。写 [summary.csv](../results/load_calibration_kvm/summary.csv)。原始记录和临时新订单生成脚本在 `records.tar.gz` |

最后一份复算脚本里的 `ok` 是测量段计划提交、最终成功的数量，`in_window` 是测量段内完成的数量，可能包含预热末尾提交的任务，`after_window` 是本段计划提交但结束时仍未完成的成功任务。`tp_planned_p99_ms` 参考计划时刻，`tp_p99_ms` 参考实际提交时刻。出现排队时，区分它们才能判断发送端是否已经落后。

<a id="index"></a>

## 12. 源码索引

下面列出本项目手写源码、配置、构建文件和实验复算脚本。链接指向本次阅读时的行号。编辑后若行号变化，可按符号名搜索。外部库、构建生成文件和归档副本不重复展开。表内分组以所在目录为准。

### 根目录与构建

| 文件 | 结构、表或函数所在行 |
|---|---|
| [CMakeLists.txt](../CMakeLists.txt) | [`mysql_workload` 19](../CMakeLists.txt#L19) · [`appsched_bpf` 43](../CMakeLists.txt#L43) · [`appsched_loader` 61](../CMakeLists.txt#L61) · [`mysql_classifier` 76](../CMakeLists.txt#L76) · [`classifier` 80](../CMakeLists.txt#L80) · [`workload_collector` 89](../CMakeLists.txt#L89) · [`mysql_collector` 102](../CMakeLists.txt#L102) · [`scheduler` 120](../CMakeLists.txt#L120) |
| [cmake/libbpf.cmake](../cmake/libbpf.cmake) | [`build_libbpf` 27](../cmake/libbpf.cmake#L27) · [`libbpf` 29](../cmake/libbpf.cmake#L29) |
| [cmake/mysqlclient.cmake](../cmake/mysqlclient.cmake) | [`mysqlclient` 6](../cmake/mysqlclient.cmake#L6) |
| [cmake/yaml-cpp.cmake](../cmake/yaml-cpp.cmake) | [`third_party/yaml-cpp` 7](../cmake/yaml-cpp.cmake#L7) |
### config

| 文件 | 结构、表或函数所在行 |
|---|---|
| [config/classifier.yaml](../config/classifier.yaml) | [`classifiers` 1](../config/classifier.yaml#L1) |
| [config/collector.yaml](../config/collector.yaml) | [`experiment` 1](../config/collector.yaml#L1) · [`mysql_workload` 6](../config/collector.yaml#L6) · [`mysql` 11](../config/collector.yaml#L11) |
| [config/mysql_classifier.yaml](../config/mysql_classifier.yaml) | [`mysql` 1](../config/mysql_classifier.yaml#L1) |
| [config/mysql_workload.yaml](../config/mysql_workload.yaml) | [`mysql` 2](../config/mysql_workload.yaml#L2) · [`runner` 9](../config/mysql_workload.yaml#L9) · [`oltp` 16](../config/mysql_workload.yaml#L16) · [`olap` 25](../config/mysql_workload.yaml#L25) · [`mix` 34](../config/mysql_workload.yaml#L34) |
| [config/mysql_workload_init.yaml](../config/mysql_workload_init.yaml) | [`dataset` 1](../config/mysql_workload_init.yaml#L1) |
| [config/scheduler.yaml](../config/scheduler.yaml) | [`classifier` 2](../config/scheduler.yaml#L2) · [`latency` 7](../config/scheduler.yaml#L7) · [`batch` 13](../config/scheduler.yaml#L13) · [`balance` 21](../config/scheduler.yaml#L21) |
### common

| 文件 | 结构、表或函数所在行 |
|---|---|
| [common/mysql_context.bpf.h](../common/mysql_context.bpf.h) | [`context_map` 11](../common/mysql_context.bpf.h#L11) |
| [common/mysql_request.h](../common/mysql_request.h) | [`mysql_business_type` 6](../common/mysql_request.h#L6) · [`request_context` 12](../common/mysql_request.h#L12) · [`request_key` 22](../common/mysql_request.h#L22) |
| [common/mysql_session.h](../common/mysql_session.h) | [`MySQLSession` 12](../common/mysql_session.h#L12) · [`MySQLSession` 16](../common/mysql_session.h#L16) · [`query` 29](../common/mysql_session.h#L29) |
| [common/task.h](../common/task.h) | [`app_type` 6](../common/task.h#L6) · [`task_class` 12](../common/task.h#L12) · [`appsched_thread_info` 19](../common/task.h#L19) |
| [common/thread_map.bpf.h](../common/thread_map.bpf.h) | [`thread_map` 11](../common/thread_map.bpf.h#L11) |
### mysql_workload_init

| 文件 | 结构、表或函数所在行 |
|---|---|
| [mysql_workload_init/dataset.sql](../mysql_workload_init/dataset.sql) | [`customers` 2](../mysql_workload_init/dataset.sql#L2) · [`products` 9](../mysql_workload_init/dataset.sql#L9) · [`orders` 17](../mysql_workload_init/dataset.sql#L17) · [`order_items` 31](../mysql_workload_init/dataset.sql#L31) |
| [mysql_workload_init/init.py](../mysql_workload_init/init.py) | [`connect` 26](../mysql_workload_init/init.py#L26) · [`execute` 39](../mysql_workload_init/init.py#L39) · [`has_rows` 45](../mysql_workload_init/init.py#L45) · [`batches` 57](../mysql_workload_init/init.py#L57) · [`money` 63](../mysql_workload_init/init.py#L63) · [`create_catalog` 68](../mysql_workload_init/init.py#L68) · [`create_orders` 86](../mysql_workload_init/init.py#L86) · [`initialize` 119](../mysql_workload_init/init.py#L119) · [`main` 136](../mysql_workload_init/init.py#L136) |
### mysql_workload

| 文件 | 结构、表或函数所在行 |
|---|---|
| [mysql_workload/mysql_client.cpp](../mysql_workload/mysql_client.cpp) | [`request_begin` 7](../mysql_workload/mysql_client.cpp#L7) · [`request_end` 12](../mysql_workload/mysql_client.cpp#L12) · [`connect_mysql` 17](../mysql_workload/mysql_client.cpp#L17) · [`query` 36](../mysql_workload/mysql_client.cpp#L36) · [`execute_request` 47](../mysql_workload/mysql_client.cpp#L47) |
| [mysql_workload/mysql_client.h](../mysql_workload/mysql_client.h) | [`Connection` 9](../mysql_workload/mysql_client.h#L9) · [`Result` 10](../mysql_workload/mysql_client.h#L10) · [`connect_mysql` 13](../mysql_workload/mysql_client.h#L13) · [`query` 16](../mysql_workload/mysql_client.h#L16) · [`execute_request` 19](../mysql_workload/mysql_client.h#L19) |
| [mysql_workload/olap/olap.cpp](../mysql_workload/olap/olap.cpp) | [`run_report` 7](../mysql_workload/olap/olap.cpp#L7) · [`sales_summary` 19](../mysql_workload/olap/olap.cpp#L19) · [`product_sales` 25](../mysql_workload/olap/olap.cpp#L25) · [`category_sales` 32](../mysql_workload/olap/olap.cpp#L32) |
| [mysql_workload/olap/olap.h](../mysql_workload/olap/olap.h) | [`sales_summary` 6](../mysql_workload/olap/olap.h#L6) · [`product_sales` 9](../mysql_workload/olap/olap.h#L9) · [`category_sales` 12](../mysql_workload/olap/olap.h#L12) |
| [mysql_workload/oltp/oltp.cpp](../mysql_workload/oltp/oltp.cpp) | [`query_order_status` 7](../mysql_workload/oltp/oltp.cpp#L7) · [`query_order_detail` 14](../mysql_workload/oltp/oltp.cpp#L14) · [`update_delivery_slot` 23](../mysql_workload/oltp/oltp.cpp#L23) |
| [mysql_workload/oltp/oltp.h](../mysql_workload/oltp/oltp.h) | [`query_order_status` 6](../mysql_workload/oltp/oltp.h#L6) · [`query_order_detail` 9](../mysql_workload/oltp/oltp.h#L9) · [`update_delivery_slot` 12](../mysql_workload/oltp/oltp.h#L12) |
| [mysql_workload/runner/main.cpp](../mysql_workload/runner/main.cpp) | [`tasks` 11](../mysql_workload/runner/main.cpp#L11) · [`positive` 21](../mysql_workload/runner/main.cpp#L21) · [`read_load` 29](../mysql_workload/runner/main.cpp#L29) · [`read_plan` 64](../mysql_workload/runner/main.cpp#L64) · [`main` 88](../mysql_workload/runner/main.cpp#L88) |
| [mysql_workload/runner/runner.cpp](../mysql_workload/runner/runner.cpp) | [`Clock` 16](../mysql_workload/runner/runner.cpp#L16) · [`Ns` 17](../mysql_workload/runner/runner.cpp#L17) · [`work_submit` 20](../mysql_workload/runner/runner.cpp#L20) · [`work_begin` 27](../mysql_workload/runner/runner.cpp#L27) · [`work_end` 32](../mysql_workload/runner/runner.cpp#L32) · [`Order` 39](../mysql_workload/runner/runner.cpp#L39) · [`Group` 45](../mysql_workload/runner/runner.cpp#L45) · [`Group` 61](../mysql_workload/runner/runner.cpp#L61) · [`Run` 65](../mysql_workload/runner/runner.cpp#L65) · [`fail` 73](../mysql_workload/runner/runner.cpp#L73) · [`load_targets` 80](../mysql_workload/runner/runner.cpp#L80) · [`select_oltp_target` 116](../mysql_workload/runner/runner.cpp#L116) · [`make_work` 128](../mysql_workload/runner/runner.cpp#L128) · [`take_work` 141](../mysql_workload/runner/runner.cpp#L141) · [`worker` 160](../mysql_workload/runner/runner.cpp#L160) · [`next_arrival` 182](../mysql_workload/runner/runner.cpp#L182) · [`submit` 189](../mysql_workload/runner/runner.cpp#L189) · [`run_workload` 217](../mysql_workload/runner/runner.cpp#L217) |
| [mysql_workload/runner/runner.h](../mysql_workload/runner/runner.h) | [`Load` 8](../mysql_workload/runner/runner.h#L8) · [`Plan` 19](../mysql_workload/runner/runner.h#L19) · [`run_workload` 27](../mysql_workload/runner/runner.h#L27) |
| [mysql_workload/workload.h](../mysql_workload/workload.h) | [`WORKLOAD_PROBE` 10](../mysql_workload/workload.h#L10) · [`WORKLOAD_PROBE` 12](../mysql_workload/workload.h#L12) · [`TaskType` 19](../mysql_workload/workload.h#L19) · [`Task` 29](../mysql_workload/workload.h#L29) · [`Work` 37](../mysql_workload/workload.h#L37) |
### classifier

| 文件 | 结构、表或函数所在行 |
|---|---|
| [classifier/classifier.cpp](../classifier/classifier.cpp) | [`start_classifier` 15](../classifier/classifier.cpp#L15) · [`main` 29](../classifier/classifier.cpp#L29) |
| [classifier/mysql/mysql.bpf.c](../classifier/mysql/mysql.bpf.c) | [`accepting` 6](../classifier/mysql/mysql.bpf.c#L6) · [`current_mysql_tid` 9](../classifier/mysql/mysql.bpf.c#L9) · [`set_class` 16](../classifier/mysql/mysql.bpf.c#L16) · [`accept_begin` 29](../classifier/mysql/mysql.bpf.c#L29) · [`accept_end` 38](../classifier/mysql/mysql.bpf.c#L38) · [`new_thread` 47](../classifier/mysql/mysql.bpf.c#L47) · [`rename_thread` 59](../classifier/mysql/mysql.bpf.c#L59) · [`connection_begin` 74](../classifier/mysql/mysql.bpf.c#L74) · [`classify_request` 83](../classifier/mysql/mysql.bpf.c#L83) · [`request_begin` 115](../classifier/mysql/mysql.bpf.c#L115) · [`request_end` 125](../classifier/mysql/mysql.bpf.c#L125) · [`thread_exit` 139](../classifier/mysql/mysql.bpf.c#L139) |
| [classifier/mysql/mysql.bpf.h](../classifier/mysql/mysql.bpf.h) | [`mysql_param` 6](../classifier/mysql/mysql.bpf.h#L6) · [`mysql_query` 17](../classifier/mysql/mysql.bpf.h#L17) · [`read_integer` 32](../classifier/mysql/mysql.bpf.h#L32) · [`read_tags` 47](../classifier/mysql/mysql.bpf.h#L47) · [`background_type` 76](../classifier/mysql/mysql.bpf.h#L76) |
| [classifier/mysql/mysql.cpp](../classifier/mysql/mysql.cpp) | [`check` 28](../classifier/mysql/mysql.cpp#L28) · [`read_config` 34](../classifier/mysql/mysql.cpp#L34) · [`configure_bpf` 61](../classifier/mysql/mysql.cpp#L61) · [`pin_maps` 79](../classifier/mysql/mysql.cpp#L79) · [`checked_link` 97](../classifier/mysql/mysql.cpp#L97) · [`attach_uprobe` 104](../classifier/mysql/mysql.cpp#L104) · [`attach_probes` 113](../classifier/mysql/mysql.cpp#L113) · [`wait_for_exit` 130](../classifier/mysql/mysql.cpp#L130) · [`main` 138](../classifier/mysql/mysql.cpp#L138) |
| [classifier/mysql/mysql_classifier.h](../classifier/mysql/mysql_classifier.h) | [`mysql_type` 7](../classifier/mysql/mysql_classifier.h#L7) · [`mysql_config` 20](../classifier/mysql/mysql_classifier.h#L20) · [`register_existing_threads` 30](../classifier/mysql/mysql_classifier.h#L30) |
| [classifier/mysql/mysql_init.cpp](../classifier/mysql/mysql_init.cpp) | [`mysql_thread_type` 11](../classifier/mysql/mysql_init.cpp#L11) · [`register_existing_threads` 31](../classifier/mysql/mysql_init.cpp#L31) |
### collector

| 文件 | 结构、表或函数所在行 |
|---|---|
| [collector/mysql/background/background.bpf.c](../collector/mysql/background/background.bpf.c) | [`task_struct` 11](../collector/mysql/background/background.bpf.c#L11) · [`background_map` 21](../collector/mysql/background/background.bpf.c#L21) · [`background_switch` 25](../collector/mysql/background/background.bpf.c#L25) · [`background_wakeup` 52](../collector/mysql/background/background.bpf.c#L52) · [`background_exit` 69](../collector/mysql/background/background.bpf.c#L69) |
| [collector/mysql/background/background.cpp](../collector/mysql/background/background.cpp) | [`Snapshot` 12](../collector/mysql/background/background.cpp#L12) · [`sample_threads` 20](../collector/mysql/background/background.cpp#L20) · [`sample_innodb` 64](../collector/mysql/background/background.cpp#L64) · [`collect_background` 76](../collector/mysql/background/background.cpp#L76) |
| [collector/mysql/block/block.bpf.c](../collector/mysql/block/block.bpf.c) | [`gendisk` 11](../collector/mysql/block/block.bpf.c#L11) · [`request_queue` 15](../collector/mysql/block/block.bpf.c#L15) · [`request` 18](../collector/mysql/block/block.bpf.c#L18) · [`block_map` 30](../collector/mysql/block/block.bpf.c#L30) · [`completions` 36](../collector/mysql/block/block.bpf.c#L36) · [`rq_insert` 40](../collector/mysql/block/block.bpf.c#L40) · [`rq_issue` 54](../collector/mysql/block/block.bpf.c#L54) · [`rq_requeue` 75](../collector/mysql/block/block.bpf.c#L75) · [`rq_complete` 90](../collector/mysql/block/block.bpf.c#L90) |
| [collector/mysql/block/block.cpp](../collector/mysql/block/block.cpp) | [`write_device` 9](../collector/mysql/block/block.cpp#L9) · [`collect_io` 20](../collector/mysql/block/block.cpp#L20) |
| [collector/mysql/block/block.h](../collector/mysql/block/block.h) | [`io_stats` 6](../collector/mysql/block/block.h#L6) · [`device_io` 21](../collector/mysql/block/block.h#L21) |
| [collector/mysql/block/io.bpf.c](../collector/mysql/block/io.bpf.c) | [`inode` 6](../collector/mysql/block/io.bpf.c#L6) · [`file` 10](../collector/mysql/block/io.bpf.c#L10) · [`io_map` 15](../collector/mysql/block/io.bpf.c#L15) · [`io_begin` 18](../collector/mysql/block/io.bpf.c#L18) · [`operation` 36](../collector/mysql/block/io.bpf.c#L36) · [`io_end` 39](../collector/mysql/block/io.bpf.c#L39) · [`read_enter` 73](../collector/mysql/block/io.bpf.c#L73) · [`read_leave` 80](../collector/mysql/block/io.bpf.c#L80) · [`write_enter` 87](../collector/mysql/block/io.bpf.c#L87) · [`write_leave` 94](../collector/mysql/block/io.bpf.c#L94) · [`sync_enter` 101](../collector/mysql/block/io.bpf.c#L101) · [`sync_leave` 108](../collector/mysql/block/io.bpf.c#L108) |
| [collector/mysql/collect.bpf.h](../collector/mysql/collect.bpf.h) | [`task_struct` 19](../collector/mysql/collect.bpf.h#L19) · [`current_request` 25](../collector/mysql/collect.bpf.h#L25) · [`REQUEST_TABLE` 32](../collector/mysql/collect.bpf.h#L32) |
| [collector/mysql/cpu/cpu.bpf.c](../collector/mysql/cpu/cpu.bpf.c) | [`cpu_map` 10](../collector/mysql/cpu/cpu.bpf.c#L10) · [`wake_map` 18](../collector/mysql/cpu/cpu.bpf.c#L18) · [`wakeups` 24](../collector/mysql/cpu/cpu.bpf.c#L24) · [`command_enter` 28](../collector/mysql/cpu/cpu.bpf.c#L28) · [`command_leave` 42](../collector/mysql/cpu/cpu.bpf.c#L42) · [`cpu_exit` 59](../collector/mysql/cpu/cpu.bpf.c#L59) · [`on_out` 67](../collector/mysql/cpu/cpu.bpf.c#L67) · [`cpu_switch` 92](../collector/mysql/cpu/cpu.bpf.c#L92) · [`cpu_wakeup` 116](../collector/mysql/cpu/cpu.bpf.c#L116) |
| [collector/mysql/cpu/cpu.cpp](../collector/mysql/cpu/cpu.cpp) | [`write_wakeup` 10](../collector/mysql/cpu/cpu.cpp#L10) · [`write_cpu` 20](../collector/mysql/cpu/cpu.cpp#L20) · [`collect_cpu` 41](../collector/mysql/cpu/cpu.cpp#L41) |
| [collector/mysql/cpu/cpu.h](../collector/mysql/cpu/cpu.h) | [`execution_state` 6](../collector/mysql/cpu/cpu.h#L6) · [`cpu_stats` 14](../collector/mysql/cpu/cpu.h#L14) · [`account` 34](../collector/mysql/cpu/cpu.h#L34) · [`switch_out` 58](../collector/mysql/cpu/cpu.h#L58) · [`wake_up` 71](../collector/mysql/cpu/cpu.h#L71) · [`switch_in` 81](../collector/mysql/cpu/cpu.h#L81) · [`command_wakeup` 91](../collector/mysql/cpu/cpu.h#L91) |
| [collector/mysql/lock/lock.bpf.c](../collector/mysql/lock/lock.bpf.c) | [`lock_map` 5](../collector/mysql/lock/lock.bpf.c#L5) · [`lock_enter` 9](../collector/mysql/lock/lock.bpf.c#L9) · [`lock_leave` 27](../collector/mysql/lock/lock.bpf.c#L27) |
| [collector/mysql/lock/lock.cpp](../collector/mysql/lock/lock.cpp) | [`dependencies` 9](../collector/mysql/lock/lock.cpp#L9) · [`collect_lock` 23](../collector/mysql/lock/lock.cpp#L23) |
| [collector/mysql/mysql_collector.cpp](../collector/mysql/mysql_collector.cpp) | [`PinnedMap::PinnedMap` 10](../collector/mysql/mysql_collector.cpp#L10) · [`PinnedMap::~PinnedMap` 22](../collector/mysql/mysql_collector.cpp#L22) · [`mysql_pid` 31](../collector/mysql/mysql_collector.cpp#L31) · [`Server::Server` 39](../collector/mysql/mysql_collector.cpp#L39) · [`Server::consume` 44](../collector/mysql/mysql_collector.cpp#L44) · [`write_key` 82](../collector/mysql/mysql_collector.cpp#L82) · [`now_ns` 87](../collector/mysql/mysql_collector.cpp#L87) · [`probe` 94](../collector/mysql/mysql_collector.cpp#L94) · [`events` 108](../collector/mysql/mysql_collector.cpp#L108) · [`fail` 116](../collector/mysql/mysql_collector.cpp#L116) · [`collect` 124](../collector/mysql/mysql_collector.cpp#L124) · [`main` 231](../collector/mysql/mysql_collector.cpp#L231) |
| [collector/mysql/mysql_collector.h](../collector/mysql/mysql_collector.h) | [`Batch` 15](../collector/mysql/mysql_collector.h#L15) · [`Counts` 22](../collector/mysql/mysql_collector.h#L22) · [`PinnedMap` 31](../collector/mysql/mysql_collector.h#L31) · [`Flush` 42](../collector/mysql/mysql_collector.h#L42) · [`Sample` 43](../collector/mysql/mysql_collector.h#L43) · [`Server` 46](../collector/mysql/mysql_collector.h#L46) · [`open_probe` 70](../collector/mysql/mysql_collector.h#L70) · [`write_key` 80](../collector/mysql/mysql_collector.h#L80) · [`now_ns` 83](../collector/mysql/mysql_collector.h#L83) · [`Link` 85](../collector/mysql/mysql_collector.h#L85) · [`probe` 88](../collector/mysql/mysql_collector.h#L88) · [`Ring` 90](../collector/mysql/mysql_collector.h#L90) · [`events` 93](../collector/mysql/mysql_collector.h#L93) · [`read_events` 97](../collector/mysql/mysql_collector.h#L97) · [`export_rows` 111](../collector/mysql/mysql_collector.h#L111) · [`Module` 138](../collector/mysql/mysql_collector.h#L138) · [`collect_cpu` 140](../collector/mysql/mysql_collector.h#L140) · [`collect_lock` 142](../collector/mysql/mysql_collector.h#L142) · [`collect_io` 144](../collector/mysql/mysql_collector.h#L144) · [`collect_stages` 146](../collector/mysql/mysql_collector.h#L146) · [`collect_offcpu` 148](../collector/mysql/mysql_collector.h#L148) · [`collect_background` 150](../collector/mysql/mysql_collector.h#L150) · [`collect_scheduler` 152](../collector/mysql/mysql_collector.h#L152) · [`collect_requests` 155](../collector/mysql/mysql_collector.h#L155) |
| [collector/mysql/offcpu/offcpu.bpf.c](../collector/mysql/offcpu/offcpu.bpf.c) | [`offcpu_map` 16](../collector/mysql/offcpu/offcpu.bpf.c#L16) · [`stack_map` 24](../collector/mysql/offcpu/offcpu.bpf.c#L24) · [`sleeps` 30](../collector/mysql/offcpu/offcpu.bpf.c#L30) · [`sleep_begin` 34](../collector/mysql/offcpu/offcpu.bpf.c#L34) · [`sleep_end` 58](../collector/mysql/offcpu/offcpu.bpf.c#L58) |
| [collector/mysql/offcpu/offcpu.cpp](../collector/mysql/offcpu/offcpu.cpp) | [`SleepOutput` 10](../collector/mysql/offcpu/offcpu.cpp#L10) · [`write_sleep` 16](../collector/mysql/offcpu/offcpu.cpp#L16) · [`write_stacks` 30](../collector/mysql/offcpu/offcpu.cpp#L30) · [`snapshot` 43](../collector/mysql/offcpu/offcpu.cpp#L43) · [`collect_offcpu` 52](../collector/mysql/offcpu/offcpu.cpp#L52) |
| [collector/mysql/offcpu/offcpu.h](../collector/mysql/offcpu/offcpu.h) | [`sleep_event` 6](../collector/mysql/offcpu/offcpu.h#L6) · [`stack_trace` 15](../collector/mysql/offcpu/offcpu.h#L15) |
| [collector/mysql/request/request.bpf.h](../collector/mysql/request/request.bpf.h) | [`request_map` 7](../collector/mysql/request/request.bpf.h#L7) · [`collect_request_begin` 10](../collector/mysql/request/request.bpf.h#L10) · [`collect_request_end` 30](../collector/mysql/request/request.bpf.h#L30) |
| [collector/mysql/request/request.cpp](../collector/mysql/request/request.cpp) | [`collect_requests` 6](../collector/mysql/request/request.cpp#L6) |
| [collector/mysql/request/request.h](../collector/mysql/request/request.h) | [`request_stats` 6](../collector/mysql/request/request.h#L6) |
| [collector/mysql/scheduler/scheduler.cpp](../collector/mysql/scheduler/scheduler.cpp) | [`write_stats` 7](../collector/mysql/scheduler/scheduler.cpp#L7) · [`collect_scheduler` 33](../collector/mysql/scheduler/scheduler.cpp#L33) |
| [collector/mysql/span.h](../collector/mysql/span.h) | [`span` 6](../collector/mysql/span.h#L6) · [`enter_span` 15](../collector/mysql/span.h#L15) · [`leave_span` 22](../collector/mysql/span.h#L22) |
| [collector/mysql/userspace/userspace.bpf.c](../collector/mysql/userspace/userspace.bpf.c) | [`userspace_map` 5](../collector/mysql/userspace/userspace.bpf.c#L5) · [`record_stage` 8](../collector/mysql/userspace/userspace.bpf.c#L8) · [`stage_enter` 29](../collector/mysql/userspace/userspace.bpf.c#L29) · [`stage_leave` 39](../collector/mysql/userspace/userspace.bpf.c#L39) |
| [collector/mysql/userspace/userspace.cpp](../collector/mysql/userspace/userspace.cpp) | [`collect_stages` 8](../collector/mysql/userspace/userspace.cpp#L8) |
| [collector/mysql/userspace/userspace.h](../collector/mysql/userspace/userspace.h) | [`stage_id` 6](../collector/mysql/userspace/userspace.h#L6) · [`stages` 9](../collector/mysql/userspace/userspace.h#L9) |
| [collector/mysql_workload/request.bpf.c](../collector/mysql_workload/request.bpf.c) | [`client_request_map` 17](../collector/mysql_workload/request.bpf.c#L17) · [`request_begin` 21](../collector/mysql_workload/request.bpf.c#L21) · [`request_end` 32](../collector/mysql_workload/request.bpf.c#L32) |
| [collector/mysql_workload/work.bpf.c](../collector/mysql_workload/work.bpf.c) | [`client_work_map` 17](../collector/mysql_workload/work.bpf.c#L17) · [`work_submit` 21](../collector/mysql_workload/work.bpf.c#L21) · [`work_begin` 35](../collector/mysql_workload/work.bpf.c#L35) · [`work_end` 46](../collector/mysql_workload/work.bpf.c#L46) |
| [collector/mysql_workload/workload_collector.cpp](../collector/mysql_workload/workload_collector.cpp) | [`attach` 13](../collector/mysql_workload/workload_collector.cpp#L13) · [`write_work` 24](../collector/mysql_workload/workload_collector.cpp#L24) · [`write_request` 43](../collector/mysql_workload/workload_collector.cpp#L43) · [`keep_map` 53](../collector/mysql_workload/workload_collector.cpp#L53) · [`export_loop` 63](../collector/mysql_workload/workload_collector.cpp#L63) · [`collect` 79](../collector/mysql_workload/workload_collector.cpp#L79) · [`main` 140](../collector/mysql_workload/workload_collector.cpp#L140) |
| [collector/mysql_workload/workload_collector.h](../collector/mysql_workload/workload_collector.h) | [`work_state` 6](../collector/mysql_workload/workload_collector.h#L6) · [`work_stats` 14](../collector/mysql_workload/workload_collector.h#L14) · [`client_request_key` 25](../collector/mysql_workload/workload_collector.h#L25) · [`client_request_stats` 32](../collector/mysql_workload/workload_collector.h#L32) |
| [collector/output.h](../collector/output.h) | [`File` 24](../collector/output.h#L24) · [`stop` 29](../collector/output.h#L29) · [`check` 34](../collector/output.h#L34) · [`Experiment` 40](../collector/output.h#L40) · [`Experiment` 46](../collector/output.h#L46) · [`open_file` 70](../collector/output.h#L70) · [`metadata` 79](../collector/output.h#L79) · [`wait` 91](../collector/output.h#L91) · [`flush_file` 99](../collector/output.h#L99) · [`erase_records` 106](../collector/output.h#L106) · [`scan_map` 115](../collector/output.h#L115) · [`export_completed` 135](../collector/output.h#L135) |
### scheduler

| 文件 | 结构、表或函数所在行 |
|---|---|
| [scheduler/bpf/class_policy.bpf.h](../scheduler/bpf/class_policy.bpf.h) | [`class_decision` 7](../scheduler/bpf/class_policy.bpf.h#L7) · [`decide_class` 14](../scheduler/bpf/class_policy.bpf.h#L14) · [`head_vruntime` 45](../scheduler/bpf/class_policy.bpf.h#L45) · [`arbitrate_cpu` 56](../scheduler/bpf/class_policy.bpf.h#L56) · [`start_slice` 105](../scheduler/bpf/class_policy.bpf.h#L105) |
| [scheduler/bpf/cpu_queue.bpf.h](../scheduler/bpf/cpu_queue.bpf.h) | [`cpu_load` 7](../scheduler/bpf/cpu_queue.bpf.h#L7) · [`migration_cost` 15](../scheduler/bpf/cpu_queue.bpf.h#L15) · [`batch_pick_cpu` 23](../scheduler/bpf/cpu_queue.bpf.h#L23) · [`empty_cpu` 50](../scheduler/bpf/cpu_queue.bpf.h#L50) · [`sched_select_cpu` 58](../scheduler/bpf/cpu_queue.bpf.h#L58) · [`sched_enqueue` 85](../scheduler/bpf/cpu_queue.bpf.h#L85) |
| [scheduler/bpf/dispatch.bpf.h](../scheduler/bpf/dispatch.bpf.h) | [`steal_task` 7](../scheduler/bpf/dispatch.bpf.h#L7) · [`try_keep_running` 35](../scheduler/bpf/dispatch.bpf.h#L35) · [`count_depth` 76](../scheduler/bpf/dispatch.bpf.h#L76) · [`sched_dispatch` 90](../scheduler/bpf/dispatch.bpf.h#L90) |
| [scheduler/bpf/runtime.bpf.h](../scheduler/bpf/runtime.bpf.h) | [`weighted_time` 7](../scheduler/bpf/runtime.bpf.h#L7) · [`class_weight` 13](../scheduler/bpf/runtime.bpf.h#L13) · [`base_slice` 19](../scheduler/bpf/runtime.bpf.h#L19) · [`activate_class` 25](../scheduler/bpf/runtime.bpf.h#L25) · [`reset_batch_epoch` 35](../scheduler/bpf/runtime.bpf.h#L35) · [`rebase_vruntime` 42](../scheduler/bpf/runtime.bpf.h#L42) · [`batch_start_epoch` 80](../scheduler/bpf/runtime.bpf.h#L80) · [`charge_batch` 99](../scheduler/bpf/runtime.bpf.h#L99) · [`charge_runtime` 111](../scheduler/bpf/runtime.bpf.h#L111) · [`advance_task_vtime` 138](../scheduler/bpf/runtime.bpf.h#L138) |
| [scheduler/bpf/sched_main.bpf.c](../scheduler/bpf/sched_main.bpf.c) | [`sched_init` 8](../scheduler/bpf/sched_main.bpf.c#L8) · [`sched_init_task` 24](../scheduler/bpf/sched_main.bpf.c#L24) · [`sched_enable` 31](../scheduler/bpf/sched_main.bpf.c#L31) · [`sched_runnable` 40](../scheduler/bpf/sched_main.bpf.c#L40) · [`sched_running` 53](../scheduler/bpf/sched_main.bpf.c#L53) · [`sched_tick` 94](../scheduler/bpf/sched_main.bpf.c#L94) · [`sched_stopping` 122](../scheduler/bpf/sched_main.bpf.c#L122) · [`sched_quiescent` 139](../scheduler/bpf/sched_main.bpf.c#L139) · [`sched_exit` 157](../scheduler/bpf/sched_main.bpf.c#L157) · [`appsched` 165](../scheduler/bpf/sched_main.bpf.c#L165) |
| [scheduler/bpf/sched_state.bpf.h](../scheduler/bpf/sched_state.bpf.h) | [`task_ctx` 18](../scheduler/bpf/sched_state.bpf.h#L18) · [`task_storage` 39](../scheduler/bpf/sched_state.bpf.h#L39) · [`cpu_ctxs` 46](../scheduler/bpf/sched_state.bpf.h#L46) · [`sched_stats` 54](../scheduler/bpf/sched_state.bpf.h#L54) · [`task_state` 57](../scheduler/bpf/sched_state.bpf.h#L57) · [`cpu_state` 63](../scheduler/bpf/sched_state.bpf.h#L63) · [`stats` 69](../scheduler/bpf/sched_state.bpf.h#L69) · [`sched_requests` 81](../scheduler/bpf/sched_state.bpf.h#L81) · [`decisions` 84](../scheduler/bpf/sched_state.bpf.h#L84) · [`task_source` 106](../scheduler/bpf/sched_state.bpf.h#L106) · [`sched_class` 114](../scheduler/bpf/sched_state.bpf.h#L114) · [`dsq_id` 120](../scheduler/bpf/sched_state.bpf.h#L120) · [`queued` 126](../scheduler/bpf/sched_state.bpf.h#L126) · [`min_ns` 133](../scheduler/bpf/sched_state.bpf.h#L133) |
| [scheduler/bpf/scx.bpf.h](../scheduler/bpf/scx.bpf.h) | [`sched_ext_entity` 11](../scheduler/bpf/scx.bpf.h#L11) · [`sched_entity` 19](../scheduler/bpf/scx.bpf.h#L19) · [`cpumask` 24](../scheduler/bpf/scx.bpf.h#L24) · [`task_struct` 29](../scheduler/bpf/scx.bpf.h#L29) · [`scx_exit_info` 38](../scheduler/bpf/scx.bpf.h#L38) · [`sched_ext_ops` 46](../scheduler/bpf/scx.bpf.h#L46) · [`bpf_iter_scx_dsq` 65](../scheduler/bpf/scx.bpf.h#L65) |
| [scheduler/policy.cpp](../scheduler/policy.cpp) | [`ns` 9](../scheduler/policy.cpp#L9) · [`read_policy` 14](../scheduler/policy.cpp#L14) · [`apply_policy` 45](../scheduler/policy.cpp#L45) |
| [scheduler/scheduler.cpp](../scheduler/scheduler.cpp) | [`check` 23](../scheduler/scheduler.cpp#L23) · [`thread_map_path` 29](../scheduler/scheduler.cpp#L29) · [`thread_map_id` 40](../scheduler/scheduler.cpp#L40) · [`bind_stats` 57](../scheduler/scheduler.cpp#L57) · [`cpu_property` 81](../scheduler/scheduler.cpp#L81) · [`init_cpus` 87](../scheduler/scheduler.cpp#L87) · [`wait_for_exit` 112](../scheduler/scheduler.cpp#L112) · [`print_stats` 125](../scheduler/scheduler.cpp#L125) · [`main` 156](../scheduler/scheduler.cpp#L156) |
| [scheduler/scheduler.h](../scheduler/scheduler.h) | [`sched_class_id` 7](../scheduler/scheduler.h#L7) · [`sched_source` 14](../scheduler/scheduler.h#L14) · [`sched_policy` 20](../scheduler/scheduler.h#L20) · [`cpu_class_ctx` 39](../scheduler/scheduler.h#L39) · [`cpu_ctx` 45](../scheduler/scheduler.h#L45) · [`source_stats` 57](../scheduler/scheduler.h#L57) · [`sched_stats` 64](../scheduler/scheduler.h#L64) · [`request_decisions` 85](../scheduler/scheduler.h#L85) · [`read_policy` 99](../scheduler/scheduler.h#L99) · [`apply_policy` 102](../scheduler/scheduler.h#L102) |
### results

| 文件 | 结构、表或函数所在行 |
|---|---|
| [results/load_calibration_kvm/analyze.py](../results/load_calibration_kvm/analyze.py) | [`quantile` 11](../results/load_calibration_kvm/analyze.py#L11) · [`rate_metrics` 16](../results/load_calibration_kvm/analyze.py#L16) · [`load_cpu` 46](../results/load_calibration_kvm/analyze.py#L46) · [`read` 47](../results/load_calibration_kvm/analyze.py#L47) · [`scheduling_metrics` 65](../results/load_calibration_kvm/analyze.py#L65) · [`redo` 66](../results/load_calibration_kvm/analyze.py#L66) · [`group` 78](../results/load_calibration_kvm/analyze.py#L78) · [`status` 127](../results/load_calibration_kvm/analyze.py#L127) · [`read_batch` 141](../results/load_calibration_kvm/analyze.py#L141) |
| [results/mix_priority_kvm_3200_11/analyze.py](../results/mix_priority_kvm_3200_11/analyze.py) | [`percentile` 14](../results/mix_priority_kvm_3200_11/analyze.py#L14) · [`metrics` 19](../results/mix_priority_kvm_3200_11/analyze.py#L19) · [`response` 22](../results/mix_priority_kvm_3200_11/analyze.py#L22) · [`save` 40](../results/mix_priority_kvm_3200_11/analyze.py#L40) · [`read_tasks` 47](../results/mix_priority_kvm_3200_11/analyze.py#L47) · [`diagnostic` 63](../results/mix_priority_kvm_3200_11/analyze.py#L63) · [`lines` 64](../results/mix_priority_kvm_3200_11/analyze.py#L64) · [`innodb` 67](../results/mix_priority_kvm_3200_11/analyze.py#L67) · [`cpu` 70](../results/mix_priority_kvm_3200_11/analyze.py#L70) · [`schedstat` 75](../results/mix_priority_kvm_3200_11/analyze.py#L75) · [`one_second` 118](../results/mix_priority_kvm_3200_11/analyze.py#L118) |
