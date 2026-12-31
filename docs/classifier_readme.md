# AppSched 线程分类模块的设计与实现

[项目概览](../README.md) · [系统设计](../DESIGN.md) · [入口配置](../config/classifier.yaml) · [MySQL 配置](../config/mysql_classifier.yaml)

分类器把 MySQL 线程的职责和当前请求的业务类型转换为调度类别。调度器按 Linux 线程号（TID）读取 `thread_map`。采集器要把一次切换、一次锁等待或一次文件读写对应到具体 SQL 时，按同一个 TID 读取 `context_map`。

**服务端的请求采集只在 [collector.yaml](../config/collector.yaml) 中配置。** 分类器在加载前检查采集器是否已经创建 `request_map`。这个判断只做一次。

| 启动方式 | 分类器负责的表 | 每条命令的处理 |
| --- | --- | --- |
| 直接启动分类器 | `thread_map` | 命令入口按业务类型分类，专用连接保留类别，混用连接在命令返回时恢复默认类别 |
| 开启 `mysql.request.enabled`，先启动服务端采集器，再启动分类器 | `thread_map`、`context_map` | 执行相同的分类操作，另按任务号和请求号登记请求，返回时结束计时 |

当前实验面向 Linux x86-64、MySQL 8.4 经典协议和一连接一线程模型。已有线程由用户态查询 MySQL 后登记，运行期间的变更由 eBPF 事件更新。两条路径共用一份分类规则，统一使用 32 位 Linux TID 标识线程。

## 1. 目录与程序分工

```text
AppSched/
├── common/
│   ├── mysql_context.bpf.h             # 分类器、采集器和调度器共用的 context_map 声明
│   ├── mysql_request.h                 # 业务标签、请求键和请求表容量
│   ├── mysql_session.h                 # 本机 MySQL 查询连接及结果读取
│   ├── task.h                          # 应用标识、调度类别、线程表的值
│   └── thread_map.bpf.h                # 分类器与调度器共用的线程表声明
├── collector/mysql/request/
│   ├── request.h                       # 请求起止时间、业务类型和调度类别
│   └── request.bpf.h                   # 命令探针调用的请求登记和结束函数
├── config/
│   ├── classifier.yaml                 # 分类程序及其配置文件
│   └── mysql_classifier.yaml           # 实例路径、查询账号和分类规则
└── classifier/
    ├── classifier.cpp                  # 公共入口，启动分类程序并管理子进程
    └── mysql/
        ├── mysql.cpp                   # MySQL 分类器主程序，加载 eBPF 并共享 Map
        ├── mysql_init.cpp              # 连接 MySQL，读取已有线程并登记到线程表
        ├── mysql.bpf.c                 # 维护线程类别，按需调用请求采集函数
        ├── mysql_classifier.h          # 线程角色、分类规则和只读配置
        └── mysql.bpf.h                 # MySQL 协议布局、属性与线程名解析
```

### 1.1 公共入口

[classifier.cpp](../classifier/classifier.cpp) 编译为 `classifier`。默认读取 `config/classifier.yaml`，也可传入另一份入口配置文件的路径。当前配置只有一个模块。

```yaml
classifiers:
  - program: mysql_classifier
    config: mysql_classifier.yaml
```

`program` 的相对路径以公共入口的可执行文件所在目录为准。`config` 的相对路径以入口配置文件所在目录为准。两项都支持绝对路径。

公共入口只读取 `classifiers` 列表中的配置项。每增加一个模块，就在列表中增加一组 `program` 和 `config`。入口为每一项调用 `fork()` 创建子进程，子进程通过 `execl()` 启动指定程序，把模块配置文件的路径作为唯一参数传入。各模块自行读取实例信息和分类规则。

子进程退出时，父进程收到 `SIGCHLD`，调用 `waitpid()` 回收已退出的子进程。父进程收到 `SIGINT` 或 `SIGTERM` 时通知仍在运行的模块停止，等待它们退出。

### 1.2 MySQL 分类器

[mysql.cpp](../classifier/mysql/mysql.cpp) 和 [mysql_init.cpp](../classifier/mysql/mysql_init.cpp) 一起编译为独立的 `mysql_classifier`。用户态程序通过 libbpf 加载 eBPF，通过 MySQL C API 查询线程表。构建生成的 `mysql.skel.h` 包含 BPF 对象和访问各程序、Map 的接口。

[MySQL 配置](../config/mysql_classifier.yaml) 中的路径是示例。`mysqld_path`、`pid_file` 和 `connection.socket` 应对应同一台机器上的同一个 MySQL 实例。

| 配置项 | 用途 |
| --- | --- |
| `mysqld_path` | 目标服务端可执行文件，供 libbpf 定位 MySQL 函数 |
| `pid_file` | 读取 mysqld 的进程号，筛选属于目标实例的事件 |
| `bpffs_root` | BPF 文件系统挂载点，分类器在其下创建 `appsched-<PID>` |
| `connection.socket` | [初始化连接](https://dev.mysql.com/doc/c-api/8.4/en/mysql-real-connect.html)使用的本机 Unix 套接字 |
| `connection.user` | 查询线程表的账号，示例为 `sched_user` |
| `connection.password_env` | 保存密码的环境变量名，示例为 `APPSCHED_MYSQL_PASSWORD`。配置文件不保存密码 |
| `dedicated_connections` | 示例设为 `true`，适用于 OLTP 与 OLAP 分用长连接的负载。共用连接池时设为 `false`，省略此项也按 `false` 处理 |
| `rules` | 将业务类型和线程角色映射为通用调度类别 |

MySQL 8.4 的三个 C++ 函数符号集中在 `mysql.cpp` 内。`attach_uprobe` 将服务端路径、目标符号和探针位置交给 libbpf。更换 MySQL 构建版本时，需要核对实际二进制中的符号及参数布局。目标程序如果没有保留相应符号，按名称挂载会失败。

## 2. 启动与已有线程登记

```text
classifier
    └── mysql_classifier
        ├── read_config                 读取 PID 和分类规则
        ├── mysql_bpf__open             打开 BPF 对象，取得程序和 Map 的定义
        ├── configure_bpf               检查并绑定采集器的请求表，写入只读配置
        ├── mysql_bpf__load             创建选中的表，加载 eBPF 程序
        ├── attach_probes               监听线程、连接和请求事件
        ├── register_existing_threads   用户态查询已有线程，补写 thread_map
        ├── pin_maps                    固定本模块创建的表，最后发布 thread_map
        ├── wait_for_exit               等待停止信号或 mysqld 退出
        └── mysql_bpf__detach           解除探针挂载，随后清理分类器的共享路径
```

### 2.1 如何控制 Map 的创建

`read_config()` 把 `rules` 中的角色和调度类别转换成整数数组。例如 `OLTP: LATENCY` 对应 `config.classes[MYSQL_OLTP] = TASK_LATENCY`。用户态登记已有线程和 eBPF 更新线程类别时，使用同一数组。

`configure_bpf()` 使用 `bpf_obj_get()` 打开 `<bpffs_root>/appsched-<PID>-requests`。如果表已存在，调用 `bpf_map__reuse_fd()` 让分类探针引用这张表，并在加载前将 `track_requests` 置为 1。分类器不会再创建另一张请求表。

若请求表不存在，分类器关闭 `context_map`、`request_map` 和请求失败计数区的自动创建。`read_tags()` 找到业务类型就返回。专用连接只做分类时，`configure_bpf()` 还关闭 `request_end` 的自动加载，`attach_probes()` 跳过该返回探针。混用连接仍需在命令返回时恢复默认类别。

### 2.2 为什么先挂载探针

MySQL 可能比分类器早启动几个小时，日志写入线程的创建和命名事件早已结束。启动时需要把这些线程登记到 `thread_map` 中。

查询线程表也要花费时间。如果先查表再挂探针，查询期间新建的线程可能未出现在结果中，创建事件也可能已经错过。为此，分类器先挂好事件探针，再补登记已有线程。完成登记后才向其他模块公开本次启用的业务表。

### 2.3 用户态怎样登记

`register_existing_threads()` 通过 [MySQLSession](../common/mysql_session.h) 使用配置中的套接字和账号建立一次本机连接，执行以下查询。

```sql
SELECT THREAD_OS_ID, NAME
FROM performance_schema.threads
WHERE THREAD_OS_ID > 0;
```

在 Linux 下，[MySQL 线程表](https://dev.mysql.com/doc/refman/8.4/en/performance-schema-threads-table.html)中的 `THREAD_OS_ID` 对应操作系统线程号。`THREAD_ID` 是 MySQL 内部编号，`PROCESSLIST_ID` 是连接编号，两者都不能用于本项目的线程查找。`NAME` 是 MySQL 注册的线程名称。

对查询返回的每一行，用户态依次完成以下操作。

1. 将 `THREAD_OS_ID` 转为 `__u32 tid`，用 `mysql_thread_type` 识别 `NAME` 对应的角色。
2. 通过 `config.classes[角色]` 取得调度类别，构造包含 `APP_MYSQL` 和调度类别的线程记录。
3. 使用 [`BPF_NOEXIST`](https://docs.kernel.org/bpf/map_hash.html) 写入 `thread_map[tid]`。如果探针已更新这个 TID，保留探针的结果。
4. 对本次新写入的 TID，使用 `tgkill(pid, tid, 0)` 确认它仍属于目标进程。信号 0 不向线程投递信号。如果返回 `ESRCH`，说明这个线程在查询和写入之间已经消失，删除刚补写的记录。

例如，初始化查到 TID 1001 是普通连接线程。写表前它开始处理一条 OLAP 请求，入口探针已经将其设为 `TASK_THROUGHPUT`。此时初始化写入返回 `EEXIST`，线程继续保留吞吐型类别。

登记完成后，用户态释放查询结果并关闭数据库连接。后续分类无需定期查询数据库。`mysql_session.h` 也供锁依赖和后台线程采样使用，各模块独立建立连接。启动时只登记 MySQL 线程表中能提供有效 Linux TID 的记录。对挂载前已进入处理函数的请求，分类器无法补回其业务标签，因此实验负载应在分类器就绪后开始提交。

### 2.4 实例和权限

初始化连接需要能读取 `performance_schema.threads` 的 `THREAD_OS_ID` 和 `NAME` 两列。只拥有 `sched_database` 业务库权限的账号可能无法读取它们。可在 `connection.user` 指定有相应读取权限的账号。分类器不创建业务表，也不修改 MySQL 权限。

分类器、目标 MySQL 实例和后续调度模块需要使用一致的 Linux 线程号。一个实例使用一套独立的 Map。进程号用于筛选实例并命名共享目录，线程号用于查表。

## 3. 线程角色与业务标签

### 3.1 启动时和运行期间的角色识别

同一后台线程在 MySQL 线程表和 Linux 线程改名事件中使用的名称可能不同。启动时由 `mysql_init.cpp` 读取 MySQL 注册名称，运行时由 `mysql.bpf.h` 读取 Linux 线程名。二者使用相同的角色编号和 `rules` 配置。名称对应关系可查阅 [InnoDB 线程注册表](https://github.com/mysql/mysql-server/blob/8.4/storage/innobase/handler/ha_innodb.cc#L757-L808)。

| 角色 | 启动时的 MySQL 名称示例 | 运行时的识别依据 | 默认类别 |
| --- | --- | --- | --- |
| `ACCEPTOR` | `thread/sql/main` | Linux 下接收普通连接的 MySQL 主线程 | `LATENCY` |
| `CONNECTION` | `thread/sql/one_connection` | 新建或接手连接、无标签命令、混用连接的命令返回 | `LATENCY` |
| `REDO` | `thread/innodb/log_writer_thread` 等四个线程 | 按下表精确匹配 | `LATENCY` |
| `LOG` | `thread/innodb/log_checkpointer_thread` | 匹配 `ib_log_` 前缀的其他线程 | `DEFAULT` |
| `FLUSH` | `thread/innodb/page_flush_thread` | `ib_pg_flush` 前缀 | `DEFAULT` |
| `PURGE` | `thread/innodb/srv_purge_thread`、`thread/innodb/srv_worker_thread` | `ib_srv_purge` 或 `ib_srv_wkr` 前缀 | `DEFAULT` |
| `IO` | `thread/innodb/io_read_thread` | `ib_io_` 前缀 | `DEFAULT` |
| `UNKNOWN` | 其他名称 | 尚未确定职责的线程 | `DEFAULT` |
| `OLTP` | 由请求识别 | `business_type = 1` | `LATENCY` |
| `OLAP` | 由请求识别 | `business_type = 2` | `THROUGHPUT` |

开启专用日志线程后，事务提交可能需要等待 Redo 日志写入或刷盘。负责日志推进和完成通知的四个线程单独使用 `REDO` 规则。它们的就绪等待可能影响提交时间，调高类别只能影响 CPU 调度，无法直接缩短存储设备的写入时间。

| Performance Schema 名称 | Linux 线程名 | 职责 |
| --- | --- | --- |
| `thread/innodb/log_writer_thread` | `ib_log_writer` | 将日志缓冲区中的记录写入日志文件 |
| `thread/innodb/log_flusher_thread` | `ib_log_flush` | 推进日志持久化 |
| `thread/innodb/log_write_notifier_thread` | `ib_log_wr_notif` | 通知等待日志写入的线程 |
| `thread/innodb/log_flush_notifier_thread` | `ib_log_fl_notif` | 通知等待日志持久化的线程 |

初始化和改名事件都先匹配这四个名称，再判断其他日志线程。检查点线程使用 `LOG`，负责刷新数据页的线程使用 `FLUSH`。将 `REDO` 改为 `DEFAULT` 并重新加载分类器，就能在保持其他配置不变的条件下验证这一组线程的调度影响。

### 3.2 请求如何携带业务信息

实验客户端通过 `COM_QUERY` 发送 SQL，使用 MySQL Query Attributes 传递业务属性。两条 `SELECT` 可能分别用于在线查询和历史统计，分类器根据 `business_type` 区分它们。

| 属性 | 绑定类型 | 取值 |
| --- | --- | --- |
| `work_id` | `MYSQL_TYPE_LONGLONG`，8 字节 | 本轮实验中唯一的事务号或作业号，从 1 开始 |
| `request_id` | `MYSQL_TYPE_LONG`，4 字节 | 任务内的请求序号，从 1 开始，重试使用新编号 |
| `business_type` | `MYSQL_TYPE_LONG`，4 字节 | 1 表示 OLTP，2 表示 OLAP |

例如，一笔事务依次发送 `START TRANSACTION`、`SELECT`、`UPDATE` 和 `COMMIT`。四条命令共用一个 `work_id`，其 `request_id` 依次为 1、2、3、4。

`dispatch_command()` 的第 3 个参数是命令编号，第 2 个参数是 `COM_DATA` 的地址。`read_tags()` 按属性名长度定位可能匹配的属性，`read_integer()` 核对名称、类型和宽度后读取整数。支持上述三个属性，顺序不限，超过三个属性的请求不处理。用户态布局见 [MySQL 8.4 的 COM_DATA 定义](https://github.com/mysql/mysql-server/blob/8.4/include/mysql/com_data.h)。

- **仅分类。** 客户端可以只传 `business_type`，也可以照常传三个属性。探针找到业务类型就停止解析，不读取两个编号的值。
- **开启采集。** 有效的业务类型决定线程类别。只有 `work_id` 和 `request_id` 也有效时，才建立请求记录。缺少编号不会影响已识别的业务类别。

没有有效业务标签的命令沿用连接默认类别。当前只识别普通查询协议 `COM_QUERY`，不解析预编译语句的 `COM_STMT_EXECUTE`。

## 4. eBPF 如何维护运行期间的分类

[mysql.bpf.c](../classifier/mysql/mysql.bpf.c) 监听三个内核事件，另在 MySQL 的三个函数上按需挂载四个或五个用户态探针。每个 MySQL 实例只加载一份分类器。`current_mysql_tid()` 用进程号筛选实例，返回当前线程的 TID。

| 触发事件 | 处理函数 | 操作 |
| --- | --- | --- |
| `Per_thread_connection_handler::add_connection` 入口 | `accept_begin` | 主监听线程进入分配连接的过程，设置 `accepting` |
| `sched_process_fork` | `new_thread` | 主监听线程在分配连接期间创建的子线程直接登记为 `CONNECTION`，其余新线程先登记为 `UNKNOWN` |
| `Per_thread_connection_handler::add_connection` 返回 | `accept_end` | 清除主监听线程的分配标记 |
| `task_rename` | `rename_thread` | 识别 InnoDB 后台角色，未匹配到角色时保留原类别 |
| `thd_prepare_connection` 入口 | `connection_begin` | 认证前为接手连接的工作线程设置 `CONNECTION` |
| `dispatch_command` 入口 | `request_begin` | 按本条命令的业务标签分类，开启采集且编号有效时登记请求 |
| `dispatch_command` 返回 | `request_end` | 开启请求采集时结束当前记录。仅混用连接恢复 `CONNECTION` |
| `sched_process_exit` | `thread_exit` | 结束尚未返回的请求，删除线程记录 |

### 4.1 新建和复用工作线程

Linux 下，MySQL 主线程在 [connection_event_loop()](https://github.com/mysql/mysql-server/blob/8.4/sql/mysqld.cc#L9347-L9348) 接收普通连接。当前实现面向经典协议的一连接一线程模型，主监听线程的 TID 等于 mysqld 的 PID。

新连接到达时，主监听线程调用 [add_connection()](https://github.com/mysql/mysql-server/blob/8.4/sql/conn_handler/connection_handler_per_thread.cc#L353-L385) 分配连接。没有可用的缓存线程时，MySQL 会创建工作线程。`new_thread()` 在创建事件中读取子线程的 TID，在它第一次运行前设置类别。分类器同时核对创建者的 TID 和 `accepting`，避免将此时由其他线程创建的后台线程归为连接线程。

`accepting` 只表示目标实例的主监听线程是否处于这一函数内。它是分类器内部的一个布尔变量，由 libbpf 放在 `.data` 中，不需要按连接或请求创建记录。

有空闲线程时，监听线程把连接放入队列并发出通知。[缓存线程醒来后](https://github.com/mysql/mysql-server/blob/8.4/sql/conn_handler/connection_handler_per_thread.cc#L131-L165)自行领取连接。监听线程发出通知时没有指定目标 TID。接手新连接时，`connection_begin()` 将旧类别重置为 `CONNECTION`。分类器启动前已经进入缓存的线程可能不在 MySQL 线程表中，这类线程接手连接后会在 `thd_prepare_connection()` 入口完成登记。

### 4.2 已建立连接上的请求

同一条长连接由同一个工作线程反复调用 `do_command()`。首次唤醒时尚未读到请求，线程按 `CONNECTION` 调度。进入 `dispatch_command()` 后，分类器可以读取命令携带的业务属性。

- **分用长连接。** 负载程序的每条连接只处理一类业务。识别首条报表 SQL 后，线程在命令之间保持吞吐型，下一次唤醒就按 BATCH 参与调度。在线连接同理。入口仍逐条核对标签，标签改变时按实际业务更新，无有效标签时恢复 `CONNECTION`。
- **混用连接。** 关闭 `dedicated_connections`，命令结束就恢复 `CONNECTION`。若误用专用模式，业务改变后的首次唤醒会沿用上一条命令的类别，直到命令入口才能更正。

## 5. 业务 Map 与线程类别变化

[common/task.h](../common/task.h) 定义线程类别和线程表的值。[common/mysql_request.h](../common/mysql_request.h) 定义查询属性和请求键。[request.h](../collector/mysql/request/request.h) 定义服务端请求记录。[common/mysql_context.bpf.h](../common/mysql_context.bpf.h) 中的 `context_map` 由分类器、采集器及调度器共同使用。三张业务表都使用普通哈希表。

| 表 | 创建和回收方 | 键 | 值 | 最大条目数 |
| --- | --- | --- | --- | --- |
| `thread_map` | 分类器 | Linux TID | `appsched_thread_info`，应用标识和类别，8 字节 | 16,384 |
| `context_map` | 分类器 | Linux TID | `request_key`，TID、请求号和任务号，16 字节 | 16,384 |
| `request_map` | 服务端采集器 | `request_key`，16 字节 | `request_stats`，命令起止时间、业务类型和类别，24 字节 | 65,536 |

以下示例开启 `dedicated_connections`，特意在同一连接切换业务，展示重新识别和恢复默认类别的时机。只有开启请求采集时才有第三列的记录。

| 事件 | `thread_map[1001]` 中的类别 | `context_map[1001]` 中的请求键（TID、请求号、任务号） |
| --- | --- | --- |
| 新建连接工作线程 | `TASK_LATENCY` | 无 |
| 在线查询开始 | `TASK_LATENCY` | `(1001, 1, 701)` |
| 在线查询返回 | `TASK_LATENCY` | 无 |
| 分析请求开始 | `TASK_THROUGHPUT` | `(1001, 1, 702)` |
| 分析请求等待 I/O 后再次唤醒 | `TASK_THROUGHPUT` | `(1001, 1, 702)` |
| 分析请求返回，等待下一条命令 | `TASK_THROUGHPUT` | 无 |
| 执行未带业务标签的命令 | `TASK_LATENCY` | 无 |
| 下一条在线查询开始 | `TASK_LATENCY` | `(1001, 1, 703)` |
| 连接断开，线程留在缓存 | `TASK_LATENCY` | 无 |
| 线程接手新连接并初始化成功 | `TASK_LATENCY` | 无 |
| 线程退出 | 删除记录 | 无 |

`set_class()` 仅在首次登记或类别变化时写表。同一连接连续处理报表时，无需在每条 SQL 的入口和返回处来回切换。调度器在下次查表时看到变化，已经入队的线程不会因写表自动迁移。

`context_map` 的查找键是 TID。值里也保留 TID，其他模块查到后就能直接使用完整的 `request_key`，无需在每次调度切换或函数调用时重新组装。

在当前同步连接模型下，线程同一时刻至多执行一条客户端命令。等待 CPU、锁或 I/O 期间，原命令仍未结束，因此保留当前关联。Linux 复用 TID 时，新线程从初始角色开始登记，已经结束的请求仍通过任务号和请求号区分。历史分析不能单独使用 TID 合并不同时间的请求。

## 6. 请求怎样交给采集器

以 TID 1001 执行任务 701 的第 1 条 SQL 为例。

1. `request_begin()` 在 `dispatch_command()` 入口调用 `classify_request()`，记录时间、读取业务标签并确定类别。采集开启且两个编号有效时，调用 [request.bpf.h](../collector/mysql/request/request.bpf.h) 中的 `collect_request_begin()`。分类和采集共用一次属性解析。
2. 采集函数以 `(1001, 1, 701)` 为键，在 `request_map` 中写入起始时间、业务类型和调度类别，`end_ns` 初始为零。登记成功后才将这个键写入 `context_map[1001]`。CPU、锁和文件读写探针以此查找各自的记录。
3. 命令返回时，`collect_request_end()` 用 TID 查出请求键，找到请求记录，先删除 `context_map[1001]`，再填入 `end_ns`。专用连接保留 `thread_map` 中的业务类别，混用连接恢复默认类别。请求记录中的 `task_class` 保持为命令入口识别出的类别。线程退出时，如仍有关联的命令，也会结束计时。SQL 是否执行成功以客户端响应为准。
4. [服务端采集器](collector_readme.md)只导出 `end_ns` 非零的请求。逐请求模块各自完成输出后，主线程回收对应的 `request_map` 记录。MySQL 线程在上一条命令返回后即可继续执行下一条，不必等待导出。

请求登记使用 `BPF_NOEXIST`。如果表已满或完整键重复，分类器不建立新的线程关联。如果线程关联未能写入，则撤销刚登记的请求。这样，其他模块能看到的请求都已在请求表中占有位置，命令结束时只需填写时间。

在本项目测试的 x86-64 Linux 6.18.15 上，JIT 为命令入口探针分配了每 CPU 私有栈。探针被抢占后，同一 CPU 上的另一条连接可能覆盖栈中的 TID 和请求标签。`request_begin()` 用内核提供的 `bpf_preempt_disable()` 和 `bpf_preempt_enable()` 包住 `classify_request()`。所有分支都在返回 MySQL 前恢复抢占。SQL 执行期间允许正常调度。开启采集后，返回探针另行保护从读取结束时间到解除关联、写回时间的几步操作。加载这版分类器需要目标内核向该类 BPF 程序提供这两个 kfunc。

开启采集后，`request_errors` 累计分类探针写入 `thread_map`、`request_map` 和 `context_map` 失败的次数。服务端把这个值写入 `metadata.json` 中 `request` 模块的 `map_insert_failures`。只运行分类器时不创建该计数区。

## 7. 启动、共享与退出

只验证线程分类时，MySQL 就绪后可直接运行下列命令。需要同时采集请求时，先执行[采集器启动步骤](collector_readme.md)，等服务端输出 `request_map 已固定` 后再运行分类器。

```bash
sudo --preserve-env=APPSCHED_MYSQL_PASSWORD build/bin/classifier config/classifier.yaml
```

以 PID 1234 为例，固定路径和归属如下。

```text
/sys/fs/bpf/
├── appsched-1234-requests       # 采集器固定的 request_map，仅开启请求时存在
└── appsched-1234/               # 分类器创建
    ├── context_map              # 当前命令，仅开启请求时存在
    ├── request_errors           # 写入失败计数，仅开启请求时存在
    └── thread_map               # 最后发布，供调度器读取
```

分类器通过 `pidfd` 等待 mysqld 退出，通过 `signalfd` 等待停止信号。`wait_for_exit()` 休眠期间，探针仍在内核事件和 MySQL 函数触发时执行。负载结束后，依次停止调度器、采集器和分类器。分类器解除自身探针并清理其目录，采集器自行解除请求表的固定。切换请求采集模式需按上述顺序重新启动。

## 8. 验证范围

在 D 组的独立功能测试中，对同一条 TCP 连接依次提交两条 OLAP、无标签命令、OLAP、OLTP、OLAP。专用模式下，返回后读到的类别依次为吞吐型、吞吐型、响应型、吞吐型、响应型和吞吐型。关闭专用模式后，六次均返回响应型。逐请求核对结果见连接分类实验（本地实验记录）。

此前的混用连接测试在双核虚拟机中进行。使用 Linux 6.18.15 和 MySQL 8.4.13，通过本机套接字建立真实连接，分别运行单独分类、分类与采集及调度器联调、修改角色映射三组测试。

- 对照 `performance_schema.threads` 和 `thread_map`，确认主监听线程和四个 Redo 线程为响应型。检查点、日志文件管理、刷页、Purge 和一般 I/O 线程保持普通型。
- 使用独立的临时探针在 `sched_wakeup_new` 和首次 `sched_switch` 时读取新线程的类别。两组默认配置中，这两个时刻读到的都是 `LATENCY`。
- 同一连接连续执行两条 OLAP 请求，再执行未带标签的命令、OLTP 和 OLAP。分析请求执行期间为 `THROUGHPUT`，每次返回后均恢复为 `LATENCY`。连接断开后复用同一 TID，类别正确。关闭线程缓存并让线程退出后，线程表项被删除。
- 联调时，5 条带完整标签的请求均保留执行时的类别。导出后 `request_map` 和 `context_map` 为空。只分类时没有创建这两张请求相关表。
- 在单独的测试配置中将 `ACCEPTOR` 改为 `THROUGHPUT`，将 `CONNECTION` 和 `REDO` 改为 `DEFAULT`。主监听线程、工作线程和日志线程分别采用修改后的类别，OLTP 与 OLAP 执行期间仍采用各自规则。

这些验证检查分类时机、请求关联和资源回收。响应时间和调度开销需另做相同负载下的对照实验。
