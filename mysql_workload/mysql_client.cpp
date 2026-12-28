#include "mysql_client.h"

#include <yaml-cpp/yaml.h>
#include <stdexcept>

// 业务属性绑定成功，准备发送一条 SQL。
WORKLOAD_PROBE void request_begin(uint64_t work_id, uint32_t request_id) {
    asm volatile("nop # request_begin" : : "r"(work_id), "r"(request_id) : "memory");
}

// SQL 返回接口。收齐结果时错误码为 0，失败时传入 MySQL 错误码。
WORKLOAD_PROBE void request_end(uint64_t work_id, uint32_t request_id, uint32_t error) {
    asm volatile("nop # request_end" : : "r"(work_id), "r"(request_id), "r"(error) : "memory");
}

// 本机与远程连接都使用经典 TCP 协议，避免 localhost 默认走 Unix Socket。
Connection connect_mysql(const YAML::Node &config) {
    Connection db(mysql_init(nullptr), mysql_close);    // 连接由调用者持有
    if (!db)
        throw std::runtime_error("MySQL 客户端初始化失败");

    unsigned protocol = MYSQL_PROTOCOL_TCP;             // 固定传输方式
    mysql_options(db.get(), MYSQL_OPT_PROTOCOL, &protocol);
    if (!mysql_real_connect(db.get(), config["host"].as<std::string>().c_str(),
                            config["user"].as<std::string>().c_str(),
                            config["password"].as<std::string>().c_str(),
                            config["database"].as<std::string>().c_str(),
                            config["port"].as<unsigned>(), nullptr, CLIENT_QUERY_ATTRIBUTES))
        throw std::runtime_error(mysql_error(db.get()));
    if (!(db->server_capabilities & CLIENT_QUERY_ATTRIBUTES))
        throw std::runtime_error("MySQL 实例未启用查询属性协议");
    return db;
}

// 发送一条普通 COM_QUERY。查询取回全部行，更新和事务控制语句只接收执行结果。
Result query(MYSQL *db, const std::string &sql) {
    if (mysql_real_query(db, sql.data(), sql.size()))
        throw std::runtime_error(mysql_error(db));

    Result rows(mysql_store_result(db), mysql_free_result);    // 无结果集时为空
    if (!rows && mysql_field_count(db))
        throw std::runtime_error(mysql_error(db));
    return rows;
}

// 属性只对下一条 SQL 有效，事务开始、提交和回滚也从这里发送。
Result execute_request(MYSQL *db, Work &work, const std::string &sql) {
    auto &tags = work.tags;                                            // 当前任务的请求上下文
    auto request_id = tags.request_id + 1;                             // 绑定成功后再使用本次编号
    const char *names[] = {"business_type", "work_id", "request_id"};  // 与分类器读取的属性名一致
    MYSQL_BIND values[3]{};                                            // 顺序与属性名一致
    values[0].buffer = &tags.business_type;
    values[1].buffer = &tags.work_id;
    values[2].buffer = &request_id;
    values[0].buffer_type = values[2].buffer_type = MYSQL_TYPE_LONG;
    values[1].buffer_type = MYSQL_TYPE_LONGLONG;
    for (auto &value : values)
        value.is_unsigned = true;
    if (mysql_bind_param(db, 3, values, names))
        throw std::runtime_error(mysql_error(db));

    tags.request_id = request_id;
    request_begin(tags.work_id, request_id);
    try {
        auto rows = query(db, sql);                               // 完整 SQL 响应
        request_end(tags.work_id, request_id, 0);
        return rows;
    } catch (const std::runtime_error &) {
        request_end(tags.work_id, request_id, mysql_errno(db));
        throw;
    }
}
