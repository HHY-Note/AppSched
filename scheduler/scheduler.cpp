// SPDX-License-Identifier: GPL-2.0
#include "scheduler.h"
#include "sched_main.skel.h"

#include <bpf/bpf.h>
#include <yaml-cpp/yaml.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace {

// 将 libbpf 的负错误码转换为包含操作名称的异常。
void check(int rc, const char *operation) {
    if (rc < 0)
        throw std::system_error(-rc, std::generic_category(), operation);
}

// 从目标分类器的配置定位共享表，调度器不读取业务规则。
fs::path thread_map_path(const fs::path &directory, const YAML::Node &classifier) {
    const auto file = directory / classifier["config"].as<std::string>();                // 分类配置
    const auto target = YAML::LoadFile(file)[classifier["module"].as<std::string>()];    // 实例配置段
    const auto pid_file = target["pid_file"].as<std::string>();                          // 实例 PID 文件
    __u32 pid;                                                                           // 目标进程号
    if (!(std::ifstream(pid_file) >> pid) || !pid)
        throw std::runtime_error("无法读取目标进程号 " + pid_file);
    return fs::path(target["bpffs_root"].as<std::string>()) / ("appsched-" + std::to_string(pid)) / "thread_map";
}

// 读取固定路径对应的 Map ID。仅在加载前传入 map 并绑定已有的线程表。
__u32 thread_map_id(const fs::path &path, bpf_map *map = nullptr) {
    int fd = bpf_obj_get(path.c_str());    // 分类器固定的表
    check(fd, path.c_str());
    bpf_map_info info{};                                  // 表的内核标识及数据布局
    __u32 size = sizeof(info);                            // libbpf 输入输出长度
    int rc = bpf_map_get_info_by_fd(fd, &info, &size);    // 固定路径可能在两次检查之间更换
    if (!rc && map)
        rc = bpf_map__reuse_fd(map, fd);
    close(fd);
    check(rc, "读取或绑定 thread_map");
    if (info.type != BPF_MAP_TYPE_HASH || info.key_size != sizeof(__u32) ||
        info.value_size != sizeof(appsched_thread_info))
        throw std::runtime_error("thread_map 的键值布局与 common/task.h 不一致");
    return info.id;
}

// 采集器提前创建可选的统计表。未启动采集器时沿用调度器自己的基础计数。
void bind_stats(sched_main_bpf &bpf, const fs::path &directory) {
    const auto bind = [](bpf_map *map, const fs::path &path) {
        const int fd = bpf_obj_get(path.c_str());    // 采集器或分类器固定的表
        check(fd, path.c_str());
        const int rc = bpf_map__reuse_fd(map, fd);   // libbpf 保留引用
        close(fd);
        check(rc, "绑定统计表");
    };
    const auto stats = directory.string() + "-stats";             // 按 CPU 聚合
    const auto requests = directory.string() + "-decisions";      // 可选的请求关联
    bpf.rodata->collect_stats = fs::exists(stats);
    bpf.rodata->collect_sql = bpf.rodata->collect_stats && fs::exists(requests);
    if (bpf.rodata->collect_stats)
        bind(bpf.maps.sched_stats, stats);
    if (bpf.rodata->collect_sql) {
        bind(bpf.maps.sched_requests, requests);
        bind(bpf.maps.context_map, directory / "context_map");
    } else {
        bpf_map__set_autocreate(bpf.maps.sched_requests, false);
        bpf_map__set_autocreate(bpf.maps.context_map, false);
    }
}

// x86 虚拟机可能不提供缓存编号或相对算力。
__u32 cpu_property(const fs::path &path, __u32 fallback) {
    __u32 value;    // sysfs 单个无符号属性
    return std::ifstream(path) >> value ? value : fallback;
}

// 一次读取 CPU 拓扑并将算力归一化到 1024，运行中无需访问 sysfs。
void init_cpus(int fd, __u32 count) {
    std::vector<cpu_ctx> cpus(count);    // 由内核接管前的 CPU 初始状态
    __u32 max_capacity = 1;              // 最大算力
    for (__u32 id = 0; id < count; ++id) {
        auto &cpu = cpus[id];                                                                   // 当前 CPU
        const auto dir = fs::path("/sys/devices/system/cpu") / ("cpu" + std::to_string(id));    // 拓扑目录
        cpu.running_source = SOURCE_NR;
        cpu.capacity = cpu_property(dir / "cpu_capacity", 1024);
        cpu.llc = cpu_property(dir / "cache/index3/id", id);
        max_capacity = std::max(max_capacity, cpu.capacity);
        std::error_code ec;    // 暂时离线的 CPU 可能没有拓扑目录
        for (const auto &item : fs::directory_iterator(dir, ec)) {
            const auto name = item.path().filename().string();    // node0、node1 等
            if (name.rfind("node", 0) == 0)
                cpu.node = std::stoul(name.substr(4));
        }
    }
    for (__u32 id = 0; id < count; ++id) {
        auto &cpu = cpus[id];    // 归一化后的 CPU 状态
        cpu.capacity = std::max(1U, cpu.capacity * 1024 / max_capacity);
        check(bpf_map_update_elem(fd, &id, &cpu, BPF_ANY), "初始化 cpu_ctxs");
    }
}

// 等待停止信号。周期检查内核退出原因与固定路径，避免分类器重启后一直使用旧表。
void wait_for_exit(const sched_main_bpf &bpf, const sigset_t &mask, const fs::path &path, __u32 map_id) {
    const timespec interval{1, 0};    // 退出检查周期，不参与调度决策
    while (sigtimedwait(&mask, nullptr, &interval) < 0) {
        if (errno != EAGAIN && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "等待停止信号");
        if (bpf.bss->exit_reason[0])
            throw std::runtime_error(std::string(bpf.bss->exit_reason) + " " + bpf.bss->exit_message);
        if (thread_map_id(path) != map_id)
            throw std::runtime_error("分类器已替换 thread_map，请重新启动调度器");
    }
}

// 卸载后合计每 CPU 统计，保留三种业务来源和未登记线程的区别。
void print_stats(int fd, int count) {
    const __u32 key = 0;                        // 每 CPU 统计表只有一行
    std::vector<sched_stats> per_cpu(count);    // libbpf 按可能的 CPU 个数返回
    check(bpf_map_lookup_elem(fd, &key, per_cpu.data()), "读取调度统计");
    sched_stats total{};    // 本次调度器运行期间的累计值
    for (const auto &cpu : per_cpu) {
        for (int i = 0; i < SOURCE_NR; ++i) {
            total.source[i].runtime_ns += cpu.source[i].runtime_ns;
            total.source[i].ready_ns += cpu.source[i].ready_ns;
            total.source[i].runs += cpu.source[i].runs;
        }
        total.direct += cpu.direct;
        total.preempts += cpu.preempts;
        total.grows += cpu.grows;
        total.steals += cpu.steals;
        total.migrations += cpu.migrations;
    }

    constexpr const char *names[] = {"DEFAULT", "LATENCY", "THROUGHPUT", "OTHER"};    // 来源顺序
    for (int i = 0; i < SOURCE_NR; ++i) {
        const auto &s = total.source[i];    // 当前来源
        std::cout << names[i] << " runtime_ns=" << s.runtime_ns << " ready_ns=" << s.ready_ns
                  << " runs=" << s.runs << '\n';
    }
    std::cout << "direct=" << total.direct << " preempts=" << total.preempts << " grows=" << total.grows
              << " steals=" << total.steals << " migrations=" << total.migrations << '\n';
}

}    // namespace

// 卸载后逐核核对实际运行、共同竞争、边界不确定的服务量。
static void print_service(int fd, int count) {
    for (int id = 0; id < count; ++id) {
        cpu_ctx cpu{};    // 挂载已结束，读取最后一次完整结算
        check(bpf_map_lookup_elem(fd, &id, &cpu), "读取竞争服务");
        const auto &s = cpu.service;    // 先输出差额，再按 LATENCY 和 BATCH 输出运行、竞争、未确认和选择次数
        std::cout << "service " << id << ' ' << s.excess;
        for (int i = 0; i < CLASS_NR; ++i)
            std::cout << ' ' << s.served[i] << ' ' << s.contested[i] << ' ' << s.uncertain[i] << ' ' << s.choices[i];
        std::cout << '\n';
    }
}

// 加载固定策略，挂载 struct_ops。链接释放后恢复内核默认调度。
int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "用法: scheduler <调度配置文件>\n";
        return 1;
    }
    try {
        const fs::path file = argv[1];                                                  // 调度配置文件
        const auto config = YAML::LoadFile(file);                                       // 本次实验参数
        const auto policy = read_policy(config);                                        // 固定策略
        const auto path = thread_map_path(file.parent_path(), config["classifier"]);    // 实例线程表
        const int count = libbpf_num_possible_cpus();                                   // 包括离线 CPU
        check(count, "读取 CPU 数量");

        sigset_t mask;    // 在挂载前阻塞信号，统一由等待函数接收
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        sigprocmask(SIG_BLOCK, &mask, nullptr);

        std::unique_ptr<sched_main_bpf, decltype(&sched_main_bpf__destroy)> bpf(
            sched_main_bpf__open(), sched_main_bpf__destroy);    // BPF 程序和 Map 的所有者
        if (!bpf)
            throw std::system_error(errno, std::generic_category(), "打开调度程序");
        const auto map_id = thread_map_id(path, bpf->maps.thread_map);    // 分类器创建的表
        bpf->rodata->cpu_count = count;
        apply_policy(*bpf, policy);
        bind_stats(*bpf, path.parent_path());
        check(bpf_map__set_max_entries(bpf->maps.cpu_ctxs, count), "设置 CPU 状态表大小");
        check(sched_main_bpf__load(bpf.get()), "加载 sched_ext 程序");
        init_cpus(bpf_map__fd(bpf->maps.cpu_ctxs), count);

        std::unique_ptr<bpf_link, decltype(&bpf_link__destroy)> link(
            bpf_map__attach_struct_ops(bpf->maps.appsched), bpf_link__destroy);    // 全量接管期间持有
        if (!link)
            throw std::system_error(errno, std::generic_category(), "挂载 appsched");
        std::cout << "appsched 已启用，CPU 数量 " << count << "，thread_map ID " << map_id << std::endl;
        wait_for_exit(*bpf, mask, path, map_id);
        link.reset();
        print_stats(bpf_map__fd(bpf->maps.sched_stats), count);
        if (policy.latency_share)
            print_service(bpf_map__fd(bpf->maps.cpu_ctxs), count);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
