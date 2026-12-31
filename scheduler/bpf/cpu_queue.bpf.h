// SPDX-License-Identifier: GPL-2.0
#pragma once

#include "class_policy.bpf.h"

// 以基础时间片估计排队工作量，按 CPU 相对算力归一化。
static __always_inline __u64 cpu_load(const struct cpu_ctx *cpu, __u32 id)
{
    __u32 current = running_class(cpu);                                        // 正在运行的类别
    __u64 latency = queued(id, CLASS_LATENCY) + (current == CLASS_LATENCY);    // 响应型数
    __u64 batch = queued(id, CLASS_BATCH) + (current == CLASS_BATCH);          // BATCH 数
    return (latency * policy.latency_slice_ns + batch * policy.batch_min_epoch_ns) * 1024 / cpu->capacity;
}

// 同一末级缓存内移动的开销小于跨节点迁移。
static __always_inline __u64 migration_cost(const struct cpu_ctx *from, const struct cpu_ctx *to)
{
    if (from->node != to->node)
        return policy.remote_node_ns;
    return from->llc == to->llc ? policy.same_llc_ns : policy.same_node_ns;
}

// BATCH 唤醒时只在预计节省的排队时间超过迁移代价时换核。
static __noinline __s32 batch_pick_cpu(struct task_struct *p, __s32 home)
{
    struct cpu_ctx *src = cpu_state(home);    // 内核推荐的 CPU
    if (!src)
        return home;
    __s32 best = home;                                              // 当前最优候选
    __u64 score = cpu_load(src, home);                              // 排队时间加迁移代价
    const struct cpumask *online = scx_bpf_get_online_cpumask();    // 排除离线 CPU
    int i;                                                          // 有限扫描步数
    bpf_for(i, 0, policy.scan) {
        __u32 id = (home + 1 + i) % cpu_count;    // 跳过起始 CPU
        if (!bpf_cpumask_test_cpu(id, online) || !bpf_cpumask_test_cpu(id, p->cpus_ptr))
            continue;
        const struct cpu_ctx *dst = cpu_state(id);    // 允许迁移到的 CPU
        if (!dst)
            continue;
        __u64 cost = cpu_load(dst, id) + migration_cost(src, dst);    // 候选位置的总代价
        if (cost < score) {
            best = id;
            score = cost;
        }
    }
    scx_bpf_put_cpumask(online);
    return best;
}

// 空闲 CPU 没有待派发线程时，响应型可以跳过自定义队列。
static __always_inline bool empty_cpu(__u32 id)
{
    return !queued(id, CLASS_LATENCY) && !queued(id, CLASS_BATCH) &&
           scx_bpf_dsq_nr_queued(SCX_DSQ_LOCAL_ON | id) == 0;
}

// 优先使用内核找到的空闲 CPU，繁忙时仅 BATCH 做额外负载比较。
SEC("struct_ops/select_cpu")
__s32 BPF_PROG(sched_select_cpu, struct task_struct *p, __s32 prev, __u64 flags)
{
    bool idle = false;                                            // 内核是否选中空闲 CPU
    __s32 cpu = scx_bpf_select_cpu_dfl(p, prev, flags, &idle);    // 考虑亲和性和上次运行位置
    if (task_source(p) == TASK_LATENCY) {
        if (idle && empty_cpu(cpu)) {
            scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, policy.latency_slice_ns, 0);
            struct sched_stats *counters = stats();    // 直派会跳过 enqueue
            if (counters)
                counters->direct++;
            struct request_decisions *row = decisions(p);    // 记录空闲直派
            if (row)
                ++row->direct;
        }
        return cpu;
    }

    if (idle || !policy.scan)
        return cpu;
    struct task_ctx *task = task_state(p);    // 最近迁移过的线程优先留在原核
    if (task && bpf_ktime_get_ns() - task->last_migrate_at < policy.cooldown_ns)
        return cpu;
    return batch_pick_cpu(p, cpu);
}

// 按实际目标 CPU 和当前线程类别入队。队列归属由内核 DSQ 管理。
SEC("struct_ops/enqueue")
void BPF_PROG(sched_enqueue, struct task_struct *p, __u64 flags)
{
    __u32 id = scx_bpf_task_cpu(p);           // 内核最终选择的 CPU
    __u32 source = task_source(p);            // 原始分类
    __u32 cls = sched_class(source);          // 内部队列编号
    struct task_ctx *task = task_state(p);    // 线程运行记录
    struct cpu_ctx *cpu = cpu_state(id);      // 目标 CPU 状态
    if (!task || !cpu) {
        scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, base_slice(cls), flags);
        return;
    }

    rebase_vruntime(p, task, cpu, id, source);
    __u64 slice = policy.latency_slice_ns;    // BATCH 在 running 时按实际竞争人数进一步限额
    if (cls == CLASS_BATCH)
        slice = task->epoch_left ? task->epoch_left : task->epoch_target;
    if (flags & SCX_ENQ_LAST) {
        scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice, flags);
        return;
    }
    scx_bpf_dsq_insert_vtime(p, dsq_id(id, cls), slice, task->vruntime, flags);
    if (collect_stats) {
        struct sched_stats *s = stats();    // 按实际入队类别统计
        if (s)
            ++s->enqueues[cls];
        struct request_decisions *row = decisions(p);    // 请求入队次数
        if (row)
            ++row->enqueues;
    }
    arbitrate_cpu(cpu, id, cls, task->vruntime);
    // 本核唤醒时内核会检查是否需要重新调度，保留上面的抢占决定，省去额外的空闲通知。
    if ((flags & SCX_ENQ_WAKEUP) && id == bpf_get_smp_processor_id())
        return;
    if (!(flags & SCX_ENQ_CPU_SELECTED) && !scx_bpf_task_running(p))
        scx_bpf_kick_cpu(id, SCX_KICK_IDLE);
}
