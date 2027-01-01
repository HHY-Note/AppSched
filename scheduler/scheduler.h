// SPDX-License-Identifier: GPL-2.0
#pragma once

#include "common/task.h"

// 内核只比较这两个类别。编号与 thread_map 的业务类别相互独立。
enum sched_class_id {
    CLASS_LATENCY,    // 响应型
    CLASS_BATCH,      // 其余线程
    CLASS_NR,         // 类别数量，同时表示当前 CPU 无运行线程
};

// 分类器没有登记的线程单独统计，避免计入应用的普通线程。
enum sched_source {
    SOURCE_OTHER = TASK_THROUGHPUT + 1,    // 未登记线程
    SOURCE_NR,                             // 来源数量，兼作 CPU 空闲标记
};

#include "service.h"

// 启动时写入 BPF 只读区，时间统一为纳秒。
struct sched_policy {
    __u32 latency_share;         // 响应类目标份额，万分数，零沿用原有加权虚拟时间
    __s64 service_bias_ns;       // 正数优先响应类，负数优先 BATCH
    __u64 service_cap_ns;        // 可跨运行段保留的最大服务差额
    __u32 latency_weight;                  // 响应型权重
    __u32 batch_weight;                    // BATCH 权重
    __u64 latency_slice_ns;                // 响应型基础时间片
    __u64 latency_burst_budget_ns;         // 响应型连续运行额度
    __u64 class_max_debt_ns;               // 响应型可领先的虚拟时间
    __u64 batch_min_epoch_ns;              // BATCH 首次运行额度
    __u64 batch_max_epoch_ns;              // BATCH 连续运行上限
    __u64 batch_round_ns;                  // BATCH 一轮的参考时间
    __u64 batch_min_run_ns;                // 普通和未登记线程的最短运行保护
    __u64 batch_preempt_granularity_ns;    // BATCH 同类让行粒度
    __u64 cooldown_ns;                     // 迁移冷却时间
    __u64 same_llc_ns;                     // 共享末级缓存的迁移代价
    __u64 same_node_ns;                    // 同节点跨缓存的迁移代价
    __u64 remote_node_ns;                  // 跨节点迁移代价
    __u32 scan;                            // 候选 CPU 数量上限
};

// 两个队列分别维护类别间和类别内的虚拟时间。
struct cpu_class_ctx {
    __u64 vruntime;      // 本类别累计的加权运行时间
    __u64 task_vtime;    // 本队列线程排序的时间基准
};

// 由加载器填入硬件拓扑，调度器在目标 CPU 的运行队列锁下更新调度状态。
struct cpu_ctx {
    __u32 llc;                                // 末级缓存编号
    __u32 node;                               // NUMA 节点编号
    __u32 capacity;                           // CPU 相对算力
    __u32 running_source;                     // 当前运行段的线程类别，空闲时为 SOURCE_NR
    struct cpu_class_ctx entity[CLASS_NR];    // 两个类别各自的时间记录
    __u64 running_since;                      // 当前运行段开始时刻
    __u64 batch_service_since_latency;        // 上次响应型运行后 BATCH 获得的时间
    struct service_account service;           // 仅此 CPU 的竞争服务记录
    __u32 cursor;                             // 下一次空闲扫描的起点
};

// 按来源统计 CPU 时间与就绪等待，退出时在用户态合计。
struct source_stats {
    __u64 runtime_ns;    // 已结算的 CPU 运行时间
    __u64 ready_ns;      // 已结算的就绪等待
    __u64 runs;          // 开始运行的次数
};

// 每个 CPU 独立计数，调度路径上不输出逐线程记录。
struct sched_stats {
    struct source_stats source[SOURCE_NR];    // 线程来源
    __u64 direct;                             // 响应型空闲直派次数
    __u64 preempts;                           // 主动请求重新调度的次数
    __u64 grows;                              // BATCH 连续额度增长次数
    __u64 steals;                             // 空闲 CPU 跨核取任务的次数
    __u64 migrations;                         // 实际换 CPU 运行的次数
    __u64 enqueues[CLASS_NR];                 // 两个自定义队列的入队次数
    __u64 depth[CLASS_NR][4];                 // 派发时队列长度 0、1、2～3、4 及以上
    __u64 latency_wins;                       // 两类竞争时响应型胜出次数
    __u64 debt_wins;                          // 因响应型超过预算选择 BATCH
    __u64 protected_wins;                     // 因最短运行保护选择 BATCH
    __u64 latency_continues;                  // 响应型直接续跑
    __u64 burst_denied;                       // 响应型连续额度不足
    __u64 slice_caps;                         // 入队仲裁主动缩短剩余时间片
    __u64 class_changes;                      // 时钟节拍观察到的类别变化
    __u64 epochs[4];                          // 新 BATCH 额度相对初始额度的区间分布
    __u64 request_failures;                   // 按请求统计写表失败
};

// 只在请求和调度统计同时开启时记录，不参与类别选择。
struct request_decisions {
    __u32 enqueues;              // 进入自定义队列的次数
    __u32 direct;                // 响应型空闲直派
    __u32 runs;                  // 开始运行次数
    __u32 mixed_latency_runs;    // 响应型开始运行时本核有 BATCH 等待
    __u32 continues;             // 续跑次数
    __u32 class_changes;         // 运行中观察到的类别变化
};

#ifdef __cplusplus
namespace YAML { class Node; }
struct sched_main_bpf;

// 从 YAML 读取固定份额、权重、时间片和负载均衡参数。
sched_policy read_policy(const YAML::Node &config);

// 在加载前写入本次运行使用的固定策略。
void apply_policy(sched_main_bpf &bpf, const sched_policy &policy);
#endif
