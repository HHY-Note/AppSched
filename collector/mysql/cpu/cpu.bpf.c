#include "../request/request.bpf.h"
#include "cpu.h"

const volatile __u32 mysql_pid;        // 目标 MySQL 实例
const volatile bool trace_wakeup;      // 命令读取期间的首次唤醒
__u64 wake_failures;                   // 未能登记的命令读取周期
__u64 dropped;                         // 未能写入缓冲区的事件数

// 仅发生调度切换的请求需要分配 CPU 记录。
REQUEST_TABLE(cpu_map, cpu_stats);

// do_command 入口至返回期间，仅保留首个唤醒和切入的时间。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);         // 每个连接线程一条
    __uint(max_entries, 16384);              // 与 context_map 容量一致
    __type(key, __u32);                      // TID
    __type(value, struct command_wakeup);    // 读取命令时的候选等待
} wake_map SEC(".maps");

// 仅在诊断首次唤醒时传递已配对的记录。
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);    // 用户态由 CPU 线程消费
    __uint(max_entries, 1 << 22);          // 4 MiB
} wakeups SEC(".maps");

// 只记录指定 MySQL 进程的命令读取周期。
SEC("uprobe")
int command_enter(struct pt_regs *ctx)
{
    __u64 id = bpf_get_current_pid_tgid();    // 进程号与线程号
    if (id >> 32 != mysql_pid)
        return 0;
    __u32 tid = id;                                  // 连接线程
    struct command_wakeup event = { .tid = tid };    // 等待本轮命令的首次唤醒
    if (bpf_map_update_elem(&wake_map, &tid, &event, BPF_ANY))
        __sync_fetch_and_add(&wake_failures, 1);
    return 0;
}

// 命令返回后给出候选区间，离线按 TID 和命令时间范围匹配。
SEC("uretprobe")
int command_leave(struct pt_regs *ctx)
{
    __u32 tid = bpf_get_current_pid_tgid();                                 // 连接线程
    struct command_wakeup *event = bpf_map_lookup_elem(&wake_map, &tid);    // 本轮命令
    if (!event)
        return 0;
    if (event->run_ns) {
        event->command_end_ns = bpf_ktime_get_ns();
        if (bpf_ringbuf_output(&wakeups, event, sizeof(*event), 0))
            __sync_fetch_and_add(&dropped, 1);
    }
    bpf_map_delete_elem(&wake_map, &tid);
    return 0;
}

// 连接在读取命令期间退出时清除尚未配对的唤醒。
SEC("tp_btf/sched_process_exit")
int BPF_PROG(cpu_exit, struct task_struct *task)
{
    __u32 tid = bpf_get_current_pid_tgid();    // 即将退出的线程
    bpf_map_delete_elem(&wake_map, &tid);
    return 0;
}

// 第一次切出时从请求入口补记运行时间，此后只结算新增区间。
static __always_inline void on_out(__u32 tid, __u64 now, bool preempt, unsigned state)
{
    const struct request_key *key = bpf_map_lookup_elem(&context_map, &tid);    // 切出请求
    if (!key)
        return;
    struct cpu_stats *s = bpf_map_lookup_elem(&cpu_map, key);    // 已有运行历史
    if (s) {
        switch_out(s, now, preempt, state);
        return;
    }

    const struct request_stats *request = bpf_map_lookup_elem(&request_map, key);    // 仅首次切出读起点
    if (!request)
        return;
    struct cpu_stats first = {    // 从命令入口到首次切出一直在运行
        .state_start_ns = request->begin_ns,
        .last_cpu = bpf_get_smp_processor_id(),
    };
    switch_out(&first, now, preempt, state);
    if (bpf_map_update_elem(&cpu_map, key, &first, BPF_NOEXIST))
        __sync_fetch_and_add(&insert_failures, 1);
}

// 统一使用同一时间戳结算切出和切入线程。
SEC("tp_btf/sched_switch")
int BPF_PROG(cpu_switch, bool preempt, struct task_struct *prev, struct task_struct *next, unsigned state)
{
    __u64 now = bpf_ktime_get_ns();              // 切换时间
    __u32 from = BPF_CORE_READ(prev, pid);       // 切出线程
    __u32 to = BPF_CORE_READ(next, pid);         // 切入线程
    __u32 cpu = bpf_get_smp_processor_id();      // 实际执行位置
    on_out(from, now, preempt, state);
    const struct request_key *key = bpf_map_lookup_elem(&context_map, &to);    // 切入请求
    if (key) {
        struct cpu_stats *s = bpf_map_lookup_elem(&cpu_map, key);    // 之前的就绪区间
        if (s)
            switch_in(s, now, cpu);
    } else if (trace_wakeup) {
        struct command_wakeup *event = bpf_map_lookup_elem(&wake_map, &to);    // 命令处理前的唤醒
        if (event && event->wake_ns && !event->run_ns) {
            event->run_ns = now;
            event->cpu = cpu;
        }
    }
    return 0;
}

// 唤醒后线程进入就绪状态，尚未开始执行。
SEC("tp_btf/sched_wakeup")
int BPF_PROG(cpu_wakeup, struct task_struct *task)
{
    __u64 now = bpf_ktime_get_ns();                                            // 唤醒时间
    __u32 tid = BPF_CORE_READ(task, pid);                                       // 被唤醒线程
    const struct request_key *key = bpf_map_lookup_elem(&context_map, &tid);    // 已识别请求
    if (key) {
        struct cpu_stats *s = bpf_map_lookup_elem(&cpu_map, key);    // 阻塞记录
        if (s)
            wake_up(s, now);
    } else if (trace_wakeup) {
        struct command_wakeup *event = bpf_map_lookup_elem(&wake_map, &tid);    // 尚未进入命令处理
        if (event && !event->wake_ns)
            event->wake_ns = now;
    }
    return 0;
}
