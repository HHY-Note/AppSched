// SPDX-License-Identifier: GPL-2.0
#pragma once

#include "runtime.bpf.h"

// 选中的类别及其到下一次公平性比较之前的运行额度。
struct class_decision {
    __u32 winner;          // LATENCY 或 BATCH
    bool protected_run;    // BATCH 因最短运行保护胜出
    __u64 budget;          // 单类独占时不设额外限制
};

// 发生竞争时，只有明确标记为吞吐型的当前线程可以跳过额外保护。
static __always_inline __u64 batch_protection(const struct cpu_ctx *cpu)
{
    return cpu->running_source == TASK_THROUGHPUT ? 0 : policy.batch_min_run_ns;
}

// 双类竞争时按配置比较实际服务差额或原虚拟时间。试算不会写回差额。
static __always_inline struct class_decision decide_class(const struct cpu_ctx *cpu, __u32 current,
                                                         __u64 elapsed, bool latency, bool batch, __u64 shared)
{
    struct class_decision d = { latency ? CLASS_LATENCY : CLASS_BATCH, false, ~0ULL };    // 单类直接运行
    if (!latency || !batch)
        return d;

    if (policy.latency_share) {
        __s64 excess = cpu->service.excess;    // 尚未切出的片段仅在本次决策中估算
        if (current < CLASS_NR)
            excess += service_change(current, shared, policy.latency_share);
        __u64 protect = batch_protection(cpu);    // 普通后台保留原来的运行保护
        if (batch_due(excess, policy.service_bias_ns)) {
            d.winner = CLASS_BATCH;
        } else if (current == CLASS_BATCH && cpu->batch_service_since_latency + elapsed < protect) {
            d.winner = CLASS_BATCH;
            d.protected_run = true;
            d.budget = protect - cpu->batch_service_since_latency - elapsed;
            return d;
        }
        // 长期份额只影响类别选择。竞争时最多运行一个原有基础片，再比较两类服务。
        d.budget = base_slice(d.winner);
        return d;
    }

    __u64 vl = cpu->entity[CLASS_LATENCY].vruntime;    // 响应型累计虚拟时间
    __u64 vb = cpu->entity[CLASS_BATCH].vruntime;      // BATCH 累计虚拟时间
    if (current == CLASS_LATENCY)
        vl += weighted_time(elapsed, policy.latency_weight);
    if (current == CLASS_BATCH)
        vb += weighted_time(elapsed, policy.batch_weight);

    __u64 limit = vb + policy.class_max_debt_ns;    // 允许响应型领先到的位置
    __u64 protect = batch_protection(cpu);          // 当前运行段适用的保护时间
    if (vl > limit) {
        d.winner = CLASS_BATCH;
        d.budget = ((vl - limit) * policy.batch_weight + 99) / 100;
    } else if (current == CLASS_BATCH && cpu->batch_service_since_latency + elapsed < protect) {
        d.winner = CLASS_BATCH;
        d.protected_run = true;
        d.budget = protect - cpu->batch_service_since_latency - elapsed;
    } else {
        d.winner = CLASS_LATENCY;
        d.budget = ((limit - vl + 1) * policy.latency_weight + 99) / 100;
    }
    return d;
}

// 只访问队首。队列可能被另一 CPU 取走，空队列用最大排序键表示。
static __always_inline __u64 head_vruntime(__u64 id)
{
    struct bpf_iter_scx_dsq it;    // DSQ 只读迭代器
    bpf_iter_scx_dsq_new(&it, id, 0);
    struct task_struct *head = bpf_iter_scx_dsq_next(&it);    // 当前队首
    __u64 key = head ? head->scx.dsq_vtime : ~0ULL;           // 拷贝值后立即释放迭代器
    bpf_iter_scx_dsq_destroy(&it);
    return key;
}

// 新线程入队时检查当前 CPU 是否需要让行。刚提交的插入可能尚未出现在 DSQ 中。
static __always_inline void arbitrate_cpu(struct cpu_ctx *cpu, __u32 id, __u32 incoming, __u64 key)
{
    __u32 current = running_class(cpu);    // 持有目标运行队列锁时读取
    if (current == CLASS_NR)
        return;
    __u64 elapsed = bpf_ktime_get_ns() - cpu->running_since;    // 仅用于抢占判断
    // 两类候选均包括当前线程、刚入队的线程和已经在等待的线程。
    bool latency = current == CLASS_LATENCY || incoming == CLASS_LATENCY || queued(id, CLASS_LATENCY);
    bool batch = current == CLASS_BATCH || incoming == CLASS_BATCH || queued(id, CLASS_BATCH);
    bpf_rcu_read_lock();
    struct task_struct *curr = scx_bpf_cpu_curr(id);    // 目标 CPU 正在执行的线程
    __u64 shared = 0;    // 当前运行段与另一类就绪时间重叠的部分
    if (policy.latency_share && curr && latency && batch) {
        __u64 total = curr->se.sum_exec_runtime;    // 另一类刚到达，不追溯此前的独占时间
        __u64 now = cpu->running_since + elapsed;    // 与本次入队判定共用一个时间戳
        if (!cpu->service.shared) {
            service_begin(&cpu->service, total, true);
            cpu->service.arrival = now;
        }
        shared = shared_runtime(&cpu->service, total, now);
    }
    struct class_decision d = decide_class(cpu, current, elapsed, latency, batch, shared);    // 类间仲裁
    __u64 budget = d.winner == current ? d.budget : 0;                                // 零表示请求本次让行

    __u64 batch_head = incoming == CLASS_BATCH ? key : ~0ULL;    // 刚入队和已等待线程中较小的排序键
    if (current == CLASS_BATCH && budget && queued(id, CLASS_BATCH))
        batch_head = min_ns(batch_head, head_vruntime(dsq_id(id, CLASS_BATCH)));

    if (curr && budget && current == CLASS_BATCH && batch_head != ~0ULL) {
        struct task_ctx *task = task_state(curr);    // 与新加入的同类线程比较进度
        if (task) {
            __u64 actual = task->vruntime + weighted_time(elapsed, curr->scx.weight);               // 当前排序键
            __u64 margin = weighted_time(policy.batch_preempt_granularity_ns, curr->scx.weight);    // 让行阈值
            if (actual > batch_head + margin) {
                __u64 protect = batch_protection(cpu);               // 同类让行按当前线程计算
                __u64 delay = protect - min_ns(protect, elapsed);    // 尚未用完的保护时间
                budget = min_ns(budget, delay);
            }
        }
    }
    if (curr && budget && curr->scx.slice > budget) {
        curr->scx.slice = budget;
        if (collect_stats) {
            struct sched_stats *s = stats();    // 实际缩短的次数
            if (s)
                ++s->slice_caps;
        }
    }
    bpf_rcu_read_unlock();

    if (!budget) {
        scx_bpf_kick_cpu(id, SCX_KICK_PREEMPT);
        struct sched_stats *counters = stats();    // 请求次数，实际切换由内核决定
        if (counters)
            counters->preempts++;
    }
}

// 线程真正开始运行时，按此时仍在等待的类别限制时间片。
static __always_inline void start_slice(struct task_struct *p, struct task_ctx *task,
                                       struct cpu_ctx *cpu, __u32 id)
{
    __u32 cls = sched_class(task->source);                                                         // 当前运行类别
    __u64 slice = cls == CLASS_LATENCY ? policy.latency_slice_ns : batch_start_epoch(task, id);    // 线程额度
    // 派发到运行之间可能已有新的竞争者。
    bool other = queued(id, cls ^ 1) != 0;    // 迁移后只认目标 CPU 当前的竞争者
    if (policy.latency_share)
        service_begin(&cpu->service, p->se.sum_exec_runtime, other);
    struct class_decision d = decide_class(cpu, cls, 0, cls == CLASS_LATENCY || other,
                                           cls == CLASS_BATCH || other, 0);
    if (d.winner == cls)
        slice = min_ns(slice, d.budget);
    else
        slice = min_ns(slice, base_slice(cls));
    if (!p->scx.slice || p->scx.slice > slice)
        p->scx.slice = slice;
}
