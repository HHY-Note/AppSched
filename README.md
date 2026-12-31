# 基于 eBPF 与 sched_ext 的应用感知型 CPU 调度分析与优化框架

**AppSched** 是一个面向 Linux 的 CPU 调度分析与优化框架。它利用 eBPF 将应用请求与线程调度事件关联起来，找出业务执行过程中等待 CPU 的时段，再通过 sched_ext 调整线程获得 CPU 的顺序和运行时间。

**当前进度**　[数据初始化](docs/mysql_workload_init_readme.md)、[负载生成](docs/mysql_workload_readme.md)、[MySQL 线程分类](docs/classifier_readme.md)、[两端采集](docs/collector_readme.md)与[双类调度器](docs/scheduler_readme.md)已在 Linux 6.18.15 虚拟机和 MySQL 8.4 中完成联调及多轮对照实验。当前正式调度器采用固定权重 200∶100。

**运行保护与跨负载验证**　连续变载实验的 9 个阶段中，在线事务 P99 均下降，降幅 29.6%～58.9%，平均完成时间在 8 个阶段改善，各阶段报表完成量保持一致。报表平均完成时间仍增加约 10.2%～16.7%，MySQL CPU 占用增加约 2.10～3.90 个百分点，周期突发负载的收益仍不稳定。以上结果仅适用于已测试条件，不代表长期过载或生产环境的性能保证。原始实验结果和分轮记录仅在本地保留。

## 研究场景

在同一个 MySQL 实例中，用户可能正在查询订单状态，统计程序也在汇总过去一个月的商品销量。两项业务都可能执行 `SELECT`，但用户关心的是多久能得到答复，统计程序关心的是一批数据多久能处理完。

如果销量统计期间订单查询变慢，需要先弄清楚查询线程在这段时间里做了什么。它可能一直在计算，也可能在等待锁或磁盘读取，还有可能已经具备运行条件，却迟迟没有获得 CPU。**项目重点研究最后一种等待对在线事务响应时间的影响。**

首个实验场景采用 MySQL 8.4 LTS 和 InnoDB。两类业务通过各自的持久连接访问同一个业务库 `sched_database`，共用实验账号 `sched_user`。

| 业务类型 | 典型操作 | 主要评价指标 |
| --- | --- | --- |
| 在线事务（OLTP） | 查询订单状态、读取订单明细、修改订单配送时段 | 事务 P99 响应时间、平均响应时间、成功事务吞吐量 |
| 分析作业（OLAP） | 汇总历史销售额、统计商品销量、按商品类别聚合 | 完成量、作业耗时、累计 CPU 时间，有期限时还要检查完成进度 |

优化目标是在分析作业能够持续推进的条件下，缩短在线事务等待 CPU 的时间，降低在线事务的 P99 响应时间。

## 项目如何工作

实验前，`mysql_workload_init` 在已创建的实验库中建立业务表并生成数据。整体设计将负载生成、线程分类、性能采集和 CPU 调度分开，实验结束后由离线分析程序汇总结果。

1. **生成业务负载。** `mysql_workload` 控制在线事务的到达速率和分析作业的提交时间，为每项业务及其中的每次 SQL 请求分配编号。
2. **识别线程当前执行的业务。** `classifier` 启动 `mysql_classifier`。主监听线程、新连接和负责 Redo 写入、刷盘及通知的四个线程按响应型调度。负载程序为 OLTP 和 OLAP 分别建立长连接。分类器逐条识别 SQL，让专用连接在下一次唤醒时继续使用已识别的类别。不同业务混用连接时，关闭 `mysql.dedicated_connections`，每条命令结束后恢复连接默认类别。
3. **定位等待发生的位置。** `collector` 分别采集客户端的完整业务耗时和服务端的请求执行情况。借助线程调度事件，可以把一次慢事务追溯到具体 SQL 请求，查看执行线程的运行时间、就绪等待时间和阻塞时间。
4. **调整 CPU 调度。** `scheduler` 读取分类器的 `thread_map`，每个 CPU 分别维护 LATENCY 和 BATCH 两个队列。响应型线程进入 LATENCY，吞吐型、普通型和未登记线程共用 BATCH。两类都有线程等待时，根据各自已获得的 CPU 时间安排运行顺序。
5. **比较实验结果。** 计划由 `analysis` 关联客户端记录与服务端统计，比较不同负载和调度方案下的在线事务延迟、线程等待时间及分析作业进度。

性能采集和调度优化可以分开验证。保留 Linux 默认调度时，分类器和采集器可以独立分析混合负载的影响。关闭采集器后，调度器仍可根据分类器提供的线程类别作出决策。

## 目录结构

下图列出项目的主要目录、源文件和构建产物。

```text
AppSched/                               # 项目根目录
├── mysql_workload_init/                # 在空的实验库中准备订单数据
│   ├── dataset.sql                     # 客户、商品、订单和明细四张表的结构与索引
│   └── init.py                         # 建表，按配置生成并批量导入关联数据
├── mysql_workload/                     # 生成 MySQL 实验负载，管理连接和业务请求
│   ├── workload.h                      # 定义业务类型、执行函数和单次任务的参数
│   ├── mysql_client.h / .cpp           # 建立 TCP 连接，绑定查询属性，提供 SQL 请求起止接口
│   ├── oltp/                           # 查询订单状态和明细，修改配送时段
│   ├── olap/                           # 定义历史销售统计等分析作业
│   └── runner/
│       ├── main.cpp                    # 解析负载配置，按业务名称选择执行函数
│       └── runner.h / .cpp             # 生成任务，管理工作线程，提供提交和业务起止接口
├── classifier/                         # 按配置启动各应用的独立分类程序
│   ├── classifier.cpp                  # 公共入口，启动和回收分类子进程
│   └── mysql/
│       ├── mysql.cpp                   # 加载 eBPF、挂载探针、按配置共享业务表
│       ├── mysql_init.cpp              # 查询 MySQL 已有线程，按 Linux TID 登记
│       ├── mysql.bpf.c                 # 实时处理线程、连接和请求事件
│       ├── mysql.bpf.h                 # 解析查询属性和 Linux 线程名称
│       └── mysql_classifier.h          # 线程角色、分类规则和加载配置
├── collector/                          # 客户端和服务端各自采集、导出记录
│   ├── output.h                        # 管理实验目录，确认文件写入后批量删除已导出记录
│   ├── mysql_workload/                 # 负载机上的客户端采集器
│   │   ├── workload_collector.cpp      # 加载选中的探针，写入任务和请求记录
│   │   ├── workload_collector.h        # 客户端任务状态、请求键和统计字段
│   │   ├── work.bpf.c                  # 记录任务提交、开始和结束
│   │   └── request.bpf.c               # 记录 SQL 请求的起止时间和错误码
│   └── mysql/                          # 监测 MySQL 服务端，按监测内容划分
│       ├── mysql_collector.cpp / .h    # 创建请求表，按配置启动各采集线程并交接批次
│       ├── collect.bpf.h               # 读取正在执行的请求，声明模块独立的统计表
│       ├── span.h                      # 函数入口和返回配对，统计各阶段耗时
│       ├── request/                    # 登记命令起止时间，导出并回收已完成的请求
│       ├── cpu/                        # 运行、就绪、阻塞、换核及可选的首次唤醒
│       ├── lock/                       # InnoDB 数据锁等待与阻塞线程
│       ├── block/                      # 普通文件读写与同步、整机块设备请求
│       ├── userspace/                  # MySQL 解析、执行、提交、日志和页访问等阶段
│       ├── offcpu/                     # 阻塞区间及对应的用户栈和内核栈
│       ├── background/                 # 后台线程运行状态、文件等待和实例计数
│       └── scheduler/                  # 调度器逐 CPU 快照与请求内的调度动作
├── scheduler/                          # 基于 sched_ext 的双类 CPU 调度
│   ├── scheduler.cpp                   # 绑定线程表，写入 CPU 拓扑，挂载和卸载调度器
│   ├── policy.cpp                      # 读取并写入本轮固定参数，预留预算调整功能
│   ├── scheduler.h                     # 用户态与内核态共用的策略、CPU 状态和统计结构
│   └── bpf/
│       ├── sched_main.bpf.c            # 注册回调，创建队列，处理线程运行状态变化
│       ├── scx.bpf.h                   # 声明 Linux 6.18 所需的内核类型和调度接口
│       ├── sched_state.bpf.h           # 读取线程分类，管理调度状态和统计表
│       ├── cpu_queue.bpf.h             # 选择 CPU、空闲直派和按类别入队
│       ├── class_policy.bpf.h          # 选择优先运行的类别，判断何时缩短时间片或抢占
│       ├── dispatch.bpf.h              # 判断能否续跑，从本地或其他 CPU 的队列取线程
│       └── runtime.bpf.h               # 结算运行时间，维护类内排序和 BATCH 剩余额度
├── common/                             # 各模块共用的数据结构和本机查询接口
│   ├── mysql_context.bpf.h             # 分类器、采集器和调度器共用的 context_map 声明
│   ├── mysql_request.h                 # MySQL 查询属性、请求键和请求表容量
│   ├── mysql_session.h                 # 通过本机套接字查询 Performance Schema 和实例状态
│   ├── task.h                          # 线程表的值、应用标识和调度类别
│   └── thread_map.bpf.h                # 分类器与调度器共用的线程表声明
├── config/                             # 集中存放 MySQL 实例配置及各模块配置
│   ├── mysql_workload_init.yaml        # 数据规模、日期跨度和生成种子
│   ├── mysql_workload.yaml             # 连接参数、负载模式、业务比例和并发数
│   ├── classifier.yaml                 # 各分类程序及其配置文件
│   ├── mysql_classifier.yaml           # MySQL 实例、初始化连接和分类规则
│   ├── collector.yaml                  # 两端采集开关、采样周期、实验名称和输出设置
│   └── scheduler.yaml                  # 分类器配置路径、两类权重、时间片和选核参数
├── analysis/                           # 计划关联事务与请求，分析调度行为并绘制对比图表
├── scripts/                            # 计划统一管理实验目录、配置快照和程序启停
├── third_party/                        # 随项目提供的第三方依赖
│   ├── libbpf/                         # libbpf 1.6.0 源码
│   ├── yaml-cpp/                       # yaml-cpp 0.8.0 源码
│   └── mysqlclient/                    # MySQL 8.4 LTS 官方客户端头文件和动态库
├── cmake/                              # 第三方依赖的构建和链接规则
│   ├── libbpf.cmake                    # 调用上游 Makefile 构建静态库和安装头文件
│   ├── yaml-cpp.cmake                  # 构建 YAML 解析静态库
│   └── mysqlclient.cmake               # 引用客户端头文件并复制运行库
├── docs/                               # 各模块实现说明和实验记录
│   ├── mysql_workload_init_readme.md   # 表结构、数据生成与重复实验说明
│   ├── mysql_workload_readme.md        # 业务逻辑、请求属性和五个探针接口
│   ├── classifier_readme.md            # 线程分类模块的设计与实现
│   ├── collector_readme.md             # 采集配置、请求统计、文件输出与记录回收
│   └── scheduler_readme.md             # 调度回调、时间分配、配置和验证方法
├── build/                              # 构建目录
│   ├── bin/                            # 负载程序、分类器、两端采集器和调度器
│   ├── lib/                            # libbpf、yaml-cpp 静态库和 MySQL 客户端动态库
│   ├── include/bpf/                    # libbpf 的公共头文件
│   ├── generated/                      # 分类、采集和调度所用的 eBPF 对象与 Skeleton 头文件
│   └── third_party/                    # 第三方源码编译中间文件
├── process/                            # 本地按轮次记录优化依据、改动和实验结果（不纳入版本管理）
├── results/                            # 两端按实验编号分别保存记录和元数据
├── CMakeLists.txt                      # 项目构建规则
├── README.md                           # 项目目标、研究场景和目录说明
├── DESIGN.md                           # 系统设计、数据关联和调度策略
└── DEVELOPMENT.md                      # 技术选型、开发顺序和各阶段验证要求
```

单独运行 `mysql_workload` 时，程序只产生并执行业务，不创建实验目录或输出性能数据。`workload_collector` 记录任务及 SQL 请求，`mysql_collector` 记录服务端请求并按需启动各采集模块。两端按实验编号、任务编号和请求编号关联数据。

开启请求采集时，先启动 `mysql_collector`，看到 `request_map 已固定` 后再启动分类器。等服务端采集就绪后，按需启动调度器。单独运行分类器时，直接启动 `classifier` 即可。

MySQL 客户端来自官方 Ubuntu 22.04 x86-64 的 `libmysqlclient-dev` 和 `libmysqlclient24` 软件包，版本为 `8.4.13.1-1ubuntu22.04`。分类器和服务端采集器按相对路径在 `bin/` 的同级目录 `lib/` 查找客户端库。系统仍需提供 libelf、zlib 和 OpenSSL 3 运行库。

## 设计与开发文档

- [实验数据初始化](docs/mysql_workload_init_readme.md) 说明表之间的关系、数据生成方式以及如何复用同一批订单。
- [MySQL 负载生成](docs/mysql_workload_readme.md) 说明两种负载产生方式、六种业务、SQL 请求属性和探针参数。
- [MySQL 线程分类器](docs/classifier_readme.md) 说明分类规则、探针位置、请求属性格式和各张 BPF Map 的读写顺序。
- [客户端与服务端采集](docs/collector_readme.md) 说明采集开关、启动顺序、时间统计方法，各模块输出字段和表项的回收条件。
- [双类 CPU 调度](docs/scheduler_readme.md) 说明共享线程表、每核双队列、条件抢占、时间片分配和运行验证。
- [系统设计](DESIGN.md) 从一笔订单更新事务出发，说明如何将 SQL 请求关联到 Linux 线程，如何统计等待时间，以及调度器可以使用哪些信息。
- [开发规划](DEVELOPMENT.md) 说明 MySQL 数据准备、模块配置、技术选型和各阶段的验证方法，列出需要通过原型确认的技术问题。

当前只适配 MySQL。调度器从应用侧仅读取线程类别，接管范围包括系统中所有由 sched_ext 管理的普通线程。建议在独立实验机或虚拟机内运行。
