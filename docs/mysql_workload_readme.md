# MySQL 负载生成模块的设计与实现

[项目概览](../README.md) · [实验数据初始化](mysql_workload_init_readme.md) · [负载配置](../config/mysql_workload.yaml) · [线程分类器](classifier_readme.md)

`mysql_workload` 负责生成在线事务和分析作业、向 MySQL 发送 SQL 并处理返回结果。每个工作线程独占一条持久连接，一项业务中的所有 SQL 均在这条连接上顺序执行。

负载程序提供五个函数供 Uprobe 挂载。它不记录业务耗时，不统计完成量，不创建实验目录或写入结果文件。[客户端采集器](collector_readme.md)按配置记录任务和 SQL 请求，负载程序也可独立运行。

## 1. 从配置到工作线程

[runner/main.cpp](../mysql_workload/runner/main.cpp) 中的 `main()` 读取 YAML，调用 `read_plan()` 确定业务组合、提交方式、运行时长和随机种子。每个启用的业务组由 `read_load()` 解析。`positive()` 读取需要大于零的参数，例如线程数和每项作业的统计天数。

| workload_mode | 在线工作线程数 | 分析工作线程数 |
|---|---|---|
| OLTP | oltp.workers | 不创建 |
| OLAP | 不创建 | olap.workers |
| MIX | mix.oltp_workers | mix.olap_workers |

MIX 只替换两组工作线程数。任务比例、提交速率、队列容量、报表范围仍从各自的配置段读取。线程数决定同一时间最多可以执行多少项业务，实际并发量还取决于任务到达速度和执行时间。

[runner/runner.h](../mysql_workload/runner/runner.h) 中的 `Load` 表示一组业务的配置，`Plan` 表示整轮运行计划。[workload.h](../mysql_workload/workload.h) 中的 `Task` 定义业务名称、类别、具体类型和执行函数。`Work` 表示一次执行，携带三个请求属性、任务指针、目标参数和报表范围。

[runner/runner.cpp](../mysql_workload/runner/runner.cpp) 中的 `run_workload()` 依次完成以下操作。

1. 为每组创建一个 `Group`，保存连接、业务比例表、候选数据和独立的随机序列。两组通过 `Run` 共用任务编号、开始和截止时刻。
2. 按工作线程数调用 `connect_mysql()` 建立连接。`load_targets()` 复用组内第一条连接，读取可用客户、近期订单、已付款订单或历史订单日期范围。准备查询不分配业务编号，也不触发业务探针。
3. 为每条连接创建一个 `worker()`，全部创建后发出统一启动信号。连接建立与数据准备不占用负载运行时间。
4. 按 CLOSED 或 OPEN 方式提交任务。预热和正式运行连续进行，提交时长等于 `warmup_seconds + duration_seconds`。程序只用单调时钟控制提交节奏和截止时刻。结束时等待已接收的任务执行完毕。

## 2. 两种负载生成方式

### CLOSED 固定并发

每个工作线程在 `take_work()` 中调用 `make_work()` 生成任务，随后直接执行。收到这项业务的全部响应后，线程才领取下一项。CLOSED 不使用任务队列，也不读取提交速率或队列容量。

```text
工作线程 → 领取一项业务 → 通过自己的连接执行 → 收齐结果 → 继续领取
```

这种方式适合比较相同并发数下的事务完成量和响应时间。数据库处理得越快，工作线程在相同时长内就能发起越多任务。两轮实验的提交数量可能不同。

### OPEN 固定到达速率

主线程运行 `submit()`。每个启用的业务组都有一个独立的先进先出队列。MIX 下，主线程比较两组下一次计划到达时间，选择较早的一项，等到该时刻再提交。两项同时到达时依次处理。

```text
                         ┌─ OLTP 队列 → OLTP 工作线程 → 各自的 MySQL 连接
主线程按计划逐项提交 ─────┤
                         └─ OLAP 队列 → OLAP 工作线程 → 各自的 MySQL 连接
```

`next_arrival()` 根据本组从 0 开始的任务序号、提交速率和统一起点计算下一次计划时刻。每次只生成一项任务。

| 配置 | 计划提交时刻 |
|---|---|
| transactions_per_second = 100 | 0、10、20、30 毫秒，依次递增 |
| jobs_per_minute = 2 | 0、30、60、90 秒，依次递增 |

主线程若被延迟，恢复运行后可能连续提交已到期的任务。队列有空位且未到截止时刻时，主线程接收该任务并通知一个工作线程。工作线程通过 `take_work()` 从队首取任务。队列为空时等待。队列已满时，主线程拒绝本次提交，继续处理后续任务。

这种方式适合比较相同计划到达速率下的响应时间。后续分析时需要同时核对成功提交量、拒绝量和提交后等待时间。只有成功接收的任务才会进入工作线程。

### 两种模式共用的任务生成逻辑

`make_work()` 按配置选择业务和参数。每个启用组的任务比例使用整数百分数，合计为 100。程序每生成 100 项就重新打乱一次比例表。完整的每组 100 项满足指定比例，实际完成比例还会受到拒绝和执行失败的影响。

`select_oltp_target()` 从近期订单中随机选择查询所需的客户编号或订单编号。修改配送时段时只使用已付款订单。默认的三种事务比例分别为 50%、30% 和 20%。

### 已付款订单如何循环使用

`load_targets()` 按订单编号读取近期订单，将已付款订单编号单独存入 `Group::paid`，用本组随机序列打乱一次。每生成一笔修改配送时段的事务，`next_paid` 就前移一位，取到最后一个编号后回到开头。假设打乱后的编号是 `33、32、31`，连续五笔更新依次使用 `33、32、31、33、32`。查询事务不会移动这个位置。

OPEN 由主线程分配编号，队列拒绝的任务也会经过取号，但不会向数据库发送请求。CLOSED 由各工作线程在同一把锁内依次取号，执行 SQL 前释放锁。所有线程共用同一组编号，预热结束时不重新打乱。循环顺序指任务生成顺序，并发提交时事务的完成顺序可能不同。

只运行查询时不要求存在已付款订单。启用修改业务时至少需要一笔已付款订单。正式实验中，若可选订单过少，多个线程可能同时修改同一行，增加行锁等待。数据规模应结合更新并发数确定。

## 3. 业务类型和 SQL 请求

[common/mysql_request.h](../common/mysql_request.h) 定义 OLTP、OLAP 及客户端和分类器共用的三个请求属性。[workload.h](../mysql_workload/workload.h) 中的 `TaskType` 定义具体业务编号，`main.cpp` 中的 `tasks` 将业务名与编号、执行函数对应起来。任务生成时已经确定 `task_type`，提交时由 `work_submit` 传给客户端采集器。该字段不随 SQL 发送给 MySQL。调整配置中的业务顺序和比例不会改变编号。

| task_type | business_type | 函数 | 执行内容 |
|---:|---|---|---|
| 1 | 1，OLTP | query_order_status | 按客户编号查询最近一笔订单，同一秒内按订单号倒序选取 |
| 2 | 1，OLTP | query_order_detail | 按订单号查询配送时段、商品明细及成交信息 |
| 3 | 1，OLTP | update_delivery_slot | 锁定已付款订单，读取并修改配送时段后提交 |
| 4 | 2，OLAP | sales_summary | 按日期汇总已完成订单的销售额 |
| 5 | 2，OLAP | product_sales | 按日期和商品汇总购买数量 |
| 6 | 2，OLAP | category_sales | 按日期和类别汇总商品销量与成交金额 |

[oltp/oltp.cpp](../mysql_workload/oltp/oltp.cpp) 中的两种查询各发送一条 SQL。修改配送时段的事务依次发送四条 SQL。

1. `START TRANSACTION` 开启事务。
2. `SELECT ... FOR UPDATE` 按订单编号锁定已付款订单，读取当前的 `delivery_slot`。若另一事务正在修改同一笔订单，当前事务需等它释放行锁后再读取。
3. `UPDATE` 将时段按上午、下午、晚间、上午的顺序轮换，同时更新 `updated_at`。即使一秒内多次修改同一笔订单，每次也会写入不同的时段。
4. 确认修改了一行后执行 `COMMIT`。找不到已付款订单或更新失败时执行 `ROLLBACK`。

同一个订单编号可以重复使用。每次修改都有新的 `work_id`，同一笔事务内的 `request_id` 从 1 开始编号。修改配送时段不会改变订单状态、下单时间、金额和明细。

[olap/olap.cpp](../mysql_workload/olap/olap.cpp) 中的三个报表函数共用 `run_report()`。一项作业覆盖 `range_days` 天，每条 SQL 最多统计 `batch_days` 天。各段包含起始日、不含结束日，前后连续。例如 7 天按每批 3 天拆分为 3 天、3 天和 1 天。收齐当前结果后再发下一条请求。

[mysql_client.cpp](../mysql_workload/mysql_client.cpp) 中的 `connect_mysql()` 通过 TCP 连接目标实例。`execute_request()` 使用 `mysql_bind_param()` 为每条业务 SQL 绑定以下三个无符号整数。绑定成功后，`query()` 调用 `mysql_real_query()` 发送 SQL，并通过 `mysql_store_result()` 收齐结果。[mysql_client.h](../mysql_workload/mysql_client.h) 使用智能指针管理连接和结果集。

| 查询属性 | 宽度 | 取值 |
|---|---|---|
| business_type | 32 位 | OLTP 为 1，OLAP 为 2 |
| work_id | 64 位 | 本轮所有工作线程共用的任务号，从 1 开始 |
| request_id | 32 位 | 同一项业务内从 1 开始递增，包含事务开始、提交和回滚 |

## 4. 五个探针接口

五个函数以 C 符号导出，客户端采集器按配置在函数入口挂载 Uprobe。`workload.h` 中的 `WORKLOAD_PROBE` 用于保留调用位置，支持 `noipa` 的编译器还会禁止为固定参数生成独立的函数副本。函数体只保留参数和一条空操作指令，不读取时间、不维护 BPF Map。

下表按调用顺序列出参数。`work_id` 为 64 位无符号整数，其余参数均为 32 位无符号整数。

| 函数 | 参数顺序 | 触发条件 |
|---|---|---|
| work_submit | work_id, business_type, task_type, accepted | 记录业务大类、具体业务和提交结果。OPEN 中 1 表示接收、0 表示拒绝，CLOSED 中始终为 1 |
| work_begin | work_id | 工作线程即将调用业务函数，采集器按任务号补记开始时间 |
| request_begin | work_id, request_id | 属性已绑定，即将发送一条 SQL |
| request_end | work_id, request_id, error | 结果已收齐时为 0，SQL 请求失败时为 MySQL 错误码 |
| work_end | work_id, success, request_count | 整项业务结束，1 为成功，0 为失败。最后一个请求序号给出已发起的请求数 |

OPEN 模式下，主线程在释放队列锁前调用 `work_submit`，工作线程随后才能取出任务。两者可能由不同线程执行，客户端采集器通过 `work_id` 关联。CLOSED 中提交和开始均发生在同一个工作线程上。

以任务 1001 成功修改一次配送时段为例，调用顺序如下。

```text
work_submit(1001, 1, 3, 1)
work_begin(1001)
    request_begin(1001, 1) → START TRANSACTION       → request_end(1001, 1, 0)
    request_begin(1001, 2) → SELECT ... FOR UPDATE   → request_end(1001, 2, 0)
    request_begin(1001, 3) → UPDATE                  → request_end(1001, 3, 0)
    request_begin(1001, 4) → COMMIT                  → request_end(1001, 4, 0)
work_end(1001, 1, 4)
```

如果提交被拒绝，该任务只触发一次 `work_submit`。例如 `work_submit(1001, 1, 3, 0)` 表示修改配送时段的任务未被接收，仍能按具体业务统计拒绝量。如果第 3 条 SQL 执行失败，第 3 次 `request_end` 携带错误码，回滚请求使用编号 4。即使回滚成功，整项业务的 `work_end` 仍报告失败。属性绑定失败发生在发送前，不触发该条 SQL 的请求接口，也不占用请求号。

## 5. 独立运行

在 AppSched 根目录完成数据库初始化后，执行以下命令。

```bash
cmake -S . -B build
cmake --build build --target mysql_workload --parallel
./build/bin/mysql_workload config/mysql_workload.yaml
```

只构建负载程序时，可在配置命令中追加 `-DAPPSCHED_BUILD_CLASSIFIER=OFF -DAPPSCHED_BUILD_COLLECTORS=OFF -DAPPSCHED_BUILD_SCHEDULER=OFF`，跳过 eBPF 工具和依赖检查。省略负载配置文件路径时默认读取 `config/mysql_workload.yaml`。

正常结束时程序返回 0，终端不打印汇总。配置、连接或业务执行出错时，程序向标准错误输出原因并返回非零值。OPEN 模式的队列拒绝通过 `work_submit` 表达，退出码 0 不代表所有计划任务均已接收。需要记录任务和请求时，应先启动对应的采集器。
