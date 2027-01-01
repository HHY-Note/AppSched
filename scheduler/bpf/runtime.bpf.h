// SPDX-License-Identifier: GPL-2.0
#pragma once

#include "sched_state.bpf.h"

// 类间按配置权重计时，类内按 Linux 给线程的权重计时。
static __always_inline __u64 weighted_time(__u64 runtime, __u32 weight)
{
    return runtime * 100 / weight;
}

// 选择本类别的基础权重。
static __always_inline __u32 class_weight(__u32 cls)
{
    return cls == CLASS_LATENCY ? policy.latency_weight : policy.batch_weight;
}

// 选择本类别第一次派发使用的时间片。
static __always_inline __u64 base_slice(__u32 cls)
{
    return cls == CLASS_LATENCY ? policy.latency_slice_ns : policy.batch_min_epoch_ns;
}

// 限制类别重新入队时的补偿，避免 BATCH 仅因休眠就让响应型超出领先上限。
static __always_inline void activate_class(struct cpu_ctx *cpu, __u32 cls)
{
    struct cpu_class_ctx *entity = &cpu->entity[cls];                        // 即将参与竞争的类别
    __u64 other = cpu->entity[cls ^ 1].vruntime;                             // 另一类别的累计虚拟时间
    __u64 credit = weighted_time(2 * base_slice(cls), class_weight(cls));    // 类别唤醒补偿上限
    if (cls == CLASS_BATCH)
        credit = min_ns(credit, policy.class_max_debt_ns);
    if (other > credit && entity->vruntime < other - credit)
        entity->vruntime = other - credit;
}

// 结束一次连续计算，重新从最小额度开始。
static __always_inline void reset_batch_epoch(struct task_ctx *task)
{
    task->epoch_target = policy.batch_min_epoch_ns;
    task->epoch_left = 0;
}

// 换核后保留相对位置，限制睡眠和迁移能够带来的排序优势。
static __always_inline void rebase_vruntime(struct task_struct *p, struct task_ctx *task,
                                           struct cpu_ctx *dst, __u32 cpu, __u32 source)
{
    __u32 cls = sched_class(source);                    // 最新调度类别
    __u64 base = dst->entity[cls].task_vtime;           // 目标队列的时间基准
    bool changed = sched_class(task->source) != cls;    // 两个 BATCH 来源之间切换不改变排序
    // 只有新加入本核竞争时才限制唤醒补偿。最后一个线程出队运行时仍在参与竞争。
    if (!policy.latency_share && (task->sleeping || changed || task->vtime_cpu != cpu) &&
        running_class(dst) != cls && !queued(cpu, cls))
        activate_class(dst, cls);
    if (task->vtime_cpu < 0 || changed) {
        task->vruntime = base;
        task->burst_used = 0;
        reset_batch_epoch(task);
    } else if (task->vtime_cpu != cpu || (task->sleeping && cls == CLASS_LATENCY)) {
        __s64 lag = task->sleep_lag;    // 正数表示之前获得的服务较少
        if (!task->sleeping || cls != CLASS_LATENCY) {
            const struct cpu_ctx *src = cpu_state(task->vtime_cpu);    // 原队列
            lag = src ? src->entity[cls].task_vtime - task->vruntime : 0;
        }
        // 限制线程回到新队列时需要补偿的最大运行量。
        __u64 limit = cls == CLASS_LATENCY ? policy.latency_burst_budget_ns : policy.batch_max_epoch_ns;
        if (lag > 0)
            task->vruntime = base - min_ns(base, min_ns(lag, weighted_time(base_slice(cls), p->scx.weight)));
        else
            task->vruntime = base + min_ns(-lag, weighted_time(limit, p->scx.weight));
    }
    if (task->sleeping && cls == CLASS_BATCH) {
        __u64 credit = weighted_time(policy.batch_min_epoch_ns, p->scx.weight);    // 短睡眠唤醒补偿
        if (base > credit && task->vruntime < base - credit)
            task->vruntime = base - credit;
    }
    task->vtime_cpu = cpu;
    task->source = source;
    task->sleeping = false;
}

// BATCH 被抢占后沿用剩余额度，开启新一轮时按同类线程数限制连续运行时间。
static __always_inline __u64 batch_start_epoch(struct task_ctx *task, __u32 cpu)
{
    if (!task->epoch_left) {
        __u64 cap = policy.batch_round_ns / (1ULL + queued(cpu, CLASS_BATCH));    // 包含当前线程
        if (cap < policy.batch_min_epoch_ns)
            cap = policy.batch_min_epoch_ns;
        task->epoch_left = min_ns(task->epoch_target, cap);
        if (collect_stats) {
            struct sched_stats *s = stats();              // 新分配额度的分布
            __u64 min = policy.batch_min_epoch_ns;         // 初始额度
            __u64 n = task->epoch_left;                    // 本轮实际额度
            if (s)
                ++s->epochs[n <= min ? 0 : n <= min * 2 ? 1 : n <= min * 4 ? 2 : 3];
        }
    }
    return task->epoch_left;
}

// 耗尽额度且仍然可运行时翻倍。提前切出只扣除已经使用的时间。
static __always_inline void charge_batch(struct task_ctx *task, __u64 delta, bool runnable,
                                        struct sched_stats *counters)
{
    task->epoch_left -= min_ns(task->epoch_left, delta);
    if (!task->epoch_left && runnable && task->epoch_target < policy.batch_max_epoch_ns) {
        task->epoch_target = min_ns(2 * task->epoch_target, policy.batch_max_epoch_ns);
        if (counters)
            counters->grows++;
    }
}

// 按这段运行开始时的来源结算。续跑与切出共用 exec_start，避免同一段时间算两次。
static __always_inline void charge_runtime(struct task_struct *p, struct task_ctx *task,
                                          struct cpu_ctx *cpu, bool runnable)
{
    __u64 total = p->se.sum_exec_runtime;      // 内核已累计的 CPU 时间
    __u64 delta = total - task->exec_start;    // 本次尚未结算的部分
    __u32 cls = sched_class(task->source);     // 结算前不能覆盖来源
    struct sched_stats *counters = stats();    // 各来源分别计数
    task->exec_start = total;
    if (!delta)
        return;

    task->vruntime += weighted_time(delta, p->scx.weight);
    if (policy.latency_share) {
        bool other = queued(task->vtime_cpu, cls ^ 1) != 0;    // 对方可能已由另一 CPU 取走
        account_service(&cpu->service, cls, total, delta, other, policy.latency_share,
                        policy.service_cap_ns, cpu->service.arrival ? bpf_ktime_get_ns() : 0);
    } else {
        cpu->entity[cls].vruntime += weighted_time(delta, class_weight(cls));
    }
    if (counters && task->source < SOURCE_NR)
        counters->source[task->source].runtime_ns += delta;
    if (cls == CLASS_LATENCY) {
        task->burst_used += delta;
        cpu->batch_service_since_latency = 0;
    } else {
        cpu->batch_service_since_latency += delta;
        // dispatch 可能已结算至本轮耗尽。stopping 只补记剩余 CPU 时间，不重复翻倍。
        if (task->epoch_left)
            charge_batch(task, delta, runnable, counters);
    }
}

// 同一类别的虚拟时间基准只向前推进。
static __always_inline void advance_task_vtime(struct cpu_ctx *cpu, __u32 cls, __u64 value)
{
    if (cpu->entity[cls].task_vtime < value)
        cpu->entity[cls].task_vtime = value;
}
