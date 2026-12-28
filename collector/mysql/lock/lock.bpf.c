#include "../collect.bpf.h"
#include "../span.h"

// 一条请求可能多次进入 InnoDB 的数据锁等待路径。
REQUEST_TABLE(lock_map, span);

// 首次进入时建表，不为无锁等待的请求分配空间。
SEC("uprobe")
int lock_enter(struct pt_regs *ctx)
{
    const struct request_key *key = current_request();    // 当前带标签的请求
    if (!key)
        return 0;
    struct span *s = bpf_map_lookup_elem(&lock_map, key);    // 已有累计记录
    if (s) {
        enter_span(s, bpf_ktime_get_ns());
    } else {
        struct span first = { .start = bpf_ktime_get_ns(), .depth = 1 };    // 首次等待
        if (bpf_map_update_elem(&lock_map, key, &first, BPF_NOEXIST))
            __sync_fetch_and_add(&insert_failures, 1);
    }
    return 0;
}

// 返回时只结算等待函数耗时，是否实际睡眠由调度事件判定。
SEC("uretprobe")
int lock_leave(struct pt_regs *ctx)
{
    const struct request_key *key = current_request();    // 返回时仍在处理的请求
    if (key) {
        struct span *s = bpf_map_lookup_elem(&lock_map, key);    // 入口建立的记录
        if (s)
            leave_span(s, bpf_ktime_get_ns());
    }
    return 0;
}
