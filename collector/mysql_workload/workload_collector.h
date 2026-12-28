#pragma once

#include <linux/types.h>

// 已完成、失败或被拒绝的任务可以输出。
enum work_state {
    WORK_PENDING,     // 已接收，尚未结束
    WORK_SUCCESS,     // 执行成功
    WORK_FAILED,      // 执行失败
    WORK_REJECTED,    // 未进入工作队列
};

// client_work_map 以 work_id 为键，时间单位为纳秒。
struct work_stats {
    __u64 submit_ns;        // 提交时刻
    __u64 begin_ns;         // 开始执行时刻
    __u64 end_ns;           // 执行结束时刻
    __u32 business_type;    // 在线事务或分析作业
    __u32 task_type;        // 具体业务编号
    __u32 request_count;    // 已发出的 SQL 请求数
    __u32 state;            // 任务状态
};

// 客户端请求只用两个编号关联，不依赖发出请求的线程。
struct client_request_key {
    __u64 work_id;       // 所属事务或作业编号
    __u32 request_id;    // 本次请求在任务内的序号
    __u32 reserved;      // 键按 8 字节对齐，固定为零
};

// end_ns 为零时，请求仍在执行。
struct client_request_stats {
    __u64 begin_ns;    // 发出 SQL 前的时刻
    __u64 end_ns;      // 收齐响应或发生错误的时刻
    __u32 error;       // MySQL 错误码，成功时为零
};
