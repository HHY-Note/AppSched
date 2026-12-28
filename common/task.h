#pragma once

#include <linux/types.h>

// 线程所属的应用。
enum app_type {
    APP_UNKNOWN,    // 未识别的应用
    APP_MYSQL,      // MySQL 服务端
};

// 调度器根据线程当前执行的工作选择调度策略。
enum task_class {
    TASK_DEFAULT,       // 普通型
    TASK_LATENCY,       // 响应型
    TASK_THROUGHPUT,    // 吞吐型
};

// thread_map 使用 Linux TID（__u32）作为键，以下结构作为值。
struct appsched_thread_info {
    __u32 app_id;        // 应用标识
    __u32 task_class;    // 当前调度类别
};
