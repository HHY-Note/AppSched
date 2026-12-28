#pragma once

#include <bpf/bpf.h>
#include <yaml-cpp/yaml.h>
#include <poll.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <system_error>
#include <vector>

namespace collector {
namespace fs = std::filesystem;
using File = std::unique_ptr<FILE, int (*)(FILE *)>;    // 结果文件随采集器关闭

inline std::atomic_bool stopping{false};    // 收到停止信号后进行最后一次导出

// 信号处理函数只修改标记，文件和 Map 操作均由主循环完成。
inline void stop(int) {
    stopping = true;
}

// libbpf 接口以负错误码报告失败。
inline void check(int rc, const char *operation) {
    if (rc < 0)
        throw std::system_error(-rc, std::generic_category(), operation);
}

// 每轮实验在两端使用相同编号，不同后缀区分采集对象。
struct Experiment {
    std::string id;           // 手动传入的编号，或配置名称加本地时间
    fs::path directory;       // 本端的结果目录
    int interval_ms;          // 两轮导出之间的等待时间

    // 在新目录中写入结果，避免同名实验覆盖已有文件。
    Experiment(const YAML::Node &config, const char *side, const char *run_id) {
        interval_ms = config["flush_interval_ms"].as<int>();
        if (interval_ms <= 0)
            throw std::runtime_error("flush_interval_ms 必须大于 0");

        if (run_id) {
            id = run_id;
        } else {
            const auto now = std::time(nullptr);    // 只用于目录命名
            std::ostringstream name;                // 实验名和启动时间
            name << config["name"].as<std::string>() << std::put_time(std::localtime(&now), "_%Y%m%d_%H%M%S");
            id = name.str();
        }
        if (id.find_first_of("/\r\n\t") != std::string::npos)
            throw std::runtime_error("实验编号不能包含路径分隔符或换行、制表符");
        directory = fs::path(config["output_dir"].as<std::string>()) / (id + "_" + side);
        if (!fs::create_directories(directory))
            throw std::runtime_error("结果目录已存在 " + directory.string());

        std::signal(SIGINT, stop);
        std::signal(SIGTERM, stop);
    }

    // 只为启用的采集项创建数据文件。
    File open_file(const char *name) const {
        const auto path = directory / name;                       // 本项采集的输出路径
        File file(std::fopen(path.c_str(), "w"), std::fclose);    // 本项采集的文件句柄
        if (!file)
            throw std::system_error(errno, std::generic_category(), path.string());
        return file;
    }

    // 返回元数据文件流，两端各自补充启用的采集项。
    std::ofstream metadata(const char *side, __u64 failures, unsigned unfinished) const {
        std::ofstream out;    // 本次运行的配置和采集质量
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(directory / "metadata.json");
        out << std::boolalpha << "{\n  \"experiment\": " << std::quoted(id)
            << ",\n  \"collector\": " << std::quoted(side)
            << ",\n  \"map_insert_failures\": " << failures
            << ",\n  \"unfinished_records\": " << unfinished;
        return out;
    }

    // 等待下次批量导出，停止信号可以提前唤醒。
    bool wait() const {
        if (!stopping)
            poll(nullptr, 0, interval_ms);
        return !stopping;
    }
};

// 每批确认写入内核后再删表，最后一批将整个文件同步到存储设备。
inline void flush_file(FILE *file, bool last) {
    if (std::ferror(file) || std::fflush(file) || (last && fdatasync(fileno(file))))
        throw std::system_error(errno ? errno : EIO, std::generic_category(), "写入采集结果");
}

// 每张表只删除本轮成功输出的记录。
template <typename Key>
void erase_records(int fd, const std::vector<Key> &keys) {
    if (keys.empty())
        return;
    __u32 count = keys.size();    // 内核实际删除的键数
    check(bpf_map_delete_batch(fd, keys.data(), &count, nullptr), "删除已导出记录");
}

// 按批读取哈希表，扫描期间不删除记录。
template <typename Key, typename Value, typename Visit>
void scan_map(int fd, Visit visit) {
    std::array<Key, 256> keys;         // 本批键
    std::array<Value, 256> values;     // 本批值
    __u32 cursor = 0;                  // 下一批起点
    void *start = nullptr;            // 首批从表头开始
    for (;;) {
        __u32 count = keys.size();    // 返回的记录数
        const int rc = bpf_map_lookup_batch(fd, start, &cursor, keys.data(), values.data(), &count, nullptr);
        if (rc != -ENOENT)
            check(rc, "读取采集记录");
        for (__u32 i = 0; i < count; ++i)
            visit(keys[i], values[i]);
        if (rc == -ENOENT)
            break;
        start = &cursor;
    }
}

// 客户端只输出终态记录，返回本轮仍在执行的记录数。
template <typename Key, typename Value, typename Write>
unsigned export_completed(int fd, FILE *file, Write write_record, bool last) {
    std::vector<Key> completed;    // 本轮已写入的键
    unsigned unfinished = 0;       // 尚未结束的任务或请求
    scan_map<Key, Value>(fd, [&](const Key &key, const Value &value) {
        if (write_record(file, key, value))
            completed.push_back(key);
        else
            ++unfinished;
    });
    if (last || !completed.empty()) {
        flush_file(file, last);
        erase_records(fd, completed);
    }
    return unfinished;
}
} // namespace collector
