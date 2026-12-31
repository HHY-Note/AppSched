#pragma once

#include "common/mysql_request.h"
#include "common/task.h"

// 线程角色与业务类型共用一张规则表，编号 1 和 2 由客户端业务占用。
enum mysql_type {
    MYSQL_UNKNOWN = 0,                    // 尚未识别角色的线程
    MYSQL_ACCEPTOR = MYSQL_OLAP + 1,      // 新连接监听线程
    MYSQL_CONNECTION,                     // 连接工作线程的默认角色
    MYSQL_REDO,                           // Redo 写入、刷盘及完成通知
    MYSQL_LOG,                            // 检查点等其他日志工作
    MYSQL_FLUSH,                          // 脏页刷新
    MYSQL_PURGE,                          // 历史版本清理
    MYSQL_IO,                             // 数据页读写
    MYSQL_TYPE_COUNT,                     // 分类规则数量
};

// 初始化程序和 eBPF 程序使用同一份调度规则。
struct mysql_config {
    __u32 pid;                          // 目标 mysqld 进程号
    __u32 track_requests;               // 采集器是否已共享请求表
    __u32 dedicated_connections;        // 同一连接是否固定执行一类业务
    __u32 classes[MYSQL_TYPE_COUNT];    // 按业务类型或线程角色查找调度类别
};

#ifdef __cplusplus
namespace YAML { class Node; }

// 在用户态查询已有线程，将其初始调度类别写入 thread_map。
void register_existing_threads(int map_fd, const mysql_config &config, const YAML::Node &connection);
#endif
