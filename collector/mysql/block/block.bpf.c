#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include "block.h"

char LICENSE[] SEC("license") = "GPL";    // 块设备事件
__u64 insert_failures;                   // 插入设备请求失败次数
__u64 dropped;                           // 完成事件写入失败次数

// CO-RE 按成员名定位目标磁盘。
struct gendisk {
    int major;          // 主设备号
    int first_minor;    // 磁盘首个次设备号
};
struct request_queue {
    struct gendisk *disk;    // 请求队列所属磁盘
};
struct request {
    struct request_queue *q;    // 设备队列
    unsigned cmd_flags;         // 操作类型与标志
    unsigned __data_len;        // 完成本段前剩余的字节数
};

// 请求指针只在内核中用于配对，输出不包含内核地址。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);    // 跟踪设备请求生命周期
    __uint(max_entries, 65536);         // 最大在途记录数
    __type(key, __u64);                 // struct request 指针
    __type(value, struct device_io);    // 累计的设备时延
} block_map SEC(".maps");

// 设备完成事件独立于前台 SQL 生命周期。
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);    // 设备事件缓冲区
    __uint(max_entries, 1 << 22);          // 4 MiB
} completions SEC(".maps");

// 首次插入或合并后复用请求对象时重建记录，重新排队时沿用旧记录。
SEC("raw_tp/block_rq_insert")
int rq_insert(struct bpf_raw_tracepoint_args *ctx)
{
    __u64 key = ctx->args[0];                                      // 请求对象
    struct device_io *io = bpf_map_lookup_elem(&block_map, &key);    // 重排的累计数据
    if (io && io->requeues && !io->issue_ns)
        return 0;
    struct device_io row = { .insert_ns = bpf_ktime_get_ns() };    // 排队起点
    if (bpf_map_update_elem(&block_map, &key, &row, BPF_ANY))
        __sync_fetch_and_add(&insert_failures, 1);
    return 0;
}

// 直接下发的请求没有插入事件，保留 insert_ns 为零。
SEC("raw_tp/block_rq_issue")
int rq_issue(struct bpf_raw_tracepoint_args *ctx)
{
    __u64 key = ctx->args[0];                                        // 请求对象
    struct request *rq = (void *)key;                                 // 只通过 CO-RE 读取字段
    struct device_io *io = bpf_map_lookup_elem(&block_map, &key);     // 可能绕过排队
    struct device_io row = {};                                       // 本次下发
    if (io)
        row = *io;
    row.issue_ns = bpf_ktime_get_ns();
    if (row.insert_ns)
        row.queue_ns += row.issue_ns - row.insert_ns;
    row.major = BPF_CORE_READ(rq, q, disk, major);
    row.minor = BPF_CORE_READ(rq, q, disk, first_minor);
    row.op = BPF_CORE_READ(rq, cmd_flags) & 0xff;
    if (bpf_map_update_elem(&block_map, &key, &row, BPF_ANY))
        __sync_fetch_and_add(&insert_failures, 1);
    return 0;
}

// 请求退回队列时结束当前设备处理区间。
SEC("raw_tp/block_rq_requeue")
int rq_requeue(struct bpf_raw_tracepoint_args *ctx)
{
    __u64 key = ctx->args[0];                                        // 重新排队的请求
    struct device_io *io = bpf_map_lookup_elem(&block_map, &key);     // 已下发的记录
    if (io && io->issue_ns) {
        io->insert_ns = bpf_ktime_get_ns();
        io->service_ns += io->insert_ns - io->issue_ns;
        io->issue_ns = 0;
        ++io->requeues;
    }
    return 0;
}

// 分段完成时累加字节数，只在最后一段结束后发送一次。
SEC("raw_tp/block_rq_complete")
int rq_complete(struct bpf_raw_tracepoint_args *ctx)
{
    __u64 key = ctx->args[0];                                        // 请求对象
    __u32 bytes = ctx->args[2];                                      // 本段完成字节数
    struct device_io *io = bpf_map_lookup_elem(&block_map, &key);     // 下发记录
    if (!io || !io->issue_ns)
        return 0;
    io->bytes += bytes;
    if (ctx->args[1])
        io->status = (__u8)ctx->args[1];
    if (bytes < BPF_CORE_READ((struct request *)key, __data_len))
        return 0;
    io->end_ns = bpf_ktime_get_ns();
    io->service_ns += io->end_ns - io->issue_ns;
    if (bpf_ringbuf_output(&completions, io, sizeof(*io), 0))
        __sync_fetch_and_add(&dropped, 1);
    bpf_map_delete_elem(&block_map, &key);
    return 0;
}
