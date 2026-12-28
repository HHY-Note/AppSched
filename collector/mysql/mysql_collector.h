#pragma once

#include "collector/output.h"
#include "request/request.h"

#include <bpf/libbpf.h>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace collector {

// 所有请求模块共享同一批只读记录。两个数组的下标一一对应。
struct Batch {
    std::vector<request_key> keys;      // 已完成的请求键
    std::vector<request_stats> rows;    // 起止时间与分类
    bool last = false;                  // 停止前的最后一轮
};

// 每个工作线程只写自己的计数，退出后由主线程汇总。
struct Counts {
    __u64 records = 0;         // 本模块写入各 JSONL 文件的总行数
    __u64 failures = 0;        // Map 写入失败
    __u64 dropped = 0;         // 事件缓冲区空间不足
    __u64 stack_errors = 0;    // 调用栈采集失败
    __u64 unfinished = 0;      // 停止时仍未结束的记录
};

// 由采集器创建的共享表，其他进程只复用描述符。
struct PinnedMap {
    fs::path path;        // 固定路径
    int fd;               // 持有至最后一批处理完毕
    bool keep = false;    // 请求导出失败时保留待写记录

    // 创建并固定供分类器或调度器复用的表。
    PinnedMap(const fs::path &path, const char *name, bpf_map_type type, unsigned key, unsigned value, unsigned count);
    // 解除本进程创建的固定路径。
    ~PinnedMap();
};

using Flush = std::function<void(const Batch &)>;    // 按本批结束的请求键导出
using Sample = std::function<void(bool)>;            // 按周期采样，参数标明是否为最后一次

// 一个实例共用的采集环境及批次通知。各模块自行持有探针、Map 和文件。
struct Server {
    Experiment &run;                           // 实验目录和批次间隔
    const YAML::Node mysql;                    // 目标实例配置
    const unsigned pid;                        // mysqld 进程号
    const fs::path directory;                  // 分类器共享目录
    int context = -1;                          // 分类器提供的 context_map
    std::unique_ptr<PinnedMap> request_map;    // 主线程导出请求，CPU 探针读取命令起点
    Batch batch;                               // 工作线程完成前保持不变

    std::mutex mutex;                      // 保护批次交接
    std::condition_variable changed;       // 就绪、分发和完成通知
    unsigned ready = 0;                    // 已完成初始化的模块数
    unsigned readers = 0;                  // 需要按请求键导出的模块数
    unsigned generation = 0;               // 当前批次编号
    unsigned pending = 0;                  // 尚未完成本批处理的模块数
    std::exception_ptr failure;            // 首个需要终止实验的错误

    // 读入实例号和共享路径。
    Server(Experiment &run, const YAML::Node &mysql);
    // 在模块自己的线程中处理批次，可同时按独立周期取样。
    void consume(Flush flush, unsigned interval_ms = 0, Sample sample = {});

    // 打开逐请求探针并绑定共享的关联表，模块自行设置采集选项和挂载点。
    template <typename T>
    auto open_probe(const char *name) const {
        std::unique_ptr<T, decltype(&T::destroy)> bpf(T::open(), T::destroy);    // 本模块的 BPF 对象
        if (!bpf)
            throw std::system_error(errno, std::generic_category(), name);
        check(bpf_map__reuse_fd(bpf->maps.context_map, context), "复用 context_map");
        return bpf;
    }
};

// 统一写入请求标识，调用方继续写入本模块字段。
void write_key(FILE *file, const request_key &key);

// 返回与 eBPF bpf_ktime_get_ns 对应的本机单调时间。
__u64 now_ns();

using Link = std::unique_ptr<bpf_link, decltype(&bpf_link__destroy)>;    // 模块持有的探针连接

// 挂载指定的 MySQL 用户态入口或返回探针。
Link probe(bpf_program *program, const Server &server, const char *symbol, bool returning, __u64 cookie = 0);

using Ring = std::unique_ptr<ring_buffer, decltype(&ring_buffer__free)>;    // 内核事件缓冲区

// 为当前线程创建事件读取器。
Ring events(bpf_map *map, ring_buffer_sample_fn callback, void *data);

// 各模块按导出间隔读取事件。退出时先解除探针，再读完缓冲区中剩余的事件。
template <typename T>
Sample read_events(T *bpf, const Ring &ring, Counts &counts) {
    if (!ring)
        return {};
    return [bpf, buffer = ring.get(), &counts](bool last) {
        if (last)
            T::detach(bpf);
        const int n = ring_buffer__consume(buffer);    // 本次读取的事件数
        check(n, "读取采集事件");
        counts.records += n;
    };
}

// 按已结束的请求导出统计。只有 CPU 模块为未发生切换的请求补齐运行时间。
template <typename Value, typename Write>
void export_rows(int fd, FILE *file, const Batch &batch, Counts &counts, Write write, bool include_empty = false) {
    std::vector<request_key> done;      // 只回收实际存在的键
    unsigned rows = 0;                  // 本次输出数量
    for (size_t i = 0; i < batch.keys.size(); ++i) {
        const auto &key = batch.keys[i];                         // 请求唯一标识
        Value value{};                                           // 当前请求的模块统计
        const int rc = bpf_map_lookup_elem(fd, &key, &value);    // 该请求可能没有发生此类事件
        if (rc == -ENOENT) {
            if (!include_empty)
                continue;
        } else {
            check(rc, "读取模块统计");
            done.push_back(key);
        }
        write_key(file, key);
        write(value, batch.rows[i], rc == 0);
        std::fputs("}\n", file);
        ++rows;
    }
    if (rows || batch.last) {
        flush_file(file, batch.last);
        erase_records(fd, done);
        counts.records += rows;
    }
}

// 各个入口均运行在自己的线程里。
using Module = void (*)(Server &, const YAML::Node &, Counts &);
// 统计请求的运行、就绪等待、阻塞和换核。
void collect_cpu(Server &, const YAML::Node &, Counts &);
// 统计 InnoDB 数据锁等待，按需查询锁依赖。
void collect_lock(Server &, const YAML::Node &, Counts &);
// 分别记录请求线程的普通文件操作和整机块设备事件。
void collect_io(Server &, const YAML::Node &, Counts &);
// 统计选中的 MySQL 内部函数耗时。
void collect_stages(Server &, const YAML::Node &, Counts &);
// 按阻塞区间输出调用栈。
void collect_offcpu(Server &, const YAML::Node &, Counts &);
// 定期读取后台线程和 InnoDB 实例状态。
void collect_background(Server &, const YAML::Node &, Counts &);
// 读取调度器的逐 CPU 统计和逐请求调度动作。
void collect_scheduler(Server &, const YAML::Node &, Counts &);

// 仅等待逐请求模块导出成功，再回收请求表中的对应记录。
void collect_requests(Server &server, Counts &counts);

} // namespace collector
