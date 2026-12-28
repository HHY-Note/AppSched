#include "mysql_classifier.h"
#include "common/mysql_session.h"

#include <bpf/bpf.h>
#include <signal.h>

#include <string_view>
#include <system_error>

// 按 performance_schema 注册的完整名称识别已有线程的角色。
static mysql_type mysql_thread_type(std::string_view name) {
    if (name == "thread/sql/main")
        return MYSQL_ACCEPTOR;
    if (name == "thread/sql/one_connection")
        return MYSQL_CONNECTION;
    if (name == "thread/innodb/log_writer_thread" || name == "thread/innodb/log_flusher_thread" ||
        name == "thread/innodb/log_write_notifier_thread" || name == "thread/innodb/log_flush_notifier_thread")
        return MYSQL_REDO;
    if (name.find("thread/innodb/log_") == 0)
        return MYSQL_LOG;
    if (name.find("thread/innodb/page_flush") == 0)
        return MYSQL_FLUSH;
    if (name == "thread/innodb/srv_purge_thread" || name == "thread/innodb/srv_worker_thread")
        return MYSQL_PURGE;
    if (name.find("thread/innodb/io_") == 0)
        return MYSQL_IO;
    return MYSQL_UNKNOWN;
}

// 启动时查询一次 MySQL 线程表，只补登记实时探针尚未写入的 TID。
void register_existing_threads(int map_fd, const mysql_config &config, const YAML::Node &connection) {
    MySQLSession db(connection);    // 仅在登记已有线程时使用
    db.query("SELECT THREAD_OS_ID, NAME FROM performance_schema.threads WHERE THREAD_OS_ID > 0",
             [&](MYSQL_ROW row) {
        const __u32 tid = std::stoul(row[0]);                                    // Linux TID
        const auto type = mysql_thread_type(row[1]);                             // MySQL 线程角色
        const appsched_thread_info info{APP_MYSQL, config.classes[type]};        // 初始调度类别
        const int rc = bpf_map_update_elem(map_fd, &tid, &info, BPF_NOEXIST);    // 不覆盖实时分类
        if (rc == -EEXIST)
            return;
        if (rc < 0)
            throw std::system_error(-rc, std::generic_category(), "写入 thread_map");

        // 若线程在查询和写表之间已经退出，撤销这条过期登记。信号 0 不投递信号。
        if (tgkill(config.pid, tid, 0) == -1 && errno == ESRCH)
            bpf_map_delete_elem(map_fd, &tid);
    });
}
