#include "mysql_classifier.h"
#include "mysql.skel.h"

#include <yaml-cpp/yaml.h>
#include <bpf/bpf.h>
#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>

namespace {

// MySQL 8.4 的连接分配、认证和命令处理入口。
constexpr auto add_connection     = "_ZN29Per_thread_connection_handler14add_connectionEP12Channel_info";    // 分配连接
constexpr auto prepare_connection = "_Z22thd_prepare_connectionP3THD";                                       // 建立连接
constexpr auto dispatch_command   = "_Z16dispatch_commandP3THDPK8COM_DATA19enum_server_command";             // 处理命令

// 将 libbpf 返回的负错误码转换为带操作名称的异常。
void check(int rc, const char *operation) {
    if (rc < 0)
        throw std::system_error(-rc, std::generic_category(), operation);
}

// 读取目标实例的 PID，将分类规则转换为用户态和 eBPF 共用的整数数组。
mysql_config read_config(const YAML::Node &mysql) {
    mysql_config config{};                                        // 加载时写入的只读配置
    const auto pid_file = mysql["pid_file"].as<std::string>();    // mysqld 写入的 PID 文件
    std::ifstream input(pid_file);                                // 进程号输入流
    if (!(input >> config.pid) || !config.pid)
        throw std::runtime_error("无法读取 MySQL 进程号 " + pid_file);

    config.dedicated_connections = mysql["dedicated_connections"].as<bool>(false);
    const auto rules = mysql["rules"];    // 各业务和线程角色对应的调度类别
    constexpr const char *names[] = {     // 按业务类型和线程角色的规则编号排列
        "UNKNOWN", "OLTP", "OLAP", "ACCEPTOR", "CONNECTION", "REDO", "LOG", "FLUSH", "PURGE", "IO"
    };
    static_assert(std::size(names) == MYSQL_TYPE_COUNT);
    for (size_t i = 0; i < std::size(names); ++i) {
        const auto value = rules[names[i]].as<std::string>();    // 当前角色的配置值
        if (value == "LATENCY")
            config.classes[i] = TASK_LATENCY;
        else if (value == "THROUGHPUT")
            config.classes[i] = TASK_THROUGHPUT;
        else if (value == "DEFAULT")
            config.classes[i] = TASK_DEFAULT;
        else
            throw std::runtime_error("未知调度类别 " + value);
    }
    return config;
}

// 复用采集器的请求表。专用连接只做分类时，无需在每条命令返回时处理。
void configure_bpf(mysql_bpf &bpf, mysql_config &config, const std::string &directory) {
    const auto path = directory + "-requests";    // 采集器拥有的固定路径
    const int fd = bpf_obj_get(path.c_str());     // 已就绪的请求表
    if (fd >= 0) {
        const int rc = bpf_map__reuse_fd(bpf.maps.request_map, fd);    // 复用同一张表
        close(fd);
        check(rc, "绑定 request_map");
        config.track_requests = 1;
    } else {
        if (fd != -ENOENT)
            check(fd, "读取 request_map");
        for (auto *map : {bpf.maps.context_map, bpf.maps.request_map, bpf.maps.bss})
            check(bpf_map__set_autocreate(map, false), "关闭请求跟踪");
        if (config.dedicated_connections)
            check(bpf_program__set_autoload(bpf.progs.request_end, false), "关闭命令返回探针");
    }
    bpf.rodata->config = config;
}

// 仅固定分类器自己的表。最后发布 thread_map 表示初始化完成。
void pin_maps(mysql_bpf &bpf, const std::string &directory) {
    if (mkdir(directory.c_str(), 0700) < 0)
        throw std::system_error(errno, std::generic_category(), directory);
    try {
        if (bpf.rodata->config.track_requests) {
            check(bpf_map__pin(bpf.maps.bss, (directory + "/request_errors").c_str()), "固定请求错误计数");
            check(bpf_map__pin(bpf.maps.context_map, (directory + "/context_map").c_str()), "固定 context_map");
        }
        check(bpf_map__pin(bpf.maps.thread_map, (directory + "/thread_map").c_str()), "固定 thread_map");
    } catch (...) {
        unlink((directory + "/context_map").c_str());
        unlink((directory + "/request_errors").c_str());
        rmdir(directory.c_str());
        throw;
    }
}

// 挂载失败时报告具体的内核事件或 MySQL 函数。
bpf_link *checked_link(bpf_link *link, const char *name) {
    if (!link)
        throw std::system_error(errno, std::generic_category(), name);
    return link;
}

// 挂载 MySQL 函数探针。覆盖已有连接线程，eBPF 根据进程号筛选目标实例。
bpf_link *attach_uprobe(bpf_program *program, const char *exe, const char *symbol, bool returning) {
    bpf_uprobe_opts options{};    // libbpf 的用户态探针选项
    options.sz = sizeof(options);
    options.func_name = symbol;
    options.retprobe = returning;
    return checked_link(bpf_program__attach_uprobe_opts(program, -1, exe, 0, &options), symbol);
}

// 先监听线程生命周期，再挂载连接和命令探针。命令返回探针先于入口生效。
void attach_probes(mysql_bpf &bpf, const std::string &path) {
    const char *exe = path.c_str();    // mysqld 可执行文件路径
    auto &programs = bpf.progs;        // 已加载的 eBPF 程序
    auto &links = bpf.links;           // 随 BPF 对象一同释放的挂载句柄

    links.thread_exit   = checked_link(bpf_program__attach(programs.thread_exit), "sched_process_exit");
    links.rename_thread = checked_link(bpf_program__attach(programs.rename_thread), "task_rename");
    links.new_thread    = checked_link(bpf_program__attach(programs.new_thread), "sched_process_fork");

    links.accept_end       = attach_uprobe(programs.accept_end, exe, add_connection, true);
    links.accept_begin     = attach_uprobe(programs.accept_begin, exe, add_connection, false);
    links.connection_begin = attach_uprobe(programs.connection_begin, exe, prepare_connection, false);
    if (bpf_program__autoload(programs.request_end))
        links.request_end = attach_uprobe(programs.request_end, exe, dispatch_command, true);
    links.request_begin = attach_uprobe(programs.request_begin, exe, dispatch_command, false);
}

// 休眠等待 mysqld 退出或分类器收到停止信号，不轮询请求表。
int wait_for_exit(int target, int signals) {
    pollfd events[] = {{target, POLLIN, 0}, {signals, POLLIN, 0}};    // 进程退出和停止信号
    return poll(events, std::size(events), -1) < 0 ? -errno : 0;
}

} // namespace

// 加载 MySQL 分类器，登记已有线程，按配置向调度器和采集器共享业务表。
int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "用法: mysql_classifier <模块配置文件>\n";
        return 1;
    }

    try {
        const auto mysql = YAML::LoadFile(argv[1])["mysql"];    // MySQL 模块配置
        auto config = read_config(mysql);                       // 实例 PID 和分类规则
        sigset_t mask;                                          // 分类器停止信号
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        sigprocmask(SIG_BLOCK, &mask, nullptr);

        const int signals = signalfd(-1, &mask, SFD_CLOEXEC);    // 停止信号描述符
        if (signals < 0)
            throw std::system_error(errno, std::generic_category(), "signalfd");
        const int target = syscall(SYS_pidfd_open, config.pid, 0);    // 目标进程描述符
        if (target < 0)
            throw std::system_error(errno, std::generic_category(), "pidfd_open");

        // 退出时由 skeleton 统一解除探针挂载、释放 BPF 对象。
        std::unique_ptr<mysql_bpf, decltype(&mysql_bpf__destroy)> bpf(
            mysql_bpf__open(), mysql_bpf__destroy);    // MySQL 模块的 BPF 对象
        if (!bpf)
            throw std::system_error(errno, std::generic_category(), "打开 MySQL BPF 程序");
        const auto root = mysql["bpffs_root"].as<std::string>();                    // BPF 文件系统挂载点
        const auto directory = root + "/appsched-" + std::to_string(config.pid);    // 实例共享目录
        configure_bpf(*bpf, config, directory);
        check(mysql_bpf__load(bpf.get()), "加载 MySQL BPF 程序");
        attach_probes(*bpf, mysql["mysqld_path"].as<std::string>());
        register_existing_threads(bpf_map__fd(bpf->maps.thread_map), config, mysql["connection"]);

        pin_maps(*bpf, directory);
        std::cout << "MySQL 线程分类已就绪，Map 目录 " << directory << std::endl;

        const int rc = wait_for_exit(target, signals);    // 先清理共享表，再报告等待错误
        mysql_bpf__detach(bpf.get());
        unlink((directory + "/thread_map").c_str());
        if (config.track_requests) {
            unlink((directory + "/context_map").c_str());
            unlink((directory + "/request_errors").c_str());
        }
        if (rmdir(directory.c_str()) < 0)
            throw std::system_error(errno, std::generic_category(), directory);
        close(target);
        close(signals);
        check(rc, "poll");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
