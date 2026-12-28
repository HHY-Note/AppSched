#include "../collect.bpf.h"
#include "block.h"
#include <linux/stat.h>

// 只读取文件类型，排除套接字、管道和设备文件。
struct inode {
    __u16 i_mode;    // 类型与权限位
};

struct file {
    struct inode *f_inode;    // 文件对应的 inode
};

// 只在请求线程实际访问普通文件时分配记录。
REQUEST_TABLE(io_map, io_stats);

// 读、写和同步共用入口计时。内核通过 CO-RE 定位文件类型字段。
static __always_inline int io_begin(struct file *file)
{
    const struct request_key *key = current_request();    // 正在执行的 SQL
    if (!key || !S_ISREG(BPF_CORE_READ(file, f_inode, i_mode)))
        return 0;

    struct io_stats *s = bpf_map_lookup_elem(&io_map, key);    // 当前请求的文件统计
    if (s) {
        s->start = bpf_ktime_get_ns();
    } else {
        struct io_stats first = { .start = bpf_ktime_get_ns() };    // 首次访问
        if (bpf_map_update_elem(&io_map, key, &first, BPF_NOEXIST))
            __sync_fetch_and_add(&insert_failures, 1);
    }
    return 0;
}

// 文件操作类型由对应的返回探针确定。
enum operation { READ_FILE, WRITE_FILE, SYNC_FILE };

// 按实际返回值统计字节数。同步调用只统计次数与耗时。
static __always_inline int io_end(enum operation op, long result)
{
    const struct request_key *key = current_request();    // 当前请求
    if (!key)
        return 0;
    struct io_stats *s = bpf_map_lookup_elem(&io_map, key);    // 入口已筛选普通文件
    if (!s || !s->start)
        return 0;

    __u64 ns = bpf_ktime_get_ns() - s->start;    // 本次文件操作耗时
    s->start = 0;
    if (result < 0) {
        ++s->errors;
        result = 0;
    }
    if (ns > s->max_io_ns)
        s->max_io_ns = ns;
    if (op == READ_FILE) {
        ++s->read_count;
        s->read_bytes += result;
        s->read_ns += ns;
    } else if (op == WRITE_FILE) {
        ++s->write_count;
        s->write_bytes += result;
        s->write_ns += ns;
    } else {
        ++s->fsync_count;
        s->fsync_ns += ns;
    }
    return 0;
}

// read 和 pread 进入 VFS 读路径。
SEC("fentry/vfs_read")
int BPF_PROG(read_enter, struct file *file)
{
    return io_begin(file);
}

// 记录实际读取量。
SEC("fexit/vfs_read")
int BPF_PROG(read_leave, struct file *file, void *buf, unsigned long count, __s64 *pos, long result)
{
    return io_end(READ_FILE, result);
}

// write 和 pwrite 进入 VFS 写路径。
SEC("fentry/vfs_write")
int BPF_PROG(write_enter, struct file *file)
{
    return io_begin(file);
}

// 记录实际写入量。
SEC("fexit/vfs_write")
int BPF_PROG(write_leave, struct file *file, void *buf, unsigned long count, __s64 *pos, long result)
{
    return io_end(WRITE_FILE, result);
}

// fsync 和 fdatasync 进入文件同步路径。
SEC("fentry/vfs_fsync_range")
int BPF_PROG(sync_enter, struct file *file)
{
    return io_begin(file);
}

// 记录文件同步时间和返回状态。
SEC("fexit/vfs_fsync_range")
int BPF_PROG(sync_leave, struct file *file, __s64 start, __s64 end, int datasync, int result)
{
    return io_end(SYNC_FILE, result);
}
