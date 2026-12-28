#include "workload_collector.h"
#include "collector/output.h"
#include "client_work.skel.h"
#include "client_request.skel.h"

#include <future>

using namespace collector;

namespace {

// 五个 eBPF 函数均与负载程序中对应的探针入口同名。
bpf_link *attach(bpf_program *program, const std::string &executable) {
    bpf_uprobe_opts opts{};    // 按函数名定位入口，允许先于负载启动
    opts.sz = sizeof(opts);
    opts.func_name = bpf_program__name(program);
    auto *link = bpf_program__attach_uprobe_opts(program, -1, executable.c_str(), 0, &opts);    // 探针连接
    if (!link)
        throw std::system_error(errno, std::generic_category(), opts.func_name);
    return link;
}

// 仅导出已结束的任务。拒绝的任务保留业务编号，没有执行起止时间。
bool write_work(FILE *file, __u64 id, const work_stats &work) {
    if (work.state == WORK_PENDING)
        return false;

    std::fprintf(file, "{\"work_id\":%llu,\"business_type\":%u,\"submit_ns\":%llu,\"task_type\":%u,",
                 id, work.business_type, work.submit_ns, work.task_type);
    if (work.state == WORK_REJECTED) {
        std::fputs("\"begin_ns\":null,\"end_ns\":null,"
                   "\"request_count\":0,\"state\":\"REJECTED\"}\n", file);
    } else {
        std::fprintf(file, "\"begin_ns\":%llu,\"end_ns\":%llu,"
                           "\"request_count\":%u,\"state\":\"%s\"}\n",
                     work.begin_ns, work.end_ns, work.request_count,
                     work.state == WORK_SUCCESS ? "SUCCESS" : "FAILED");
    }
    return true;
}

// 收到 SQL 响应后输出两个编号、起止时间和 MySQL 错误码。
bool write_request(FILE *file, client_request_key key, const client_request_stats &request) {
    if (!request.end_ns)
        return false;
    std::fprintf(file, "{\"work_id\":%llu,\"request_id\":%u,\"begin_ns\":%llu,"
                       "\"end_ns\":%llu,\"error\":%u}\n",
                 key.work_id, key.request_id, request.begin_ns, request.end_ns, request.error);
    return true;
}

// 导出失败时，将客户端表保留在 bpffs 中。
void keep_map(bpf_map *map) {
    const auto path = "/sys/fs/bpf/appsched-" + std::to_string(getpid()) + "-" + bpf_map__name(map);    // 保留路径
    if (bpf_map__pin(map, path.c_str()) == 0)
        std::cerr << "已保留采集表 " << path << '\n';
    else
        std::cerr << "无法保留采集表 " << path << '\n';
}

// 每个采集线程只读取自己的表。停止时先解除探针，再导出最后一批。
template <typename Key, typename Value, typename Detach>
unsigned export_loop(const Experiment &run, bpf_map *map, FILE *file,
                     bool (*write)(FILE *, Key, const Value &), Detach detach) {
    const int fd = bpf_map__fd(map);    // 本线程独占的统计表
    try {
        while (run.wait())
            export_completed<Key, Value>(fd, file, write, false);
        detach();
        return export_completed<Key, Value>(fd, file, write, true);
    } catch (...) {
        stopping = true;
        keep_map(map);
        throw;
    }
}

// 两个对象分别加载，未启用的采集项不创建 Map、探针或数据文件。
void collect(const YAML::Node &config, const char *run_id) {
    const auto client = config["mysql_workload"];                         // 负载端配置
    const bool works = client["collect_work"].as<bool>();                // 事务和作业
    const bool requests = client["collect_requests"].as<bool>();         // 逐条 SQL
    if (!works && !requests)
        return;

    const auto exe = client["executable"].as<std::string>();             // 负载程序路径
    Experiment run(config["experiment"], "mysql_workload", run_id);      // 本轮客户端输出
    File work_file(nullptr, std::fclose);                                // 事务和作业记录
    File request_file(nullptr, std::fclose);                             // SQL 请求记录
    std::unique_ptr<client_work_bpf, decltype(&client_work_bpf__destroy)>
        work(nullptr, client_work_bpf__destroy);                         // 事务探针及 Map
    std::unique_ptr<client_request_bpf, decltype(&client_request_bpf__destroy)>
        request(nullptr, client_request_bpf__destroy);                   // SQL 探针及 Map

    if (works) {
        work_file = run.open_file("work.jsonl");
        work.reset(client_work_bpf__open_and_load());
        if (!work)
            throw std::system_error(errno, std::generic_category(), "加载事务探针");
        work->links.work_end = attach(work->progs.work_end, exe);
        work->links.work_begin = attach(work->progs.work_begin, exe);
        work->links.work_submit = attach(work->progs.work_submit, exe);
    }
    if (requests) {
        request_file = run.open_file("request.jsonl");
        request.reset(client_request_bpf__open_and_load());
        if (!request)
            throw std::system_error(errno, std::generic_category(), "加载 SQL 探针");
        request->links.request_end = attach(request->progs.request_end, exe);
        request->links.request_begin = attach(request->progs.request_begin, exe);
    }

    // 同时采集时，主线程导出 SQL，另一个线程导出业务。单项采集只用主线程。
    const auto export_work = [&] {
        return export_loop(run, work->maps.client_work_map, work_file.get(), write_work,
                           [&] { client_work_bpf__detach(work.get()); });
    };
    std::cout << "客户端采集已就绪，实验编号 " << run.id << "，目录 " << run.directory << std::endl;
    std::future<unsigned> work_result;    // 任务表最终未完成的记录数
    if (work && request)
        work_result = std::async(std::launch::async, export_work);
    unsigned unfinished;    // 两张表尚未完成的记录总数
    if (request)
        unfinished = export_loop(run, request->maps.client_request_map, request_file.get(), write_request,
                                 [&] { client_request_bpf__detach(request.get()); });
    else
        unfinished = export_work();
    if (work_result.valid())
        unfinished += work_result.get();

    const auto failures = (work ? work->bss->insert_failures : 0) +
                          (request ? request->bss->insert_failures : 0);    // 两张表的写入失败次数
    auto out = run.metadata("mysql_workload", failures, unfinished);        // 客户端采集质量
    out << ",\n  \"collect_work\": " << works << ",\n  \"collect_requests\": " << requests << "\n}\n";
    out.close();
}
} // namespace

// 默认加载项目配置，可传入另一端已经生成的实验编号。
int main(int argc, char **argv) {
    try {
        const char *path = argc > 1 ? argv[1] : "config/collector.yaml";    // 配置文件路径
        collect(YAML::LoadFile(path), argc > 2 ? argv[2] : nullptr);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
