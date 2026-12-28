#include "../mysql_collector.h"
#include "common/mysql_session.h"
#include "../span.h"
#include "mysql_lock.skel.h"

namespace collector {

// 一次查询保留当前所有等待边，线程号按 Performance Schema 映射到 Linux TID。
static void dependencies(MySQLSession &db, FILE *file, Counts &counts) {
    const auto begin = now_ns();    // 本次采样发起时刻
    db.query("SELECT a.THREAD_OS_ID,b.THREAD_OS_ID,w.REQUESTING_ENGINE_LOCK_ID,w.BLOCKING_ENGINE_LOCK_ID "
             "FROM performance_schema.data_lock_waits w "
             "JOIN performance_schema.threads a ON a.THREAD_ID=w.REQUESTING_THREAD_ID "
             "JOIN performance_schema.threads b ON b.THREAD_ID=w.BLOCKING_THREAD_ID "
             "WHERE a.THREAD_OS_ID>0 AND b.THREAD_OS_ID>0 AND w.ENGINE='INNODB'", [&](MYSQL_ROW row) {
        std::fprintf(file, "{\"sample_ns\":%llu,\"waiting_tid\":%s,\"blocking_tid\":%s,"
                     "\"waiting_lock\":\"%s\",\"blocking_lock\":\"%s\"}\n", begin, row[0], row[1], row[2], row[3]);
        ++counts.records;
    });
}

// 每条 SQL 汇总锁等待函数，依赖关系按需在同一线程内定期查询。
void collect_lock(Server &server, const YAML::Node &config, Counts &counts) {
    constexpr auto symbol = "_Z24lock_wait_suspend_threadP9que_thr_t";    // InnoDB 锁等待路径
    auto bpf = server.open_probe<mysql_lock_bpf>("打开锁采集程序");      // 锁等待探针
    check(mysql_lock_bpf__load(bpf.get()), "加载锁采集程序");
    auto leave = probe(bpf->progs.lock_leave, server, symbol, true);    // 先挂返回探针
    auto enter = probe(bpf->progs.lock_enter, server, symbol, false);   // 再挂入口探针
    auto file = server.run.open_file("lock.jsonl");                     // 逐请求汇总
    File edges(nullptr, std::fclose);                                   // 依赖快照
    std::unique_ptr<MySQLSession> db;                                   // 可选采样连接
    Sample sample;                                                     // 关闭时不触发查询
    if (config["collect_dependency"].as<bool>()) {
        db = std::make_unique<MySQLSession>(server.mysql["connection"]);
        edges = server.run.open_file("lock_dependency.jsonl");
        sample = [&](bool) { dependencies(*db, edges.get(), counts); };
        sample(false);
    }
    server.consume([&](const Batch &batch) {
        export_rows<span>(bpf_map__fd(bpf->maps.lock_map), file.get(), batch, counts,
            [&](const span &s, const request_stats &, bool) {
                std::fprintf(file.get(), ",\"lock_ns\":%llu,\"max_lock_ns\":%llu,\"lock_count\":%u,"
                             "\"open_calls\":%u", s.total, s.max, s.count, s.depth);
            });
    }, sample ? config["interval_ms"].as<unsigned>() : 0, sample);
    if (edges)
        flush_file(edges.get(), true);
    counts.failures = bpf->bss->insert_failures;
}
} // namespace collector
