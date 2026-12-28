#include <linux/bpf.h>
#include <stdbool.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "../cpu/cpu.h"

char LICENSE[] SEC("license") = "GPL";    // 后台线程探针

// 通过 BTF 读取事件涉及的 Linux TID。
struct task_struct {
    int pid;    // 目标线程号
};

// 由用户态按 Performance Schema 的后台线程名单登记，不依赖前台请求。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);     // 线程退出时移除
    __uint(max_entries, 16384);          // 在册后台线程上限
    __type(key, __u32);                  // Linux TID
    __type(value, struct cpu_stats);     // 自登记以来的调度统计
} background_map SEC(".maps");

// 注册时线程可能已经在运行或睡眠，只从第一个可观察事件开始计时。
SEC("tp_btf/sched_switch")
int BPF_PROG(background_switch, bool preempt, struct task_struct *prev, struct task_struct *next, unsigned state)
{
    __u64 now = bpf_ktime_get_ns();                                      // 调度时刻
    __u32 cpu = bpf_get_smp_processor_id();                               // 所在 CPU
    __u32 from = BPF_CORE_READ(prev, pid);                                // 离开 CPU 的线程
    __u32 to = BPF_CORE_READ(next, pid);                                  // 获得 CPU 的线程
    struct cpu_stats *s = bpf_map_lookup_elem(&background_map, &from);    // 切出记录
    if (s) {
        if (!s->state_start_ns) {
            s->state_start_ns = now;
            s->last_cpu = cpu;
        }
        switch_out(s, now, preempt, state);
    }
    s = bpf_map_lookup_elem(&background_map, &to);
    if (s) {
        if (!s->state_start_ns)
            s->state_start_ns = now;
        if (!s->switch_in_count)
            s->last_cpu = cpu;
        switch_in(s, now, cpu);
    }
    return 0;
}

// 登记后首次观察到唤醒时，登记前的阻塞时长未知。
SEC("tp_btf/sched_wakeup")
int BPF_PROG(background_wakeup, struct task_struct *task)
{
    __u32 tid = BPF_CORE_READ(task, pid);                                 // 后台线程
    struct cpu_stats *s = bpf_map_lookup_elem(&background_map, &tid);     // 仅处理名单内线程
    if (s) {
        __u64 now = bpf_ktime_get_ns();    // 本次唤醒时刻
        if (!s->state_start_ns) {
            s->state = BLOCKED;
            s->state_start_ns = now;
        }
        wake_up(s, now);
    }
    return 0;
}

// 清理退出线程，避免同号的新线程继承历史数据。
SEC("tp_btf/sched_process_exit")
int BPF_PROG(background_exit, struct task_struct *task)
{
    __u32 tid = bpf_get_current_pid_tgid();    // 当前退出的线程
    bpf_map_delete_elem(&background_map, &tid);
    return 0;
}
