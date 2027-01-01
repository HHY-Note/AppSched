// SPDX-License-Identifier: GPL-2.0
#pragma once

#include "cpu_queue.bpf.h"

// 只有本地无任务可运行时才扫描其他 CPU，按额外排队量减迁移开销选择来源。
static __noinline bool steal_task(__u32 id, struct cpu_ctx *dst, __u32 cls)
{
    __u32 best = id;      // 尚未找到值得迁移的队列
    __u64 surplus = 0;    // 最大可节省的排队时间
    int i;                // 从上次扫描结束的位置继续
    bpf_for(i, 0, policy.scan) {
        __u32 other = (id + 1 + (dst->cursor + i) % (cpu_count - 1)) % cpu_count;    // 跳过本核
        if (!queued(other, cls))
            continue;
        const struct cpu_ctx *src = cpu_state(other);    // 远端 CPU 的负载快照
        if (!src)
            continue;
        __u64 load = cpu_load(src, other);                          // 来源总负载
        __u64 cost = base_slice(cls) + migration_cost(src, dst);    // 留一个本地任务并计入迁移代价
        if (load > cost + surplus) {
            best = other;
            surplus = load - cost;
        }
    }
    if (best == id || !scx_bpf_dsq_move_to_local(dsq_id(best, cls)))
        return false;
    struct sched_stats *counters = stats();    // 内核完成亲和性检查与实际移动
    if (counters)
        counters->steals++;
    return true;
}

// 类别胜出后再与同类队首比较。没有竞争者时允许原线程继续使用 CPU。
static __always_inline bool try_keep_running(struct task_struct *p, struct task_ctx *task,
                                             __u32 id, __u64 budget, bool peers, bool contested)
{
    __u32 cls = sched_class(task->source);    // 上轮运行类别
    if (peers) {
        __u64 head = head_vruntime(dsq_id(id, cls));    // 同类最靠前的线程
        __u64 margin = 0;                               // 响应型直接比较排序键，BATCH 允许少量领先
        if (cls == CLASS_BATCH)
            margin = weighted_time(policy.batch_preempt_granularity_ns, p->scx.weight);
        if (head < task->vruntime && task->vruntime - head > margin)
            return false;
    }
    __u64 slice;    // 本轮可续跑时间
    if (cls == CLASS_LATENCY) {
        // 独立预算已决定类别。只有同类还在排队时，连续额度才需要让给另一线程。
        if (policy.latency_share)
            contested = peers;
        if (contested && task->burst_used >= policy.latency_burst_budget_ns) {
            struct sched_stats *s = stats();    // 因连续额度不足拒绝续跑
            if (collect_stats && s)
                ++s->burst_denied;
            return false;
        }
        slice = policy.latency_slice_ns;
        if (contested)
            slice = min_ns(slice, policy.latency_burst_budget_ns - task->burst_used);
    } else {
        if (peers && !task->epoch_left)
            return false;
        slice = batch_start_epoch(task, id);
    }
    if (collect_stats) {
        struct sched_stats *s = stats();    // 本次通过的直接续跑
        if (s && cls == CLASS_LATENCY)
            ++s->latency_continues;
        struct request_decisions *row = decisions(p);    // 请求内续跑
        if (row)
            ++row->continues;
    }
    p->scx.slice = min_ns(slice, budget);
    return true;
}

// 队列长度分为 0、1、2～3 和 4 以上，使用固定下标访问计数表。
static __always_inline void count_depth(__u64 *bins, __u32 depth)
{
    if (depth == 0)
        ++bins[0];
    else if (depth == 1)
        ++bins[1];
    else if (depth < 4)
        ++bins[2];
    else
        ++bins[3];
}

// 先在本 CPU 仲裁。内核可能在 dispatch 之后才调用原线程的 stopping。
SEC("struct_ops/dispatch")
void BPF_PROG(sched_dispatch, __s32 id, struct task_struct *prev)
{
    struct cpu_ctx *cpu = cpu_state(id);    // 需要新任务的 CPU
    if (!cpu)
        return;
    struct task_ctx *task = NULL;    // 时间片耗尽但仍就绪的原线程
    __u32 current = CLASS_NR;        // 原线程的调度类别
    if (prev && (prev->scx.flags & SCX_TASK_QUEUED) && cpu->running_source != SOURCE_NR) {
        task = task_state(prev);
        if (task) {
            charge_runtime(prev, task, cpu, true);
            cpu->running_since = bpf_ktime_get_ns();
            current = sched_class(task->source);
        }
    }

    __u32 lat = queued(id, CLASS_LATENCY);    // 响应型队列长度
    __u32 bat = queued(id, CLASS_BATCH);      // BATCH 队列长度
    // 原线程还未重新入队，也参与本轮类别选择。
    struct class_decision d = decide_class(cpu, current, 0, lat || current == CLASS_LATENCY,
                                          bat || current == CLASS_BATCH, 0);
    if (policy.latency_share && (lat || current == CLASS_LATENCY) && (bat || current == CLASS_BATCH))
        ++cpu->service.choices[d.winner];
    if (collect_stats) {
        struct sched_stats *s = stats();    // 只统计本核派发，其他位置的试算不计入
        if (s) {
            count_depth(s->depth[CLASS_LATENCY], lat);
            count_depth(s->depth[CLASS_BATCH], bat);
            if ((lat || current == CLASS_LATENCY) && (bat || current == CLASS_BATCH)) {
                if (d.winner == CLASS_LATENCY)
                    ++s->latency_wins;
                else if (d.protected_run)
                    ++s->protected_wins;
                else
                    ++s->debt_wins;
            }
        }
    }
    if (prev && task && current == d.winner && task_source(prev) == task->source &&
        try_keep_running(prev, task, id, d.budget, current == CLASS_LATENCY ? lat : bat, lat || bat))
        return;

    if (lat || bat) {
        if (scx_bpf_dsq_move_to_local(dsq_id(id, d.winner)) ||
            scx_bpf_dsq_move_to_local(dsq_id(id, d.winner ^ 1)))
            return;
    }
    if (task || !policy.scan)
        return;

    __u32 first = decide_class(cpu, CLASS_NR, 0, true, true, 0).winner;    // 首选从远端取回的类别
    if (!steal_task(id, cpu, first))
        steal_task(id, cpu, first ^ 1);
    cpu->cursor += policy.scan;
}
