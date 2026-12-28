#include "../mysql_collector.h"
#include "scheduler/scheduler.h"

namespace collector {

// 保留每个 CPU 的原始累计值，离线相邻快照相减得到区间变化。
static void write_stats(FILE *file, unsigned cpu, __u64 time, const sched_stats &s) {
    constexpr const char *names[] = {"DEFAULT", "LATENCY", "THROUGHPUT", "OTHER"};    // 线程来源
    std::fprintf(file, "{\"sample_ns\":%llu,\"cpu\":%u", time, cpu);
    for (unsigned i = 0; i < SOURCE_NR; ++i) {
        const auto &v = s.source[i];    // 各来源独立累计
        std::fprintf(file, ",\"%s\":{\"runtime_ns\":%llu,\"ready_ns\":%llu,\"runs\":%llu}",
                     names[i], v.runtime_ns, v.ready_ns, v.runs);
    }
    std::fprintf(file, ",\"direct\":%llu,\"preempts\":%llu,\"grows\":%llu,\"steals\":%llu,\"migrations\":%llu,"
                 "\"latency_enqueues\":%llu,\"batch_enqueues\":%llu,\"mixed\":%llu,\"latency_wins\":%llu,"
                 "\"debt_wins\":%llu,\"protected_wins\":%llu,\"latency_continues\":%llu,"
                 "\"burst_denied\":%llu,\"slice_caps\":%llu,\"class_changes\":%llu",
                 s.direct, s.preempts, s.grows, s.steals, s.migrations, s.enqueues[0], s.enqueues[1],
                 s.latency_wins + s.debt_wins + s.protected_wins, s.latency_wins, s.debt_wins,
                 s.protected_wins, s.latency_continues, s.burst_denied, s.slice_caps, s.class_changes);
    // 队列长度和运行额度均按四个区间输出。
    const auto histogram = [&](const char *name, const __u64 *bins) {
        std::fprintf(file, ",\"%s\":[%llu,%llu,%llu,%llu]", name, bins[0], bins[1], bins[2], bins[3]);
    };
    histogram("latency_depth", s.depth[CLASS_LATENCY]);
    histogram("batch_depth", s.depth[CLASS_BATCH]);
    histogram("batch_epochs", s.epochs);
    std::fputs("}\n", file);
}

// 调度器直接写入预先创建的统计表，解除调度后仍能读取最后一轮。
void collect_scheduler(Server &server, const YAML::Node &config, Counts &counts) {
    const auto root = server.directory.string();    // 与分类器使用同一个实例号
    PinnedMap stats(root + "-stats", "sched_stats", BPF_MAP_TYPE_PERCPU_ARRAY,
                    sizeof(__u32), sizeof(sched_stats), 1);
    auto file = server.run.open_file("scheduler.jsonl");    // 分类决策快照
    std::unique_ptr<PinnedMap> decisions;                   // 可选的请求调度记录
    File requests(nullptr, std::fclose);                    // 每条请求经历的调度动作
    Flush flush;                                           // 只看累计量时无需参与批次
    if (server.context >= 0) {
        decisions = std::make_unique<PinnedMap>(root + "-decisions", "sched_requests", BPF_MAP_TYPE_HASH,
                                               sizeof(request_key), sizeof(request_decisions), REQUEST_CAPACITY);
        requests = server.run.open_file("scheduler_request.jsonl");
        flush = [&](const Batch &batch) {
            export_rows<request_decisions>(decisions->fd, requests.get(), batch, counts,
                [&](const request_decisions &s, const request_stats &, bool) {
                    std::fprintf(requests.get(), ",\"enqueues\":%u,\"direct\":%u,\"runs\":%u,"
                                 "\"mixed_latency_runs\":%u,\"continues\":%u,\"class_changes\":%u",
                                 s.enqueues, s.direct, s.runs, s.mixed_latency_runs, s.continues, s.class_changes);
                });
        };
    }
    std::vector<sched_stats> cpus(libbpf_num_possible_cpus());    // 每 CPU 统计区
    // 一次读出全部 CPU 的累计值。
    const auto sample = [&](bool) {
        const __u32 key = 0;         // 只有一个数组元素
        const auto time = now_ns();  // 本次读取起点
        check(bpf_map_lookup_elem(stats.fd, &key, cpus.data()), "读取调度统计");
        counts.failures = 0;
        for (unsigned i = 0; i < cpus.size(); ++i) {
            write_stats(file.get(), i, time, cpus[i]);
            counts.failures += cpus[i].request_failures;
            ++counts.records;
        }
    };
    server.consume(flush, config["interval_ms"].as<unsigned>(), sample);
    flush_file(file.get(), true);
}
} // namespace collector
