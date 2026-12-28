// SPDX-License-Identifier: GPL-2.0
#pragma once

#include <linux/bpf.h>
#include <linux/errno.h>
#include <stdbool.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

// Linux 6.18 的 sched_ext 接口。CO-RE 按字段名定位，以下类型只列使用的字段。
struct sched_ext_entity {
    __u32 flags;        // 就绪状态
    __u32 weight;       // 线程权重
    __u64 slice;        // 剩余时间片
    __u64 dsq_vtime;    // 自定义队列的排序键
} __attribute__((preserve_access_index));

// 内核累计的线程执行时间。
struct sched_entity {
    __u64 sum_exec_runtime;    // 实际占用 CPU 的纳秒数
} __attribute__((preserve_access_index));

// 只向 kfunc 传递掩码指针，实际位图长度由内核决定。
struct cpumask {
    unsigned long bits[1];    // CO-RE 类型声明，不直接访问位图
} __attribute__((preserve_access_index));

// sched_ext 回调提供的目标线程。
struct task_struct {
    int pid;                           // Linux TID
    const struct cpumask *cpus_ptr;    // 可运行的 CPU 集合
    struct cpumask cpus_mask;          // 保留嵌入类型，避免 Clang 14 只生成 cpumask 前置声明
    struct sched_entity se;            // 执行时间
    struct sched_ext_entity scx;       // 调度状态
} __attribute__((preserve_access_index));

// 调度器退出时由内核提供原因和详细信息。
struct scx_exit_info {
    const char *reason;    // 退出原因
    char *msg;             // 内核诊断
} __attribute__((preserve_access_index));

struct scx_init_task_args;

// libbpf 将已实现的回调按成员名绑定到内核 sched_ext_ops。
struct sched_ext_ops {
    __s32 (*select_cpu)(struct task_struct *, __s32, __u64);                  // 唤醒选核
    void (*enqueue)(struct task_struct *, __u64);                             // 入队
    void (*dispatch)(__s32, struct task_struct *);                            // 派发或续跑
    void (*tick)(struct task_struct *);                                       // 运行中检查类别
    void (*runnable)(struct task_struct *, __u64);                            // 进入就绪状态
    void (*running)(struct task_struct *);                                    // 开始执行
    void (*stopping)(struct task_struct *, bool);                             // 停止执行
    void (*quiescent)(struct task_struct *, __u64);                           // 离开就绪状态
    __s32 (*init_task)(struct task_struct *, struct scx_init_task_args *);    // 分配线程状态
    void (*enable)(struct task_struct *);                                     // 接管线程
    __s32 (*init)(void);                                                      // 创建队列
    void (*exit)(struct scx_exit_info *);                                     // 报告退出
    __u64 flags;                                                              // 接管选项
    __u32 timeout_ms;                                                         // 就绪任务停滞检测
    char name[128];                                                           // sysfs 中可见的名称
};

// 内核 DSQ 迭代器的公开存储空间，内容由内核维护。
struct bpf_iter_scx_dsq {
    __u64 __opaque[6];    // Linux 6.18 的迭代器大小
};

#define SCX_DSQ_LOCAL            ((1ULL << 63) | 2)    // 当前 CPU 的本地队列
#define SCX_DSQ_GLOBAL           ((1ULL << 63) | 1)    // 内核全局队列
#define SCX_DSQ_LOCAL_ON         (3ULL << 62)          // 低位附加目标 CPU 编号
#define SCX_TASK_QUEUED          (1U << 0)             // 原线程仍然就绪
#define SCX_ENQ_WAKEUP           (1ULL << 0)           // 睡眠后唤醒
#define SCX_ENQ_CPU_SELECTED     (1ULL << 10)          // 已经执行选核
#define SCX_ENQ_LAST             (1ULL << 41)          // 当前 CPU 最后一个可运行线程
#define SCX_DEQ_SLEEP            (1ULL << 0)           // 主动睡眠
#define SCX_KICK_IDLE            (1ULL << 0)           // 唤醒空闲 CPU
#define SCX_KICK_PREEMPT         (1ULL << 1)           // 触发重新调度
#define SCX_OPS_ENQ_LAST         (1ULL << 1)           // 最后一个就绪线程也交给调度器
#define SCX_OPS_ENQ_EXITING      (1ULL << 2)           // 接收正在退出的线程
#define SCX_OPS_ENQ_MIGRATION_DISABLED (1ULL << 4)     // 接收暂时禁止迁移的线程
#define SCX_OPS_ALLOW_QUEUED_WAKEUP    (1ULL << 5)     // 支持远程排队唤醒

// 创建自定义队列、按虚拟时间入队及向本地队列派发。
extern __s32 scx_bpf_create_dsq(__u64 id, __s32 node) __ksym;
extern void scx_bpf_dsq_insert(struct task_struct *p, __u64 id, __u64 slice, __u64 flags) __ksym;
extern void scx_bpf_dsq_insert_vtime(struct task_struct *p, __u64 id, __u64 slice,
                                     __u64 vtime, __u64 flags) __ksym;
extern bool scx_bpf_dsq_move_to_local(__u64 id) __ksym;
extern __s32 scx_bpf_dsq_nr_queued(__u64 id) __ksym;

// 读取队首排序键，迭代器不拥有线程。
extern int bpf_iter_scx_dsq_new(struct bpf_iter_scx_dsq *it, __u64 id, __u64 flags) __ksym;
extern struct task_struct *bpf_iter_scx_dsq_next(struct bpf_iter_scx_dsq *it) __ksym;
extern void bpf_iter_scx_dsq_destroy(struct bpf_iter_scx_dsq *it) __ksym;

// 选核、亲和性检查及调度通知。
extern __s32 scx_bpf_select_cpu_dfl(struct task_struct *p, __s32 prev, __u64 flags, bool *idle) __ksym;
extern __s32 scx_bpf_task_cpu(const struct task_struct *p) __ksym;
extern bool scx_bpf_task_running(const struct task_struct *p) __ksym;
extern bool bpf_cpumask_test_cpu(__u32 cpu, const struct cpumask *mask) __ksym;
extern void scx_bpf_kick_cpu(__s32 cpu, __u64 flags) __ksym;
extern struct task_struct *scx_bpf_cpu_curr(__s32 cpu) __ksym;
extern void bpf_rcu_read_lock(void) __ksym;
extern void bpf_rcu_read_unlock(void) __ksym;
extern const struct cpumask *scx_bpf_get_online_cpumask(void) __ksym;
extern void scx_bpf_put_cpumask(const struct cpumask *mask) __ksym;
