#include "../collect.bpf.h"
#include "userspace.h"

// 仅记录进入已选 MySQL 函数的请求。
REQUEST_TABLE(userspace_map, stages);

// 按挂载时设置的阶段编号记录当前请求的函数入口。
static __always_inline void record_stage(struct pt_regs *ctx)
{
    const struct request_key *key = current_request();    // 当前请求
    if (!key)
        return;
    __u64 i = bpf_get_attach_cookie(ctx);    // 函数所属阶段
    if (i >= STAGE_COUNT)
        return;
    struct stages *s = bpf_map_lookup_elem(&userspace_map, key);    // 本请求累计记录
    if (s) {
        enter_span(&s->stage[i], bpf_ktime_get_ns());
    } else {
        struct stages first = {};    // 首次命中时同时写入该阶段的起点
        enter_span(&first.stage[i], bpf_ktime_get_ns());
        if (bpf_map_update_elem(&userspace_map, key, &first, BPF_NOEXIST))
            __sync_fetch_and_add(&insert_failures, 1);
    }
}

// 保护首次建表时暂存在探针栈上的阶段记录。
SEC("uprobe")
int stage_enter(struct pt_regs *ctx)
{
    bpf_preempt_disable();
    record_stage(ctx);
    bpf_preempt_enable();
    return 0;
}

// 返回时只更新对应阶段，保留其余阶段的统计。
SEC("uretprobe")
int stage_leave(struct pt_regs *ctx)
{
    const struct request_key *key = current_request();    // 当前请求
    if (!key)
        return 0;
    __u64 i = bpf_get_attach_cookie(ctx);                           // 本次返回的阶段
    struct stages *s = bpf_map_lookup_elem(&userspace_map, key);    // 各阶段记录
    if (s && i < STAGE_COUNT)
        leave_span(&s->stage[i], bpf_ktime_get_ns());
    return 0;
}
