#pragma once

#include "common/mysql_request.h"

// 同一条命令只在请求表中记录起止时间。
struct request_stats {
    __u64 begin_ns;         // 进入 dispatch_command 的时刻
    __u64 end_ns;           // 结束时刻，零表示仍在执行
    __u32 business_type;    // 客户端标记的业务类型
    __u32 task_class;       // 分类器为本条请求设置的调度类别
};
