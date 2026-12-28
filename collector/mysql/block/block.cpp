#include "../mysql_collector.h"
#include "block.h"
#include "mysql_io.skel.h"
#include "mysql_block.skel.h"

namespace collector {

// 块设备事件按设备与时间分析，不能从完成时的线程推断 SQL。
static int write_device(void *data, void *row, size_t) {
    auto *file = static_cast<FILE *>(data);                  // 整机块设备输出
    const auto &s = *static_cast<device_io *>(row);          // 已完成的请求
    std::fprintf(file, "{\"major\":%u,\"minor\":%u,\"op\":%u,\"bytes\":%u,\"insert_ns\":%llu,"
                 "\"issue_ns\":%llu,\"end_ns\":%llu,\"queue_ns\":%llu,\"service_ns\":%llu,"
                 "\"requeues\":%u,\"status\":%u}\n", s.major, s.minor, s.op, s.bytes, s.insert_ns,
                 s.issue_ns, s.end_ns, s.queue_ns, s.service_ns, s.requeues, s.status);
    return 0;
}

// 同一 I/O 线程按配置独立加载普通文件与块设备探针。
void collect_io(Server &server, const YAML::Node &config, Counts &counts) {
    std::unique_ptr<mysql_io_bpf, decltype(&mysql_io_bpf::destroy)>
        io(nullptr, mysql_io_bpf::destroy);               // 请求线程的普通文件探针
    std::unique_ptr<mysql_block_bpf, decltype(&mysql_block_bpf__destroy)>
        device(nullptr, mysql_block_bpf__destroy);        // 整机块设备探针
    File calls(nullptr, std::fclose);      // 请求线程的读写与同步调用
    File blocks(nullptr, std::fclose);     // 设备完成记录
    Ring ring(nullptr, ring_buffer__free); // 设备事件读取器
    Flush flush;                          // 仅普通文件统计需要请求键
    if (config["collect_file"].as<bool>()) {
        io = server.open_probe<mysql_io_bpf>("打开 I/O 采集程序");
        check(mysql_io_bpf__load(io.get()), "加载 I/O 采集程序");
        check(mysql_io_bpf__attach(io.get()), "挂载文件 I/O 探针");
        calls = server.run.open_file("io.jsonl");
        flush = [&](const Batch &batch) {
            export_rows<io_stats>(bpf_map__fd(io->maps.io_map), calls.get(), batch, counts,
                [&](const io_stats &s, const request_stats &, bool) {
                    std::fprintf(calls.get(), ",\"read_ns\":%llu,\"write_ns\":%llu,\"fsync_ns\":%llu,"
                                 "\"max_io_ns\":%llu,\"read_bytes\":%llu,\"write_bytes\":%llu,"
                                 "\"read_count\":%u,\"write_count\":%u,\"fsync_count\":%u,\"errors\":%u",
                                 s.read_ns, s.write_ns, s.fsync_ns, s.max_io_ns, s.read_bytes,
                                 s.write_bytes, s.read_count, s.write_count, s.fsync_count, s.errors);
                });
        };
    }
    if (config["collect_device"].as<bool>()) {
        device.reset(mysql_block_bpf__open_and_load());
        if (!device)
            throw std::system_error(errno, std::generic_category(), "加载块设备采集程序");
        blocks = server.run.open_file("block.jsonl");
        ring = events(device->maps.completions, write_device, blocks.get());
        check(mysql_block_bpf__attach(device.get()), "挂载块设备探针");
    }
    if (!io && !device)
        throw std::runtime_error("block 至少需要选择一项采集内容");
    server.consume(flush, server.run.interval_ms, read_events(device.get(), ring, counts));
    if (io)
        counts.failures = io->bss->insert_failures;
    if (device) {
        flush_file(blocks.get(), true);
        counts.failures += device->bss->insert_failures;
        counts.dropped = device->bss->dropped;
        scan_map<__u64, device_io>(bpf_map__fd(device->maps.block_map),
                                   [&](auto, const auto &) { ++counts.unfinished; });
    }
}
} // namespace collector
