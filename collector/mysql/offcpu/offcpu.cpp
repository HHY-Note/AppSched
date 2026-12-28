#include "../mysql_collector.h"
#include "offcpu.h"
#include "mysql_offcpu.skel.h"

#include <set>

namespace collector {

// 跟踪已经被实际输出的栈编号。
struct SleepOutput {
    FILE *file;              // 阻塞明细
    std::set<int> stacks;    // 结束时一次性解析的栈
};

// 一次阻塞对应一条事件，保留所属请求和两端时间。
static int write_sleep(void *data, void *row, size_t) {
    auto &out = *static_cast<SleepOutput *>(data);          // 当前实验
    const auto &e = *static_cast<sleep_event *>(row);       // 一段阻塞
    write_key(out.file, e.key);
    std::fprintf(out.file, ",\"begin_ns\":%llu,\"end_ns\":%llu,\"blocked_ns\":%llu,"
                 "\"user_stack\":%d,\"kernel_stack\":%d}\n", e.begin_ns, e.end_ns, e.end_ns - e.begin_ns,
                 e.user_stack, e.kernel_stack);
    for (int id : {e.user_stack, e.kernel_stack})
        if (id >= 0)
            out.stacks.insert(id);
    return 0;
}

// 仅导出明细实际引用的地址序列，避免重复写入整条调用链。
static void write_stacks(int fd, FILE *file, const std::set<int> &ids) {
    for (int id : ids) {
        stack_trace trace{};    // 当前栈的地址序列
        check(bpf_map_lookup_elem(fd, &id, &trace), "读取调用栈");
        std::fprintf(file, "{\"stack_id\":%d,\"ip\":[", id);
        for (unsigned i = 0; i < std::size(trace.ip) && trace.ip[i]; ++i)
            std::fprintf(file, "%s\"0x%llx\"", i ? "," : "", trace.ip[i]);
        std::fputs("]}\n", file);
    }
    flush_file(file, true);
}

// 保存本轮地址映射，供离线解析用户态和内核态调用栈。
static void snapshot(const fs::path &source, const fs::path &target) {
    std::ifstream input(source);     // 当前系统的地址映射
    std::ofstream output(target);    // 本轮实验快照
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << input.rdbuf();
    output.close();
}

// 栈采集单独启用，停止时先解除探针，再排空事件缓冲区。
void collect_offcpu(Server &server, const YAML::Node &config, Counts &counts) {
    auto bpf = server.open_probe<mysql_offcpu_bpf>("打开阻塞栈采集程序");    // 阻塞探针
    bpf->rodata->user_stack = config["user_stack"].as<bool>();
    bpf->rodata->kernel_stack = config["kernel_stack"].as<bool>();
    bpf->rodata->min_ns = config["min_blocked_us"].as<__u64>() * 1000;
    if (!bpf->rodata->user_stack && !bpf->rodata->kernel_stack)
        throw std::runtime_error("offcpu 至少需要选择一种调用栈");
    if (bpf->rodata->user_stack)
        snapshot("/proc/" + std::to_string(server.pid) + "/maps", server.run.directory / "mysqld.maps");
    if (bpf->rodata->kernel_stack)
        snapshot("/proc/kallsyms", server.run.directory / "kallsyms");
    check(mysql_offcpu_bpf__load(bpf.get()), "加载阻塞栈采集程序");
    auto file = server.run.open_file("offcpu.jsonl");      // 每次阻塞的时间与栈 ID
    auto stacks = server.run.open_file("stack.jsonl");     // 栈 ID 对应的地址
    SleepOutput out{file.get(), {}};                       // 本轮已引用的栈
    auto ring = events(bpf->maps.sleeps, write_sleep, &out);    // 已配对的阻塞事件
    check(mysql_offcpu_bpf__attach(bpf.get()), "挂载阻塞栈探针");
    server.consume({}, server.run.interval_ms, read_events(bpf.get(), ring, counts));
    flush_file(file.get(), true);
    write_stacks(bpf_map__fd(bpf->maps.stack_map), stacks.get(), out.stacks);
    counts.records += out.stacks.size();
    counts.failures = bpf->bss->insert_failures;
    counts.dropped = bpf->bss->dropped;
    counts.stack_errors = bpf->bss->stack_errors;
    scan_map<__u32, sleep_event>(bpf_map__fd(bpf->maps.offcpu_map),
                                [&](auto, const auto &) { ++counts.unfinished; });
}
} // namespace collector
