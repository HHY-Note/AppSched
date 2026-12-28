#pragma once

#include "workload.h"

#include <memory>
#include <string>

// 每组连接在工作线程退出后释放，结果集由调用方在使用结束时释放。
using Connection = std::unique_ptr<MYSQL, decltype(&mysql_close)>;
using Result = std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)>;

// 通过 TCP 建立通往实验实例的持久连接。
Connection connect_mysql(const YAML::Node &config);

// 发送普通 SQL 并收齐结果。启动时的准备查询直接调用此函数。
Result query(MYSQL *db, const std::string &sql);

// 为一条业务 SQL 绑定三个属性并接收完整响应。
Result execute_request(MYSQL *db, Work &work, const std::string &sql);
