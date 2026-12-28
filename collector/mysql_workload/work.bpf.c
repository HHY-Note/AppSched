#include <linux/bpf.h>
#include <linux/ptrace.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

#include "workload_collector.h"

char LICENSE[] SEC("license") = "GPL";    // eBPF 程序许可证
__u64 insert_failures;                    // 任务写入失败次数

// 提交线程与执行线程通过同一个 work_id 更新任务。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);          // 按任务号查找
    __uint(max_entries, 65536);               // 包含等待导出的任务
    __type(key, __u64);                       // work_id
    __type(value, struct work_stats);         // 任务起止时间和结果
} client_work_map SEC(".maps");

// 提交时登记任务类型和接收结果，被拒绝的任务也保留具体业务编号。
SEC("uprobe")
int BPF_UPROBE(work_submit, __u64 work_id, __u32 business_type, __u32 task_type, __u32 accepted)
{
    struct work_stats stats = {};    // 本次提交的任务
    stats.submit_ns = bpf_ktime_get_ns();
    stats.business_type = business_type;
    stats.task_type = task_type;
    stats.state = accepted ? WORK_PENDING : WORK_REJECTED;
    if (bpf_map_update_elem(&client_work_map, &work_id, &stats, BPF_NOEXIST))
        __sync_fetch_and_add(&insert_failures, 1);
    return 0;
}

// 工作线程领取任务后，只补记开始执行的时刻。
SEC("uprobe")
int BPF_UPROBE(work_begin, __u64 work_id)
{
    __u64 now = bpf_ktime_get_ns();                                                // 开始执行时刻
    struct work_stats *stats = bpf_map_lookup_elem(&client_work_map, &work_id);    // 已接收的任务
    if (stats)
        stats->begin_ns = now;
    return 0;
}

// 用完整记录替换执行中的记录，让采集器一次读到结束时间、请求数和结果。
SEC("uprobe")
int BPF_UPROBE(work_end, __u64 work_id, __u32 success, __u32 request_count)
{
    __u64 now = bpf_ktime_get_ns();                                                // 业务结束时刻
    struct work_stats *stats = bpf_map_lookup_elem(&client_work_map, &work_id);    // 正在执行的任务
    if (!stats)
        return 0;

    struct work_stats done = *stats;    // 待输出的完整任务
    done.end_ns = now;
    done.request_count = request_count;
    done.state = success ? WORK_SUCCESS : WORK_FAILED;
    if (bpf_map_update_elem(&client_work_map, &work_id, &done, BPF_EXIST))
        __sync_fetch_and_add(&insert_failures, 1);
    return 0;
}
