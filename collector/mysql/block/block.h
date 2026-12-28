#pragma once

#include <linux/types.h>

// 请求执行线程的普通文件操作统计。
struct io_stats {
    __u64 start;          // 本次文件操作入口
    __u64 read_ns;        // 读取耗时
    __u64 write_ns;       // 写入耗时
    __u64 fsync_ns;       // 同步耗时
    __u64 max_io_ns;      // 最长单次耗时
    __u64 read_bytes;     // 实际读取字节数
    __u64 write_bytes;    // 实际写入字节数
    __u32 read_count;     // 读取次数
    __u32 write_count;    // 写入次数
    __u32 fsync_count;    // 同步次数
    __u32 errors;         // 返回负值的调用数
};

// 一条设备请求可以多次下发，也可以分多次完成。
struct device_io {
    __u64 insert_ns;     // 最近一次进入队列的时刻
    __u64 issue_ns;      // 最近一次下发时刻
    __u64 end_ns;        // 最后一次完成时刻
    __u64 queue_ns;      // 已观察到的排队总时长
    __u64 service_ns;    // 已下发至完成或重新排队的累计时间
    __u32 major;         // 主设备号
    __u32 minor;         // 磁盘首个次设备号
    __u32 op;            // 内核块操作编号
    __u32 bytes;         // 已完成字节数
    __u32 requeues;      // 重新排队次数
    __u32 status;        // 设备返回的错误状态
};
