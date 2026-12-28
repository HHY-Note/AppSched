#pragma once

#include <linux/types.h>

// 两种就绪状态分别表示唤醒后等待和切出后重新排队。
enum execution_state {
    RUNNING,           // 正在执行
    BLOCKED,           // 等待事件
    WAKEUP_READY,      // 刚被唤醒
    REQUEUE_READY,     // 切出后仍可运行
};

// 请求与后台线程共用同一套调度计时规则。
struct cpu_stats {
    __u64 state_start_ns;         // 本段起点
    __u64 running_ns;             // 累计运行时间
    __u64 blocked_ns;             // 累计阻塞时间
    __u64 wakeup_ready_ns;        // 唤醒后等待
    __u64 requeue_ready_ns;       // 重新排队等待
    __u64 max_running_ns;         // 最长连续运行
    __u64 max_blocked_ns;         // 最长阻塞
    __u64 max_wakeup_ready_ns;    // 唤醒后最长等待
    __u64 max_requeue_ready_ns;   // 重新排队最长等待
    __u32 switch_in_count;        // 切入次数
    __u32 preempt_count;          // 内核标记的抢占次数
    __u32 block_count;            // 阻塞次数
    __u32 wakeup_count;           // 唤醒次数
    __u32 cpu_change_count;       // 相邻运行片段换核次数
    __u32 last_cpu;               // 最近一次运行位置
    __u32 state;                  // 当前状态
};

// 结算一个互斥的运行区间。用户态只在副本上补齐最后一段。
static inline void account(struct cpu_stats *s, __u64 now)
{
    __u64 ns = now - s->state_start_ns;    // 本段时长
    s->state_start_ns = now;
    if (s->state == RUNNING) {
        s->running_ns += ns;
        if (ns > s->max_running_ns)
            s->max_running_ns = ns;
    } else if (s->state == BLOCKED) {
        s->blocked_ns += ns;
        if (ns > s->max_blocked_ns)
            s->max_blocked_ns = ns;
    } else if (s->state == WAKEUP_READY) {
        s->wakeup_ready_ns += ns;
        if (ns > s->max_wakeup_ready_ns)
            s->max_wakeup_ready_ns = ns;
    } else {
        s->requeue_ready_ns += ns;
        if (ns > s->max_requeue_ready_ns)
            s->max_requeue_ready_ns = ns;
    }
}

// 离开 CPU 时区分主动阻塞和仍然可运行的线程。
static inline void switch_out(struct cpu_stats *s, __u64 now, bool preempt, unsigned prev_state)
{
    account(s, now);
    if (!preempt && prev_state) {
        s->state = BLOCKED;
        ++s->block_count;
    } else {
        s->state = REQUEUE_READY;
        s->preempt_count += preempt;
    }
}

// 唤醒只结束阻塞区间，真正执行要等下一次切入。
static inline void wake_up(struct cpu_stats *s, __u64 now)
{
    if (s->state == BLOCKED) {
        account(s, now);
        s->state = WAKEUP_READY;
        ++s->wakeup_count;
    }
}

// 在线程开始执行时结算就绪等待和 CPU 变化。
static inline void switch_in(struct cpu_stats *s, __u64 now, __u32 cpu)
{
    account(s, now);
    s->state = RUNNING;
    ++s->switch_in_count;
    s->cpu_change_count += s->last_cpu != cpu;
    s->last_cpu = cpu;
}

// 尚未取得请求编号时，按连接线程和命令时间范围关联首次唤醒。
struct command_wakeup {
    __u64 wake_ns;           // 读取命令时首次唤醒
    __u64 run_ns;            // 唤醒后首次获得 CPU
    __u64 command_end_ns;    // do_command 返回时刻
    __u32 tid;               // 连接线程
    __u32 cpu;               // 首次运行的位置
};
