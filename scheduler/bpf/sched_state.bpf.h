// SPDX-License-Identifier: GPL-2.0
#pragma once

#include "scx.bpf.h"
#include "scheduler/scheduler.h"
#include "common/thread_map.bpf.h"
#include "common/mysql_context.bpf.h"

const volatile bool collect_stats;       // 采集器是否请求扩展决策统计
const volatile bool collect_sql;         // 是否将调度动作关联到请求

const volatile struct sched_policy policy;    // 本次调度使用的固定参数
const volatile __u32 cpu_count;               // 可能的 CPU 编号范围
char exit_reason[96];                         // 调度器退出原因
char exit_message[256];                       // 内核报告的详细信息

// 每个线程只保留一份调度记录。source 在下一次结算之前保持不变。
struct task_ctx {
    __u64 vruntime;           // 类内排序键
    __u64 exec_start;         // 上次结算时的内核累计执行时间
    __u64 ready_at;           // 本轮就绪起点
    __u64 last_migrate_at;    // 上次 CPU 迁移时刻
    __u64 burst_used;         // 响应型本轮已用额度
    __u64 epoch_target;       // BATCH 下轮目标
    __u64 epoch_left;         // BATCH 当前剩余额度
    __s64 sleep_lag;          // 响应型睡眠前相对队列基准的差值
    __s32 last_cpu;           // 最近实际运行的 CPU
    __s32 vtime_cpu;          // 排序键对应的 CPU
    __u32 source;             // 原始类别或 SOURCE_OTHER
    bool sleeping;            // 是否需要恢复睡眠前的相对位置
};

// 内核在线程销毁时回收记录，TID 复用不会继承上一个线程的运行历史。
struct {
    __uint(type, BPF_MAP_TYPE_TASK_STORAGE);    // 随线程存活
    __uint(map_flags, BPF_F_NO_PREALLOC);       // 线程存储要求按需分配
    __type(key, int);                           // 内核通过 task_struct 访问
    __type(value, struct task_ctx);             // 调度记录
} task_storage SEC(".maps");

// 按目标 CPU 读取调度状态，允许空闲 CPU 查看其他 CPU 的负载。
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);    // 在加载前按 CPU 数量设置大小
    __type(key, __u32);                  // CPU 编号
    __type(value, struct cpu_ctx);       // 拓扑及两类运行记录
} cpu_ctxs SEC(".maps");

// 各 CPU 本地累加，加载器在退出时汇总。
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);    // 每 CPU 独立计数
    __uint(max_entries, 1);                     // 一份汇总
    __type(key, __u32);                         // 固定为零
    __type(value, struct sched_stats);          // 来源及调度动作
} sched_stats SEC(".maps");

// 读取线程附带的调度记录。
static __always_inline struct task_ctx *task_state(struct task_struct *p)
{
    return bpf_task_storage_get(&task_storage, p, 0, 0);
}

// 读取指定 CPU 的两类调度记录。
static __always_inline struct cpu_ctx *cpu_state(__u32 cpu)
{
    return bpf_map_lookup_elem(&cpu_ctxs, &cpu);
}

// 获取当前执行回调的 CPU 所持有的统计区。
static __always_inline struct sched_stats *stats(void)
{
    __u32 key = 0;    // 每个 CPU 只有一行
    return bpf_map_lookup_elem(&sched_stats, &key);
}

// 采集器创建和回收该表，调度器只累计请求实际经历的回调。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);            // 完整请求键
    __uint(max_entries, REQUEST_CAPACITY);      // 与请求表容量相同
    __type(key, struct request_key);            // 业务请求
    __type(value, struct request_decisions);    // 调度动作
} sched_requests SEC(".maps");

// 单独运行调度器时整个关联分支在加载时关闭。
static __always_inline struct request_decisions *decisions(struct task_struct *p)
{
    if (!collect_sql)
        return 0;
    __u32 tid = p->pid;                                                         // 目标线程
    const struct request_key *key = bpf_map_lookup_elem(&context_map, &tid);    // 当前请求
    if (!key)
        return 0;
    struct request_decisions *row = bpf_map_lookup_elem(&sched_requests, key);    // 请求已累计的动作
    if (row)
        return row;
    struct request_decisions first = {};    // 本请求首次进入被统计的回调
    if (bpf_map_update_elem(&sched_requests, key, &first, BPF_NOEXIST)) {
        struct sched_stats *s = stats();    // 记录失败，不影响调度
        if (s)
            ++s->request_failures;
        return 0;
    }
    return bpf_map_lookup_elem(&sched_requests, key);
}

// 按目标线程的 TID 查询，共享表仅由分类器修改。
static __always_inline __u32 task_source(struct task_struct *p)
{
    __u32 tid = p->pid;                                                                  // 回调的目标线程
    const struct appsched_thread_info *info = bpf_map_lookup_elem(&thread_map, &tid);    // 当前分类
    return info && info->task_class <= TASK_THROUGHPUT ? info->task_class : SOURCE_OTHER;
}

// 只有明确标记的响应型线程使用优先队列。
static __always_inline __u32 sched_class(__u32 source)
{
    return source == TASK_LATENCY ? CLASS_LATENCY : CLASS_BATCH;
}

// 从运行段来源还原调度类别，空闲 CPU 不计入任何一类。
static __always_inline __u32 running_class(const struct cpu_ctx *cpu)
{
    return cpu->running_source == SOURCE_NR ? CLASS_NR : sched_class(cpu->running_source);
}

// 每个 CPU 使用两个相邻的自定义 DSQ 编号。
static __always_inline __u64 dsq_id(__u32 cpu, __u32 cls)
{
    return (1ULL << 32) + 2ULL * cpu + cls;
}

// 队列长度由内核维护，避免在入队、派发和迁移路径重复计数。
static __always_inline __u32 queued(__u32 cpu, __u32 cls)
{
    __s32 n = scx_bpf_dsq_nr_queued(dsq_id(cpu, cls));    // 不包括正在运行的线程
    return n > 0 ? n : 0;
}

// 两个时间上限共同生效时取较短的一个。
static __always_inline __u64 min_ns(__u64 a, __u64 b)
{
    return a < b ? a : b;
}
