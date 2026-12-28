#include "../mysql_collector.h"
#include "cpu.h"
#include "mysql_cpu.skel.h"

#include <algorithm>

namespace collector {

// 单独输出命令读取期间的首次等待，避免计入 SQL 执行时间。
static int write_wakeup(void *data, void *row, size_t) {
    auto *file = static_cast<FILE *>(data);                     // 首次唤醒明细
    const auto &e = *static_cast<command_wakeup *>(row);        // 已配对的唤醒与运行
    std::fprintf(file, "{\"tid\":%u,\"wake_ns\":%llu,\"run_ns\":%llu,\"cpu\":%u,"
                 "\"command_end_ns\":%llu,\"ready_ns\":%llu}\n",
                 e.tid, e.wake_ns, e.run_ns, e.cpu, e.command_end_ns, e.run_ns - e.wake_ns);
    return 0;
}

// 无切换时从命令入口结算。若建表失败则不把缺失数据推断为连续运行。
static void write_cpu(FILE *file, cpu_stats &s, const request_stats &r, bool found, __u64 errors) {
    if (!found && errors) {
        std::fputs(",\"observed\":false", file);
        return;
    }
    if (!found)
        s.state_start_ns = r.begin_ns;
    account(&s, r.end_ns);
    std::fprintf(file, ",\"switch_observed\":%s,\"running_ns\":%llu,\"ready_ns\":%llu,\"blocked_ns\":%llu,"
                "\"wakeup_ready_ns\":%llu,\"requeue_ready_ns\":%llu,\"max_running_ns\":%llu,"
                "\"max_ready_ns\":%llu,\"max_blocked_ns\":%llu,\"max_wakeup_ready_ns\":%llu,"
                "\"max_requeue_ready_ns\":%llu,\"switch_in_count\":%u,\"preempt_count\":%u,"
                "\"block_count\":%u,\"wakeup_count\":%u,\"cpu_change_count\":%u",
                found ? "true" : "false", s.running_ns, s.wakeup_ready_ns + s.requeue_ready_ns, s.blocked_ns,
                s.wakeup_ready_ns, s.requeue_ready_ns, s.max_running_ns,
                std::max(s.max_wakeup_ready_ns, s.max_requeue_ready_ns), s.max_blocked_ns,
                s.max_wakeup_ready_ns, s.max_requeue_ready_ns, s.switch_in_count, s.preempt_count,
                s.block_count, s.wakeup_count, s.cpu_change_count);
}

// 复用请求表读取首次切出前的运行起点，按需挂载首次唤醒探针。
void collect_cpu(Server &server, const YAML::Node &config, Counts &counts) {
    const bool wake = config["collect_wakeup"].as<bool>();               // 命令读取时的唤醒
    auto bpf = server.open_probe<mysql_cpu_bpf>("打开 CPU 采集程序");    // 线程调度探针
    check(bpf_map__reuse_fd(bpf->maps.request_map, server.request_map->fd), "复用 request_map");
    bpf->rodata->mysql_pid = server.pid;
    bpf->rodata->trace_wakeup = wake;
    bpf_map__set_autocreate(bpf->maps.wake_map, wake);
    bpf_map__set_autocreate(bpf->maps.wakeups, wake);
    for (auto *p : {bpf->progs.command_enter, bpf->progs.command_leave, bpf->progs.cpu_exit})
        bpf_program__set_autoload(p, wake);
    check(mysql_cpu_bpf__load(bpf.get()), "加载 CPU 采集程序");
    auto file = server.run.open_file("cpu.jsonl");     // 逐条请求的统计
    File wake_file(nullptr, std::fclose);              // 可选的首次唤醒明细
    Ring ring(nullptr, ring_buffer__free);             // 首次唤醒事件读取器
    check(mysql_cpu_bpf__attach(bpf.get()), "挂载 CPU 调度事件");
    if (wake) {
        constexpr auto symbol = "_Z10do_commandP3THD";    // MySQL 8.4 do_command
        wake_file = server.run.open_file("wakeup.jsonl");
        ring = events(bpf->maps.wakeups, write_wakeup, wake_file.get());
        bpf->links.command_leave = probe(bpf->progs.command_leave, server, symbol, true).release();
        bpf->links.command_enter = probe(bpf->progs.command_enter, server, symbol, false).release();
    }
    server.consume([&](const Batch &batch) {
        export_rows<cpu_stats>(bpf_map__fd(bpf->maps.cpu_map), file.get(), batch, counts,
            [&](cpu_stats &s, const request_stats &r, bool found) {
                write_cpu(file.get(), s, r, found, bpf->bss->insert_failures);
            }, true);
    }, server.run.interval_ms, read_events(bpf.get(), ring, counts));
    if (wake)
        flush_file(wake_file.get(), true);
    counts.failures = bpf->bss->insert_failures + bpf->bss->wake_failures;
    counts.dropped = bpf->bss->dropped;
}
} // namespace collector
