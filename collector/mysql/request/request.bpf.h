#pragma once

#include "../collect.bpf.h"
#include "request.h"

// 采集器创建并回收请求表。命令探针登记和结束请求，CPU 探针只读起点。
REQUEST_TABLE(request_map, request_stats);

// 先登记请求，再公开线程关联，保证各模块查到的请求已有起始时间。
static __always_inline void collect_request_begin(__u32 tid, const struct request_context *request,
                                                  __u32 task_class, __u64 begin_ns)
{
    struct request_key key = { tid, request->request_id, request->work_id };    // 各采集模块共用的键
    struct request_stats stats = {                                              // 结束时间初始为零
        .begin_ns = begin_ns,
        .business_type = request->business_type,
        .task_class = task_class,
    };
    if (bpf_map_update_elem(&request_map, &key, &stats, BPF_NOEXIST)) {
        __sync_fetch_and_add(&insert_failures, 1);
        return;
    }
    if (bpf_map_update_elem(&context_map, &tid, &key, BPF_NOEXIST)) {
        bpf_map_delete_elem(&request_map, &key);
        __sync_fetch_and_add(&insert_failures, 1);
    }
}

// 先解除线程关联，再标记请求完成，采集器只导出已完成的记录。
static __always_inline void collect_request_end(__u32 tid)
{
    const struct request_key *key = bpf_map_lookup_elem(&context_map, &tid);    // 当前命令
    if (!key)
        return;
    struct request_stats *stats = bpf_map_lookup_elem(&request_map, key);    // 入口登记的记录

    // 取结束时间后立即解除关联，避免切换探针把后续等待计入本次请求。
    bpf_preempt_disable();
    __u64 end_ns = bpf_ktime_get_ns();    // 最后一段运行的终点
    bpf_map_delete_elem(&context_map, &tid);
    if (stats)
        stats->end_ns = end_ns;
    bpf_preempt_enable();
}
