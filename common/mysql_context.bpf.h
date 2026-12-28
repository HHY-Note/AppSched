#pragma once

#include "common/mysql_request.h"

// 分类器登记正在执行的命令，采集器和调度器按 TID 读取。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);        // 按线程号查找
    __uint(max_entries, 16384);             // 最大并发请求数
    __type(key, __u32);                     // Linux TID
    __type(value, struct request_key);      // 当前命令的完整请求键
} context_map SEC(".maps");
