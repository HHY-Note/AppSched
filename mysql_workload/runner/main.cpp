#include "runner.h"
#include "olap/olap.h"
#include "oltp/oltp.h"

#include <yaml-cpp/yaml.h>
#include <algorithm>
#include <iostream>
#include <stdexcept>

// 具体业务编号固定，调整配置中的顺序或占比不会改变探针参数。
static const Task tasks[] = {
    {"query_order_status",   MYSQL_OLTP, QUERY_ORDER_STATUS,   query_order_status},
    {"query_order_detail",   MYSQL_OLTP, QUERY_ORDER_DETAIL,   query_order_detail},
    {"update_delivery_slot", MYSQL_OLTP, UPDATE_DELIVERY_SLOT, update_delivery_slot},
    {"sales_summary",        MYSQL_OLAP, SALES_SUMMARY,        sales_summary},
    {"product_sales",        MYSQL_OLAP, PRODUCT_SALES,        product_sales},
    {"category_sales",       MYSQL_OLAP, CATEGORY_SALES,       category_sales},
};

// 读取必须为正的数量参数，避免零间隔和没有消费者的队列。
static unsigned positive(const YAML::Node &node, const std::string &key) {
    const int value = node[key].as<int>();                       // 转为无符号数前先检查取值
    if (value <= 0)
        throw std::runtime_error(key + " 必须大于 0");
    return value;
}

// 只读取启用的负载。MIX 只替换工作线程数，其他字段来自各自的配置段。
static Load read_load(const YAML::Node &config, mysql_business_type type, bool mix, bool open) {
    const bool online = type == MYSQL_OLTP;                        // 在线业务使用秒作为周期
    const std::string name = online ? "oltp" : "olap";             // 负载配置段
    const auto section = config[name];                             // 该组独立的业务参数
    Load load{};                                                   // 当前组的执行计划
    load.type = type;
    load.workers = mix ? positive(config["mix"], name + "_workers") : positive(section, "workers");
    if (open) {
        load.rate = positive(section, online ? "transactions_per_second" : "jobs_per_minute");
        load.capacity = positive(section, "queue_capacity");
    }
    if (!online) {
        load.range_days = positive(section, "range_days");
        load.batch_days = positive(section, "batch_days");
    }

    for (const auto &item : section["tasks"]) {
        const auto key = item.first.as<std::string>();             // 配置的业务名
        const int percent = item.second.as<int>();                 // 业务占比
        // 同时核对业务名和所属组，防止把报表配置成在线事务。
        const auto task = std::find_if(std::begin(tasks), std::end(tasks), [&](const Task &t) {
            return t.business_type == type && key == t.name;
        });
        if (task == std::end(tasks))
            throw std::runtime_error(name + " 未定义业务 " + key);
        if (percent <= 0 || percent > 100)
            throw std::runtime_error(key + " 的比例必须在 1 到 100 之间");
        load.tasks.insert(load.tasks.end(), percent, task);
    }
    if (load.tasks.size() != 100)
        throw std::runtime_error(name + " 的业务占比之和必须为 100");
    return load;
}

// 解析负载模式，预热和正式运行期间连续提交任务。
static Plan read_plan(const YAML::Node &config) {
    const auto runner = config["runner"];                           // 公共运行参数
    const auto mode = runner["workload_mode"].as<std::string>();    // OLTP、OLAP 或 MIX
    const auto arrival = runner["arrival_mode"].as<std::string>();  // OPEN 或 CLOSED
    const auto warmup = runner["warmup_seconds"].as<int>();         // 允许不预热
    if (arrival != "OPEN" && arrival != "CLOSED")
        throw std::runtime_error("arrival_mode 仅支持 OPEN 和 CLOSED");
    if (warmup < 0)
        throw std::runtime_error("warmup_seconds 不能为负数");

    Plan plan{};                                                    // 两组业务共用一份运行计划
    plan.open = arrival == "OPEN";
    plan.seed = runner["seed"].as<unsigned>();
    plan.seconds = warmup + positive(runner, "duration_seconds");
    if (mode == "OLTP" || mode == "MIX")
        plan.loads.push_back(read_load(config, MYSQL_OLTP, mode == "MIX", plan.open));
    if (mode == "OLAP" || mode == "MIX")
        plan.loads.push_back(read_load(config, MYSQL_OLAP, mode == "MIX", plan.open));
    if (plan.loads.empty())
        throw std::runtime_error("workload_mode 仅支持 OLTP、OLAP 和 MIX");
    return plan;
}

// 命令行可指定一份独立配置，默认使用项目根目录下的负载配置。
int main(int argc, char **argv) {
    try {
        const char *path = argc > 1 ? argv[1] : "config/mysql_workload.yaml";  // 配置路径
        const auto config = YAML::LoadFile(path);                              // 连接与负载参数
        return run_workload(config["mysql"], read_plan(config)) ? 0 : 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
