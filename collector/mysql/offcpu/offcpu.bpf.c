#include "../collect.bpf.h"
#include "offcpu.h"

const volatile bool user_stack;       // 采集用户栈
const volatile bool kernel_stack;     // 采集内核栈
const volatile __u64 min_ns;          // 输出最短阻塞时长
__u64 dropped;                        // 事件缓冲区空间不足
__u64 stack_errors;                   // 获取调用栈失败次数

// 线程在睡眠期间不会并发处理另一条命令。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);      // 尚未唤醒的线程
    __uint(max_entries, 16384);           // 关联的线程数上限
    __type(key, __u32);                   // TID
    __type(value, struct sleep_event);    // 切出时的请求和栈
} offcpu_map SEC(".maps");

// 相同地址序列只保存一次，栈 ID 在当前实验期间使用。
struct {
    __uint(type, BPF_MAP_TYPE_STACK_TRACE);    // 地址序列
    __uint(max_entries, 8192);                 // 不覆盖已有 ID
    __type(key, __u32);                        // 栈编号
    __type(value, struct stack_trace);         // 返回地址
} stack_map SEC(".maps");

// 唤醒事件独立输出，一条请求可以包含多个阻塞区间。
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);    // 传递已配对区间
    __uint(max_entries, 1 << 22);          // 4 MiB
} sleeps SEC(".maps");

// 在当前线程切出之前抓栈，不能等到被其他线程唤醒后再抓。
SEC("raw_tp/sched_switch")
int sleep_begin(struct bpf_raw_tracepoint_args *ctx)
{
    if (ctx->args[0] || !ctx->args[3])
        return 0;
    const struct request_key *key = current_request();    // 即将睡眠的请求
    if (!key)
        return 0;
    struct sleep_event e = { .key = *key, .begin_ns = bpf_ktime_get_ns(),    // 本次阻塞的起点
                             .user_stack = -1, .kernel_stack = -1 };
    if (user_stack)
        e.user_stack = bpf_get_stackid(ctx, &stack_map, BPF_F_USER_STACK);
    if (kernel_stack)
        e.kernel_stack = bpf_get_stackid(ctx, &stack_map, 0);
    if (user_stack && e.user_stack < 0)
        __sync_fetch_and_add(&stack_errors, 1);
    if (kernel_stack && e.kernel_stack < 0)
        __sync_fetch_and_add(&stack_errors, 1);
    if (bpf_map_update_elem(&offcpu_map, &e.key.tid, &e, BPF_ANY))
        __sync_fetch_and_add(&insert_failures, 1);
    return 0;
}

// 阈值只过滤输出，短阻塞也必须回收配对记录。
SEC("tp_btf/sched_wakeup")
int BPF_PROG(sleep_end, struct task_struct *task)
{
    __u32 tid = BPF_CORE_READ(task, pid);                               // 被唤醒的线程
    struct sleep_event *e = bpf_map_lookup_elem(&offcpu_map, &tid);     // 切出记录
    if (!e)
        return 0;
    e->end_ns = bpf_ktime_get_ns();
    if (e->end_ns - e->begin_ns >= min_ns && bpf_ringbuf_output(&sleeps, e, sizeof(*e), 0))
        __sync_fetch_and_add(&dropped, 1);
    bpf_map_delete_elem(&offcpu_map, &tid);
    return 0;
}
