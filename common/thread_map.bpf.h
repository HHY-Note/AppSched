#pragma once

#include "task.h"

// 分类器创建并固定线程表，调度器在加载前绑定同一张表。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);               // 按线程号查找
    __uint(max_entries, 16384);                    // 最多登记的线程数
    __type(key, __u32);                            // Linux TID
    __type(value, struct appsched_thread_info);    // 应用标识和调度类别
} thread_map SEC(".maps");
