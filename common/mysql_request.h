#pragma once

#include <linux/types.h>

// 负载程序发送的业务类型，也是分类器中对应的规则编号。
enum mysql_business_type {
    MYSQL_OLTP = 1,    // 在线事务
    MYSQL_OLAP = 2,    // 分析作业
};

// 客户端逐条绑定的查询属性，服务端分类器按相同字段解析。
struct request_context {
    __u64 work_id;          // 本轮实验中的事务号或作业号
    __u32 request_id;       // 同一任务内的请求序号
    __u32 business_type;    // OLTP 或 OLAP
};

// 同时执行中和等待导出的请求总数上限。
enum { REQUEST_CAPACITY = 65536 };

// 各模块按相同的完整键保存记录，TID 相同的连续命令互不覆盖。
struct request_key {
    __u32 tid;           // 执行请求的线程号
    __u32 request_id;    // 任务内的请求序号
    __u64 work_id;       // 本轮事务或作业编号
};
