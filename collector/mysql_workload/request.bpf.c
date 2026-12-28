#include <linux/bpf.h>
#include <linux/ptrace.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

#include "workload_collector.h"

char LICENSE[] SEC("license") = "GPL";    // eBPF 程序许可证
__u64 insert_failures;                    // 请求写入失败次数

// SQL 请求可以独立采集，无需访问 client_work_map。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);              // 按两个业务编号查找
    __uint(max_entries, 65536);                   // 包含等待导出的请求
    __type(key, struct client_request_key);       // 任务号和请求号
    __type(value, struct client_request_stats);   // 请求起止时间和错误码
} client_request_map SEC(".maps");

// SQL 属性绑定成功后，记录发送前的时间。
SEC("uprobe")
int BPF_UPROBE(request_begin, __u64 work_id, __u32 request_id)
{
    struct client_request_key key = { work_id, request_id, 0 };             // 本次 SQL 的标识
    struct client_request_stats stats = { .begin_ns = bpf_ktime_get_ns() }; // 起始记录
    if (bpf_map_update_elem(&client_request_map, &key, &stats, BPF_NOEXIST))
        __sync_fetch_and_add(&insert_failures, 1);
    return 0;
}

// 用完整响应替换起始记录，成功和失败的请求均保留。
SEC("uprobe")
int BPF_UPROBE(request_end, __u64 work_id, __u32 request_id, __u32 error)
{
    __u64 now = bpf_ktime_get_ns();                                // 响应结束时刻
    struct client_request_key key = { work_id, request_id, 0 };    // 本次 SQL 的标识
    struct client_request_stats *stats = bpf_map_lookup_elem(&client_request_map, &key);    // 发送时的记录
    if (stats) {
        struct client_request_stats done = { stats->begin_ns, now, error };    // 完整响应
        if (bpf_map_update_elem(&client_request_map, &key, &done, BPF_EXIST))
            __sync_fetch_and_add(&insert_failures, 1);
    }
    return 0;
}
