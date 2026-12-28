#include "mysql_collector.h"

#include <mysql.h>
#include <chrono>
#include <map>

namespace collector {

// 创建者独占固定路径，不覆盖其他实验的表。
PinnedMap::PinnedMap(const fs::path &location, const char *name, bpf_map_type type,
                     unsigned key, unsigned value, unsigned count) : path(location) {
    fd = bpf_map_create(type, name, key, value, count, nullptr);
    check(fd, name);
    const int rc = bpf_obj_pin(fd, path.c_str());    // 固定后其他进程才能绑定
    if (rc < 0) {
        close(fd);
        check(rc, path.c_str());
    }
}

// 启动中断或正常停止时解除固定，导出失败的请求表留给用户核对。
PinnedMap::~PinnedMap() {
    if (keep)
        std::cerr << "已保留共享表 " << path << '\n';
    else
        unlink(path.c_str());
    close(fd);
}

// 取得当前 MySQL 实例的进程号。
static unsigned mysql_pid(const YAML::Node &mysql) {
    unsigned pid;    // mysqld 的 PID
    if (!(std::ifstream(mysql["pid_file"].as<std::string>()) >> pid) || !pid)
        throw std::runtime_error("无法读取 MySQL 进程号");
    return pid;
}

// 采集器和分类器从同一个实例配置取得路径。
Server::Server(Experiment &run, const YAML::Node &mysql)
    : run(run), mysql(mysql), pid(mysql_pid(mysql)),
      directory(fs::path(mysql["bpffs_root"].as<std::string>()) / ("appsched-" + std::to_string(pid))) {}

// 只有按请求键导出的模块参与批次确认，周期采样在本模块确认后执行。
void Server::consume(Flush flush, unsigned interval_ms, Sample sample) {
    using Clock = std::chrono::steady_clock;
    if (sample && !interval_ms)
        throw std::runtime_error("采样间隔 interval_ms 必须大于 0");
    const auto interval = std::chrono::milliseconds(interval_ms);               // 本模块采样间隔
    auto next = sample ? Clock::now() + interval : Clock::time_point::max();    // 下次采样

    std::unique_lock lock(mutex);    // 只在批次交接时持锁
    unsigned seen = 0;               // 已处理的批次编号
    if (flush)
        ++readers;
    ++ready;
    changed.notify_all();
    for (;;) {
        changed.wait_until(lock, next, [&] { return failure || batch.last || (flush && seen != generation); });
        if (failure)
            return;
        const bool last = batch.last;    // 退出时补采最后一个区间
        if (flush && seen != generation) {
            seen = generation;
            lock.unlock();
            flush(batch);
            lock.lock();
            if (!--pending)
                changed.notify_all();
        }
        if (sample && (last || Clock::now() >= next)) {
            lock.unlock();
            sample(last);
            next = Clock::now() + interval;
            lock.lock();
        }
        if (last)
            return;
    }
}

// 每条请求统计都以完整请求键开头。
void write_key(FILE *file, const request_key &key) {
    std::fprintf(file, "{\"work_id\":%llu,\"request_id\":%u,\"tid\":%u", key.work_id, key.request_id, key.tid);
}

// 周期统计与 eBPF 事件使用同一台机器的单调时钟。
__u64 now_ns() {
    timespec now{};    // 单调时间
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000000ULL + now.tv_nsec;
}

// 只挂载目标 mysqld 可执行文件，探针按 PID 或 context_map 筛选请求。
Link probe(bpf_program *program, const Server &server, const char *symbol, bool returning, __u64 cookie) {
    bpf_uprobe_opts opts{};    // MySQL 函数及入口、返回设置
    opts.sz = sizeof(opts);
    opts.func_name = symbol;
    opts.retprobe = returning;
    opts.bpf_cookie = cookie;
    const auto exe = server.mysql["mysqld_path"].as<std::string>();    // MySQL 8.4 二进制文件
    Link link(bpf_program__attach_uprobe_opts(program, -1, exe.c_str(), 0, &opts), bpf_link__destroy);
    if (!link)
        throw std::system_error(errno, std::generic_category(), symbol);
    return link;
}

// 每个事件缓冲区只由所属模块读取。
Ring events(bpf_map *map, ring_buffer_sample_fn callback, void *data) {
    Ring ring(ring_buffer__new(bpf_map__fd(map), callback, data, nullptr), ring_buffer__free);    // 单个模块的读取器
    if (!ring)
        throw std::system_error(errno, std::generic_category(), "创建事件读取器");
    return ring;
}

// 唤醒所有工作线程，主线程回收它们后统一报告错误。
static void fail(Server &server) {
    std::lock_guard lock(server.mutex);    // 保留第一个失败原因
    if (!server.failure)
        server.failure = std::current_exception();
    server.changed.notify_all();
}

// 只启动启用的模块。主线程兼任请求采集线程。
static void collect(const fs::path &path, const char *run_id) {
    const auto config = YAML::LoadFile(path);             // 实验及两端配置
    const auto options = config["mysql"];                 // 服务端模块开关
    // 读取指定模块的开关。
    const auto enabled = [&](const char *name) { return options[name]["enabled"].as<bool>(); };
    const bool requests = enabled("request");             // 是否创建请求表
    const bool io = enabled("block");                     // 文件及设备 I/O
    if (!requests && (enabled("cpu") || enabled("lock") || enabled("offcpu") || enabled("userspace") ||
                      (io && options["block"]["collect_file"].as<bool>())))
        throw std::runtime_error("按请求采集需要开启 mysql.request.enabled");
    if (!requests && !io && !enabled("background") && !enabled("scheduler"))
        return;

    // 服务端与分类器使用同一份 MySQL 实例配置。
    const auto file = path.parent_path() / options["classifier_config"].as<std::string>();
    Experiment run(config["experiment"], "mysql", run_id);    // 本轮服务端输出目录
    Server server(run, YAML::LoadFile(file)["mysql"]);        // 各模块共享的实例信息
    int errors = -1;                                          // 分类器的失败计数
    if (requests) {
        if (fs::exists(server.directory / "thread_map"))
            throw std::runtime_error("请先启动 mysql_collector，再启动线程分类器");
        server.request_map = std::make_unique<PinnedMap>(server.directory.string() + "-requests", "request_map",
            BPF_MAP_TYPE_HASH, sizeof(request_key), sizeof(request_stats), REQUEST_CAPACITY);
        std::cout << "request_map 已固定，等待分类器 " << server.request_map->path << std::endl;
        while (!fs::exists(server.directory / "thread_map"))
            if (!run.wait())
                return;
        server.context = bpf_obj_get((server.directory / "context_map").c_str());
        check(server.context, "打开 context_map");
        errors = bpf_obj_get((server.directory / "request_errors").c_str());
        check(errors, "打开 request_errors");
    }

    // 只有后台采样和锁依赖查询需要使用 MySQL 客户端库。
    const bool query = enabled("background") || (enabled("lock") && options["lock"]["collect_dependency"].as<bool>());
    if (query && mysql_library_init(0, nullptr, nullptr))
        throw std::runtime_error("无法初始化 MySQL 客户端库");

    const std::pair<const char *, Module> modules[] = {    // 配置名称与采集入口
        {"cpu", collect_cpu}, {"lock", collect_lock}, {"block", collect_io}, {"userspace", collect_stages},
        {"offcpu", collect_offcpu}, {"background", collect_background}, {"scheduler", collect_scheduler},
    };
    std::map<std::string, Counts> counts;    // 每个模块独占自己的计数
    std::vector<std::thread> threads;        // 只包含已启用的工作线程
    Counts basic;                            // 请求汇总
    try {
        for (auto [name, entry] : modules) {
            if (!enabled(name))
                continue;
            auto &stats = counts[name];    // std::map 中的引用不随后续插入失效
            threads.emplace_back([&, name, entry, node = options[name]] {
                pthread_setname_np(pthread_self(), name);
                try {
                    entry(server, node, stats);
                } catch (...) {
                    fail(server);
                }
            });
        }
        std::unique_lock lock(server.mutex);    // 所有探针挂好后才允许开始实验
        server.changed.wait(lock, [&] { return server.failure || server.ready == threads.size(); });
        if (server.failure)
            std::rethrow_exception(server.failure);
        lock.unlock();
        std::cout << "服务端采集已就绪，实验编号 " << run.id << "，目录 " << run.directory << std::endl;
        collect_requests(server, basic);
    } catch (...) {
        fail(server);
    }
    for (auto &thread : threads)
        thread.join();
    if (query)
        mysql_library_end();
    if (server.failure) {
        if (server.request_map && !server.batch.keys.empty())
            server.request_map->keep = true;
        std::rethrow_exception(server.failure);
    }

    if (requests) {
        const __u32 key = 0;    // 分类器的全局计数区只有一行
        check(bpf_map_lookup_elem(errors, &key, &basic.failures), "读取分类器写表失败次数");
        counts["request"] = basic;
        close(server.context);
        close(errors);
    }
    __u64 failed = 0;         // 各模块的 Map 写入失败总数
    unsigned unfinished = 0;  // 尚未结束的记录
    for (const auto &[name, stats] : counts) {
        failed += stats.failures;
        unfinished += stats.unfinished;
    }
    auto out = run.metadata("mysql", failed, unfinished);    // 只列出实际启用的模块
    out << ",\n  \"mysql_pid\": " << server.pid << ",\n  \"modules\": {";
    const char *separator = "\n";    // JSON 字段间分隔符
    for (const auto &[name, stats] : counts) {
        out << separator << "    \"" << name << "\": {\"records\":" << stats.records
            << ",\"map_insert_failures\":" << stats.failures << ",\"dropped_events\":" << stats.dropped
            << ",\"stack_errors\":" << stats.stack_errors << ",\"unfinished_records\":" << stats.unfinished << "}";
        separator = ",\n";
    }
    out << "\n  }\n}\n";
    out.close();
}
} // namespace collector

// 使用配置文件及可选的实验编号启动服务端采集。
int main(int argc, char **argv) {
    try {
        const char *path = argc > 1 ? argv[1] : "config/collector.yaml";    // 服务端配置文件
        collector::collect(path, argc > 2 ? argv[2] : nullptr);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
