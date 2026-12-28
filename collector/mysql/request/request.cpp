#include "collector/mysql/mysql_collector.h"

namespace collector {

// 主线程扫描请求表，各模块只读取本轮已经结束的请求。
void collect_requests(Server &server, Counts &counts) {
    auto &batch = server.batch;         // 处理完本批才允许替换
    File file(nullptr, std::fclose);    // 只开周期统计时无需请求文件
    if (server.request_map)
        file = server.run.open_file("request.jsonl");
    do {
        const bool last = !server.run.wait();    // 退出前再扫描一次
        if (file) {
            batch.keys.clear();
            batch.rows.clear();
            scan_map<request_key, request_stats>(server.request_map->fd, [&](const auto &key, const auto &row) {
                if (row.end_ns) {
                    batch.keys.push_back(key);
                    batch.rows.push_back(row);
                } else if (last) {
                    ++counts.unfinished;
                }
            });
        }

        std::unique_lock lock(server.mutex);    // 发布只读批次
        if (server.failure)
            return;
        if (!last && batch.keys.empty())
            continue;
        batch.last = last;
        server.pending = server.readers;
        ++server.generation;
        lock.unlock();
        server.changed.notify_all();

        for (size_t i = 0; i < batch.keys.size(); ++i) {
            const auto &row = batch.rows[i];    // 请求基本信息
            write_key(file.get(), batch.keys[i]);
            std::fprintf(file.get(), ",\"business_type\":%u,\"task_class\":%u,\"begin_ns\":%llu,\"end_ns\":%llu}\n",
                         row.business_type, row.task_class, row.begin_ns, row.end_ns);
        }
        if (file)
            flush_file(file.get(), last);

        // 只等待按请求键导出的模块，主线程在所有线程退出后统一报告错误。
        lock.lock();
        server.changed.wait(lock, [&] { return !server.pending || server.failure; });
        if (server.failure)
            return;
        lock.unlock();
        if (file)
            erase_records(server.request_map->fd, batch.keys);
        counts.records += batch.keys.size();
    } while (!batch.last);
}

} // namespace collector
