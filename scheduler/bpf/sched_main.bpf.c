// SPDX-License-Identifier: GPL-2.0
#include "dispatch.bpf.h"

char LICENSE[] SEC("license") = "GPL";    // 使用 sched_ext 内核接口

// 为每个可能的 CPU 创建响应型和 BATCH 虚拟时间队列。
SEC("struct_ops.s/init")
__s32 BPF_PROG(sched_init)
{
    int cpu;    // 包括暂时离线的 CPU
    bpf_for(cpu, 0, cpu_count) {
        int rc = scx_bpf_create_dsq(dsq_id(cpu, CLASS_LATENCY), -1);    // 由内核选择内存节点
        if (rc)
            return rc;
        rc = scx_bpf_create_dsq(dsq_id(cpu, CLASS_BATCH), -1);
        if (rc)
            return rc;
    }
    return 0;
}

// 线程加入调度器前分配状态，避免在入队路径上分配内存。
SEC("struct_ops.s/init_task")
__s32 BPF_PROG(sched_init_task, struct task_struct *p, struct scx_init_task_args *args)
{
    return bpf_task_storage_get(&task_storage, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE) ? 0 : -ENOMEM;
}

// 首次接管或重新启用线程时，对齐到它第一次进入的队列。
SEC("struct_ops/enable")
void BPF_PROG(sched_enable, struct task_struct *p)
{
    struct task_ctx *task = task_state(p);    // 前面已为该线程分配的存储
    if (task)
        *task = (struct task_ctx){ .last_cpu = -1, .vtime_cpu = -1 };
}

// 新一轮唤醒才重置响应型连续运行额度，单纯重新排队不重置。
SEC("struct_ops/runnable")
void BPF_PROG(sched_runnable, struct task_struct *p, __u64 flags)
{
    struct task_ctx *task = task_state(p);    // 直派线程也会进入就绪状态
    if (!task)
        return;
    if (!task->ready_at || (flags & SCX_ENQ_WAKEUP))
        task->ready_at = bpf_ktime_get_ns();
    if (flags & SCX_ENQ_WAKEUP)
        task->burst_used = 0;
}

// 在真正获得 CPU 时统一处理直派、本地派发和远端取任务。
SEC("struct_ops/running")
void BPF_PROG(sched_running, struct task_struct *p)
{
    __u32 id = scx_bpf_task_cpu(p);           // 实际执行位置
    struct cpu_ctx *cpu = cpu_state(id);      // 执行 CPU 的调度状态
    struct task_ctx *task = task_state(p);    // 当前线程
    if (!cpu || !task)
        return;

    __u64 now = bpf_ktime_get_ns();            // 开始运行的时刻
    __u32 source = task_source(p);             // 开始记账时的来源
    __u32 cls = sched_class(source);           // 运行类别
    struct sched_stats *counters = stats();    // 按来源结算等待
    if (task->last_cpu >= 0 && task->last_cpu != id) {
        task->last_migrate_at = now;
        if (counters)
            counters->migrations++;
    }
    if (counters && source < SOURCE_NR) {
        counters->source[source].runs++;
        if (task->ready_at)
            counters->source[source].ready_ns += now - task->ready_at;
    }

    rebase_vruntime(p, task, cpu, id, source);
    advance_task_vtime(cpu, cls, task->vruntime);
    struct request_decisions *row = decisions(p);    // 请求获得 CPU 时的竞争情况
    if (row) {
        ++row->runs;
        if (cls == CLASS_LATENCY && queued(id, CLASS_BATCH))
            ++row->mixed_latency_runs;
    }
    task->ready_at = 0;
    task->last_cpu = id;
    task->exec_start = p->se.sum_exec_runtime;
    cpu->running_class = cls;
    cpu->running_since = now;
    start_slice(p, task, cpu, id);
}

// 运行期间发现来源变化，先结算旧段，再按新类别限制剩余时间片。
SEC("struct_ops/tick")
void BPF_PROG(sched_tick, struct task_struct *p)
{
    struct task_ctx *task = task_state(p);    // 当前执行的线程
    __u32 source = task_source(p);            // 分类器最新标记
    if (!task || task->source == source)
        return;
    __u32 id = scx_bpf_task_cpu(p);         // 运行 CPU
    struct cpu_ctx *cpu = cpu_state(id);    // 本地调度记录
    if (!cpu)
        return;
    if (collect_stats && sched_class(source) != cpu->running_class) {
        struct sched_stats *s = stats();                 // 两类调度队列之间的变化
        struct request_decisions *row = decisions(p);    // 仅关联当前仍在处理的请求
        if (s)
            ++s->class_changes;
        if (row)
            ++row->class_changes;
    }
    charge_runtime(p, task, cpu, true);
    rebase_vruntime(p, task, cpu, id, source);
    cpu->running_since = bpf_ktime_get_ns();
    cpu->running_class = sched_class(source);
    if (p->scx.slice)
        start_slice(p, task, cpu, id);
}

// 切出时结算最后一段 CPU 时间，仍可运行的线程从现在开始重新等待。
SEC("struct_ops/stopping")
void BPF_PROG(sched_stopping, struct task_struct *p, bool runnable)
{
    __u32 id = scx_bpf_task_cpu(p);           // 线程切出的 CPU
    struct cpu_ctx *cpu = cpu_state(id);      // 分类预算
    struct task_ctx *task = task_state(p);    // 运行记录
    if (!cpu || !task)
        return;
    charge_runtime(p, task, cpu, runnable);
    __u32 cls = sched_class(task->source);          // 本段实际结算的类别
    __u64 head = head_vruntime(dsq_id(id, cls));    // 等待线程的最小排序键
    advance_task_vtime(cpu, cls, min_ns(task->vruntime, head));
    cpu->running_class = CLASS_NR;
    task->ready_at = runnable ? bpf_ktime_get_ns() : 0;
}

// 主动睡眠结束本轮计算。响应型记录相对位置，BATCH 重置连续额度。
SEC("struct_ops/quiescent")
void BPF_PROG(sched_quiescent, struct task_struct *p, __u64 flags)
{
    struct task_ctx *task = task_state(p);    // 迁移或临时离开队列不视为睡眠
    if (!task || !(flags & SCX_DEQ_SLEEP))
        return;
    task->ready_at = 0;
    task->sleeping = true;
    if (sched_class(task->source) == CLASS_BATCH) {
        reset_batch_epoch(task);
    } else {
        struct cpu_ctx *cpu = cpu_state(task->vtime_cpu);    // 睡眠前的排序队列
        if (cpu)
            task->sleep_lag = cpu->entity[CLASS_LATENCY].task_vtime - task->vruntime;
    }
}

// 先记录诊断信息，再通知加载器调度器已退出。
SEC("struct_ops/exit")
void BPF_PROG(sched_exit, struct scx_exit_info *info)
{
    bpf_probe_read_kernel_str(exit_message, sizeof(exit_message), info->msg);
    bpf_probe_read_kernel_str(exit_reason, sizeof(exit_reason), info->reason);
}

// 全量接管 sched_ext 支持的普通调度任务，队列移除与线程存储回收由内核负责。
SEC(".struct_ops.link")
struct sched_ext_ops appsched = {
    .select_cpu = (void *)sched_select_cpu,
    .enqueue    = (void *)sched_enqueue,
    .dispatch   = (void *)sched_dispatch,
    .tick       = (void *)sched_tick,
    .runnable   = (void *)sched_runnable,
    .running    = (void *)sched_running,
    .stopping   = (void *)sched_stopping,
    .quiescent  = (void *)sched_quiescent,
    .init_task  = (void *)sched_init_task,
    .enable     = (void *)sched_enable,
    .init       = (void *)sched_init,
    .exit       = (void *)sched_exit,
    .flags      = SCX_OPS_ENQ_LAST | SCX_OPS_ENQ_EXITING | SCX_OPS_ENQ_MIGRATION_DISABLED |
                  SCX_OPS_ALLOW_QUEUED_WAKEUP,
    .timeout_ms = 5000,
    .name       = "appsched",
};
