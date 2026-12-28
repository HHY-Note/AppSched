#include "../mysql_collector.h"
#include "common/mysql_session.h"
#include "../cpu/cpu.h"
#include "mysql_background.skel.h"

#include <algorithm>
#include <map>

namespace collector {

// 保留上一次快照计算区间增量，首次登记不推算此前的运行状态。
struct Snapshot {
    cpu_stats cpu{};    // 上一轮累计调度时间
    __u64 time = 0;     // 上一轮采样时刻
    __u64 io = 0;       // 已计时文件等待累计纳秒数
    __u64 calls = 0;    // 已观察的文件事件数
};

// 先登记当前后台线程，再按线程读取调度统计及 Performance Schema 文件事件。
static void sample_threads(MySQLSession &db, int fd, FILE *file, std::map<__u64, Snapshot> &last, Counts &counts) {
    std::map<__u64, Snapshot> next;    // 只保留本轮仍在运行的 MySQL 线程
    db.query("SELECT t.THREAD_ID,t.THREAD_OS_ID,t.NAME,COALESCE(SUM(w.COUNT_STAR),0),"
             "COALESCE(SUM(w.SUM_TIMER_WAIT),0) FROM performance_schema.threads t "
             "LEFT JOIN performance_schema.events_waits_summary_by_thread_by_event_name w "
             "ON w.THREAD_ID=t.THREAD_ID AND w.EVENT_NAME LIKE 'wait/io/file/%' "
             "WHERE t.TYPE='BACKGROUND' AND t.THREAD_OS_ID>0 GROUP BY t.THREAD_ID,t.THREAD_OS_ID,t.NAME",
             [&](MYSQL_ROW row) {
        const __u64 id = std::stoull(row[0]);      // MySQL 内部线程号
        const __u32 tid = std::stoul(row[1]);      // Linux TID
        auto &cur = next[id];                      // 新快照
        cur.time = now_ns();
        const int rc = bpf_map_lookup_elem(fd, &tid, &cur.cpu);    // 累计调度时间
        if (rc == -ENOENT)
            check(bpf_map_update_elem(fd, &tid, &cur.cpu, BPF_NOEXIST), "登记后台线程");
        else
            check(rc, "读取后台线程统计");
        cur.calls = std::stoull(row[3]);
        cur.io = std::stoull(row[4]) / 1000;
        auto &s = cur.cpu;    // 只在用户态副本补齐本段
        if (s.state_start_ns) {
            // 取时间和读表之间可能恰好发生了切换。
            cur.time = std::max(cur.time, s.state_start_ns);
            account(&s, cur.time);
        }
        const auto it = last.find(id);    // 首次采样只建立基准
        if (it == last.end())
            return;
        const auto &prev = it->second;     // 前一个窗口终点
        const auto &p = prev.cpu;          // 前一次的累计调度状态
        std::fprintf(file, "{\"tid\":%u,\"thread_id\":%llu,\"name\":\"%s\",\"begin_ns\":%llu,\"end_ns\":%llu,"
                     "\"running_ns\":%llu,\"ready_ns\":%llu,\"blocked_ns\":%llu,\"wakeup_count\":%u,"
                     "\"preempt_count\":%u,\"cpu_change_count\":%u,\"max_ready_since_start_ns\":%llu,"
                     "\"file_events\":%llu,\"file_wait_ns\":%llu}\n", tid, id, row[2], prev.time, cur.time,
                     s.running_ns - p.running_ns, s.wakeup_ready_ns + s.requeue_ready_ns - p.wakeup_ready_ns - p.requeue_ready_ns,
                     s.blocked_ns - p.blocked_ns, s.wakeup_count - p.wakeup_count, s.preempt_count - p.preempt_count,
                     s.cpu_change_count - p.cpu_change_count, std::max(s.max_wakeup_ready_ns, s.max_requeue_ready_ns),
                     cur.calls - prev.calls, cur.io - prev.io);
        ++counts.records;
    });
    last.swap(next);
}

// 同一连接采样数据库状态，累计计数与当前脏页数保留原值。
static void sample_innodb(MySQLSession &db, FILE *file) {
    std::fprintf(file, "{\"sample_ns\":%llu", now_ns());
    db.query("SHOW GLOBAL STATUS WHERE Variable_name IN ('Innodb_buffer_pool_pages_dirty',"
             "'Innodb_buffer_pool_reads','Innodb_buffer_pool_wait_free','Innodb_log_waits',"
             "'Innodb_row_lock_waits','Innodb_row_lock_time','Innodb_data_pending_reads',"
             "'Innodb_data_pending_writes','Innodb_os_log_written')", [&](MYSQL_ROW row) {
        std::fprintf(file, ",\"%s\":%s", row[0], row[1]);
    });
    std::fputs("}\n", file);
}

// 后台线程长期存活，按采样周期输出，不依赖请求结束。
void collect_background(Server &server, const YAML::Node &config, Counts &counts) {
    MySQLSession db(server.mysql["connection"]);    // 后台统计的独立查询连接
    std::unique_ptr<mysql_background_bpf, decltype(&mysql_background_bpf__destroy)>
        bpf(mysql_background_bpf__open_and_load(), mysql_background_bpf__destroy);    // 后台线程探针
    if (!bpf)
        throw std::system_error(errno, std::generic_category(), "加载后台线程探针");
    check(mysql_background_bpf__attach(bpf.get()), "挂载后台线程探针");
    auto file = server.run.open_file("background.jsonl");    // 逐线程增量
    auto status = server.run.open_file("innodb.jsonl");      // 实例状态快照
    std::map<__u64, Snapshot> last;                          // 按 MySQL THREAD_ID 对照
    // 在同一轮内依次读取线程统计和实例状态。
    const auto sample = [&](bool) {
        sample_threads(db, bpf_map__fd(bpf->maps.background_map), file.get(), last, counts);
        sample_innodb(db, status.get());
        ++counts.records;
    };
    sample(false);
    server.consume({}, config["interval_ms"].as<unsigned>(), sample);
    flush_file(file.get(), true);
    flush_file(status.get(), true);
}
} // namespace collector
