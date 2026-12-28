#pragma once

#include "common/mysql_request.h"

// 一次完整的阻塞区间，在唤醒时结束，不含后续就绪等待。
struct sleep_event {
    struct request_key key;    // 切出时正在执行的请求
    __u64 begin_ns;            // 因阻塞切出
    __u64 end_ns;              // 被唤醒
    __s32 user_stack;          // 用户栈 ID 或负错误码
    __s32 kernel_stack;        // 内核栈 ID 或负错误码
};

// 一次最多保存 64 层返回地址。
struct stack_trace {
    __u64 ip[64];    // 未使用的数组尾部为零
};
