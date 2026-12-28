#include "runner.h"
#include "mysql_client.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>

using Clock = std::chrono::steady_clock;
using Ns = std::chrono::nanoseconds;

// 提交时一次传入任务编号、业务类型和接收结果。
WORKLOAD_PROBE void work_submit(uint64_t work_id, uint32_t business_type,
                                uint32_t task_type, uint32_t accepted) {
    asm volatile("nop # work_submit" : : "r"(work_id), "r"(business_type),
                 "r"(task_type), "r"(accepted) : "memory");
}

// 工作线程即将执行已提交的任务。
WORKLOAD_PROBE void work_begin(uint64_t work_id) {
    asm volatile("nop # work_begin" : : "r"(work_id) : "memory");
}

// 业务结束接口。最后一个请求序号就是本项业务发起的请求数。
WORKLOAD_PROBE void work_end(uint64_t work_id, uint32_t success, uint32_t request_count) {
    asm volatile("nop # work_end" : : "r"(work_id), "r"(success), "r"(request_count) : "memory");
}

namespace {

// 近期订单提供两种查询的有效参数。
struct Order {
    uint64_t id;                               // 订单编号
    uint64_t customer;                         // 所属客户
};

// 同组线程共用业务顺序和候选数据，每个线程独占一个连接。
struct Group {
    Load load;                                 // 当前组的任务比例和并发配置
    std::mt19937 random;                       // 两类业务使用独立的随机序列
    std::vector<Connection> clients;           // 启动时建立的持久连接
    std::vector<Order> orders;                 // 近期订单和对应客户
    std::vector<uint64_t> paid;                // 启动时打乱的已付款订单编号
    size_t next_paid = 0;                      // 下次修改配送时段时的取号位置
    unsigned first_day = 0;                    // 最早的历史订单日期
    unsigned last_start = 0;                   // 能覆盖全部统计天数的最晚起始日
    uint64_t issued = 0;                       // 生成下一个任务时使用的序号，从 0 开始
    std::mutex mutex;                          // OPEN 保护队列，CLOSED 保护任务生成
    std::condition_variable ready;             // 新任务到达或提交结束
    std::deque<Work> queue;                    // OPEN 模式下待执行的任务
    bool done = false;                         // 已停止向队列提交

    // 从同一配置复现同类业务的任务顺序。
    Group(const Load &spec, unsigned seed) : load(spec), random(seed + spec.type) {}
};

// 两组业务共用任务编号和负载生成时段。
struct Run {
    bool open;                                 // OPEN 定时提交，CLOSED 直接领取
    std::atomic<uint64_t> next_id{1};          // 下一项业务编号
    std::atomic<bool> failed{false};           // 执行出错后停止生成新任务
    Clock::time_point start{};                 // 两组开始产生负载的时刻
    Clock::time_point deadline{};              // 停止提交的时刻

    // 通知其他线程停止生成任务，只报告首次错误。
    void fail(const std::exception &error) {
        if (!failed.exchange(true))
            std::cerr << error.what() << '\n';
    }
};

// 在计时前读取真实可用的目标，避免在每次业务请求前额外查询参数。
void load_targets(Group &group) {
    auto *db = group.clients.front().get();                  // 复用本组第一条连接
    if (group.load.type == MYSQL_OLAP) {
        auto rows = query(db, "SELECT TO_DAYS(MIN(order_time)), TO_DAYS(MAX(order_time)) "
                              "FROM orders WHERE status = 3");  // 历史订单的起止日期
        const auto row = mysql_fetch_row(rows.get());        // 聚合查询只返回一行
        if (!row[0])
            throw std::runtime_error("没有可供统计的已完成订单");
        group.first_day = std::stoul(row[0]);
        const unsigned last_day = std::stoul(row[1]);        // 最晚的历史订单日期
        if (last_day - group.first_day + 1 < group.load.range_days)
            throw std::runtime_error("已完成订单的日期范围小于 range_days");
        group.last_start = last_day + 1 - group.load.range_days;
        return;
    }

    const auto &tasks = group.load.tasks;                    // 当前启用的在线事务
    const bool updates = std::any_of(tasks.begin(), tasks.end(), [](const Task *task) {
        return task->task_type == UPDATE_DELIVERY_SLOT;
    });
    auto rows = query(db, "SELECT order_id, customer_id, status FROM orders "
                          "WHERE status <> 3 ORDER BY order_id");  // 近期订单按编号读取
    while (auto row = mysql_fetch_row(rows.get())) {
        const auto id = std::stoull(row[0]);                 // 近期订单编号
        group.orders.push_back({id, std::stoull(row[1])});
        if (updates && row[2][0] == '1')
            group.paid.push_back(id);
    }
    if (group.orders.empty())
        throw std::runtime_error("没有可供在线业务访问的近期订单");
    if (updates && group.paid.empty())
        throw std::runtime_error("没有可修改配送时段的已付款订单");
    std::shuffle(group.paid.begin(), group.paid.end(), group.random);
}

// 修改配送时段时循环取号，两种查询从近期订单中随机选择客户或订单。
uint64_t select_oltp_target(Group &group, TaskType type) {
    if (type == UPDATE_DELIVERY_SLOT) {
        const auto id = group.paid[group.next_paid];         // 当前已付款订单编号
        group.next_paid = (group.next_paid + 1) % group.paid.size();
        return id;
    }
    const auto pos = std::uniform_int_distribution<size_t>(0, group.orders.size() - 1)(group.random);  // 随机下标
    const auto &order = group.orders[pos];                   // 本次查询使用的近期订单
    return type == QUERY_ORDER_STATUS ? order.customer : order.id;
}

// 每 100 项打乱一次比例表。任务一经生成，业务类型和具体参数随之确定。
Work make_work(Run &run, Group &group) {
    auto &load = group.load;                                      // 当前业务组的计划
    const auto index = group.issued++ % load.tasks.size();        // 当前比例表中的位置
    if (index == 0)
        std::shuffle(load.tasks.begin(), load.tasks.end(), group.random);
    const Task *task = load.tasks[index];                         // 本次生成的业务类型
    const uint64_t target = load.type == MYSQL_OLTP               // 客户、订单或报表起始日
        ? select_oltp_target(group, task->task_type)
        : std::uniform_int_distribution<unsigned>(group.first_day, group.last_start)(group.random);
    return {{run.next_id.fetch_add(1), 0, load.type}, task, target, load.range_days, load.batch_days};
}

// CLOSED 直接领取任务。OPEN 等待生成器提交，提交结束后继续处理队列中的任务。
bool take_work(Run &run, Group &group, Work &work) {
    std::unique_lock<std::mutex> lock(group.mutex);               // 多个工作线程按顺序领取
    if (!run.open) {
        if (Clock::now() >= run.deadline || run.failed)
            return false;
        work = make_work(run, group);
        lock.unlock();
        work_submit(work.tags.work_id, work.tags.business_type, work.task->task_type, true);
        return true;
    }
    group.ready.wait(lock, [&] { return group.done || !group.queue.empty(); });
    if (group.queue.empty())
        return false;
    work = group.queue.front();
    group.queue.pop_front();
    return true;
}

// 工作线程独占一条连接。业务成功和失败都经过结束接口。
void worker(Run &run, Group &group, MYSQL *db, std::shared_future<void> start) {
    mysql_thread_init();
    start.wait();
    Work work{};                                                  // 当前工作线程正在处理的业务
    try {
        while (take_work(run, group, work)) {
            work_begin(work.tags.work_id);
            try {
                work.task->execute(db, work);
            } catch (...) {
                work_end(work.tags.work_id, false, work.tags.request_id);
                throw;
            }
            work_end(work.tags.work_id, true, work.tags.request_id);
        }
    } catch (const std::exception &error) {
        run.fail(error);
    }
    mysql_thread_end();
}

// 根据任务序号计算绝对到达时间，避免逐次休眠产生累计误差。
int64_t next_arrival(const Group &group) {
    const int64_t period = group.load.type == MYSQL_OLTP ? 1000000000LL : 60000000000LL;  // 秒或分钟
    const auto rate = group.load.rate;                  // 每秒事务数或每分钟作业数
    return group.issued / rate * period + group.issued % rate * period / rate;
}

// 主线程按到达顺序提交两类任务。队列满时跳过该任务，继续下一次提交。
void submit(Run &run, std::deque<Group> &groups) {
    while (!run.failed) {
        auto &group = *std::min_element(groups.begin(), groups.end(), [](const Group &a, const Group &b) {
            return next_arrival(a) < next_arrival(b);
        });
        const auto planned = run.start + Ns(next_arrival(group));  // 本次计划提交时刻
        if (planned >= run.deadline) {
            std::this_thread::sleep_until(run.deadline);
            return;
        }
        std::this_thread::sleep_until(planned);
        if (run.failed)
            return;
        const auto work = make_work(run, group);                   // 被拒绝的任务也有独立编号
        std::unique_lock<std::mutex> lock(group.mutex);            // 先触发提交接口，再允许工作线程取走任务
        const bool accepted = group.queue.size() < group.load.capacity && Clock::now() < run.deadline;  // 入队结果
        work_submit(work.tags.work_id, work.tags.business_type, work.task->task_type, accepted);
        if (!accepted)
            continue;
        group.queue.push_back(work);
        lock.unlock();
        group.ready.notify_one();
    }
}

} // namespace

// 连接就绪后统一启动，停止提交时等待已接收的任务执行完毕。
bool run_workload(const YAML::Node &mysql, const Plan &plan) {
    Run run{plan.open};                                            // 两组业务共用的运行状态
    std::deque<Group> groups;                                      // 每类业务一个独立的队列和连接组
    for (const auto &load : plan.loads) {
        auto &group = groups.emplace_back(load, plan.seed);        // 本组独立使用随机序列
        for (unsigned i = 0; i < load.workers; ++i)
            group.clients.push_back(connect_mysql(mysql));
        load_targets(group);
    }

    std::promise<void> start;                                      // 所有线程共用同一个计时起点
    auto signal = start.get_future().share();                      // 同时唤醒两组工作线程
    std::vector<std::thread> threads;                              // 每个线程独占一条连接
    for (auto &group : groups)
        for (auto &db : group.clients)
            threads.emplace_back(worker, std::ref(run), std::ref(group), db.get(), signal);
    run.start = Clock::now();
    run.deadline = run.start + std::chrono::seconds(plan.seconds);
    start.set_value();

    if (plan.open) {
        try {
            submit(run, groups);
        } catch (const std::exception &error) {
            run.fail(error);
        }
        for (auto &group : groups) {
            std::lock_guard<std::mutex> lock(group.mutex);        // 和取任务的线程同步结束标记
            group.done = true;
            group.ready.notify_all();
        }
    }
    for (auto &thread : threads)
        thread.join();

    return !run.failed;
}
