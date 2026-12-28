#pragma once

#include "common/mysql_request.h"

#include <mysql.h>
#include <cstdint>

// Uprobe 按符号挂载。禁止内联，并阻止 GCC 为固定参数生成绕过原入口的函数副本。
#if __has_attribute(noipa)
#define WORKLOAD_PROBE extern "C" __attribute__((noipa))
#else
#define WORKLOAD_PROBE extern "C" __attribute__((noinline))
#endif

namespace YAML { class Node; }
struct Work;

// 客户端用固定编号区分业务，供任务生成和 work_submit 探针使用。
enum TaskType : uint32_t {
    QUERY_ORDER_STATUS   = 1,    // 查询最近订单状态
    QUERY_ORDER_DETAIL   = 2,    // 查询订单明细
    UPDATE_DELIVERY_SLOT = 3,    // 修改订单配送时段
    SALES_SUMMARY        = 4,    // 汇总销售额
    PRODUCT_SALES        = 5,    // 统计商品销量
    CATEGORY_SALES       = 6,    // 统计各类商品销量和销售额
};

// 一种可由配置选用的业务。函数在当前工作线程的持久连接上执行。
struct Task {
    const char *name;                     // 配置文件中的业务名
    mysql_business_type business_type;    // 发送给 MySQL 的类别，OLTP 或 OLAP
    TaskType task_type;                   // 客户端使用的具体业务编号
    void (*execute)(MYSQL *, Work &);     // 执行一项完整业务
};

// 一项业务从产生到完成只交给一个工作线程，内部请求按发送顺序编号。
struct Work {
    request_context tags;             // 与分类器共用的三个查询属性
    const Task *task;                 // 本次执行的业务
    uint64_t target;                  // 客户编号、订单编号或报表起始日的 TO_DAYS 值
    unsigned range_days = 0;          // 报表覆盖的天数
    unsigned batch_days = 0;          // 每次统计的天数上限
};
