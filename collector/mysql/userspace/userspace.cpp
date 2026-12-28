#include "../mysql_collector.h"
#include "userspace.h"
#include "mysql_userspace.skel.h"

namespace collector {

// 每个已启用的阶段只挂载实际执行的函数，同一阶段共用一个统计项。
void collect_stages(Server &server, const YAML::Node &config, Counts &counts) {
    constexpr const char *names[] = {    // 配置及输出名称，顺序与 stage_id 相同
        "parse", "execute", "commit", "redo", "binlog", "page", "event_wait"
    };
    constexpr std::pair<stage_id, const char *> symbols[] = {    // MySQL 8.4 函数
        {PARSE, "_Z9parse_sqlP3THDP12Parser_stateP19Object_creation_ctx"},
        {EXECUTE, "_Z21mysql_execute_commandP3THDb"},
        {COMMIT, "_Z15ha_commit_transP3THDbb"},
        {REDO, "_Z15log_write_up_toR5log_tmb"},
        {BINLOG, "_ZN13MYSQL_BIN_LOG16sync_binlog_fileEb"},
        {PAGE, "_ZN16Buf_fetch_normal3getERP11buf_block_t"},
        {PAGE, "_ZN15Buf_fetch_other3getERP11buf_block_t"},
        {EVENT_WAIT, "_ZN8os_event8wait_lowEl"},
        {EVENT_WAIT, "_ZN8os_event13wait_time_lowENSt6chrono8durationIlSt5ratioILl1ELl1000000EEEEl"},
    };
    auto bpf = server.open_probe<mysql_userspace_bpf>("打开 MySQL 阶段采集程序");    // 选定阶段的探针
    check(mysql_userspace_bpf__load(bpf.get()), "加载 MySQL 阶段采集程序");
    std::vector<Link> links;    // 各对入口与返回探针
    for (auto [id, symbol] : symbols) {
        if (!config[std::string("collect_") + names[id]].as<bool>())
            continue;
        links.push_back(probe(bpf->progs.stage_leave, server, symbol, true, id));
        links.push_back(probe(bpf->progs.stage_enter, server, symbol, false, id));
    }
    if (links.empty())
        throw std::runtime_error("userspace 至少需要选择一个执行阶段");
    auto file = server.run.open_file("userspace.jsonl");    // 请求内各阶段统计
    server.consume([&](const Batch &batch) {
        export_rows<stages>(bpf_map__fd(bpf->maps.userspace_map), file.get(), batch, counts,
            [&](const stages &row, const request_stats &, bool) {
                for (int i = 0; i < STAGE_COUNT; ++i) {
                    const auto &s = row.stage[i];    // 只输出本次实际进入的阶段
                    if (s.count || s.depth)
                        std::fprintf(file.get(), ",\"%s\":{\"total_ns\":%llu,\"max_ns\":%llu,"
                                     "\"count\":%u,\"open_calls\":%u}", names[i], s.total, s.max, s.count, s.depth);
                }
            });
    });
    counts.failures = bpf->bss->insert_failures;
}
} // namespace collector
