#pragma once

#include "workload.h"

#include <vector>

// 一组连接执行同类业务。OPEN 的提交数量以每秒事务数或每分钟作业数表示。
struct Load {
    mysql_business_type type;             // OLTP 或 OLAP
    unsigned workers;                     // 持久连接数
    std::vector<const Task *> tasks;      // 比例表，每个位置代表 1%
    unsigned rate = 0;                    // 每个周期计划提交的任务数
    unsigned capacity = 0;                // 等待队列容量
    unsigned range_days = 0;              // 分析作业的统计天数
    unsigned batch_days = 0;              // 分析请求的统计天数
};

// 整轮实验共用的参数。
struct Plan {
    bool open;                            // OPEN 按时提交，CLOSED 按完成情况提交
    unsigned seed;                        // 两类负载分别派生随机序列
    unsigned seconds;                     // 包含预热的负载生成时长
    std::vector<Load> loads;              // 本轮启用的业务组
};

// 按计划建立持久连接并运行负载，所有工作线程结束后返回执行结果。
bool run_workload(const YAML::Node &mysql, const Plan &plan);
