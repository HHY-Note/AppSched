#pragma once

#include <linux/bpf.h>
#include <linux/ptrace.h>
#include <stdbool.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "common/mysql_context.bpf.h"

char LICENSE[] SEC("license") = "GPL";    // 各采集对象独立加载
__u64 insert_failures;                    // 本模块创建记录失败次数

// 命令探针和阶段探针用这对内核函数避免同核抢占打断记录。
extern void bpf_preempt_disable(void) __ksym;
extern void bpf_preempt_enable(void) __ksym;

// 分类器按进程号筛选 MySQL，采集器按线程号关联请求。
struct task_struct {
    int pid;     // Linux TID
    int tgid;    // Linux 进程号
};

// 当前线程正在执行的已标记命令。
static __always_inline const struct request_key *current_request(void)
{
    __u32 tid = bpf_get_current_pid_tgid();    // 低 32 位为 TID
    return bpf_map_lookup_elem(&context_map, &tid);
}

// 逐条命令统计的模块使用相同的请求键和容量。
#define REQUEST_TABLE(name, record)                        \
    struct {                                               \
        __uint(type, BPF_MAP_TYPE_HASH);                    \
        __uint(max_entries, REQUEST_CAPACITY);              \
        __type(key, struct request_key);                    \
        __type(value, struct record);                       \
    } name SEC(".maps")
