#pragma once

#include <mysql.h>
#include <yaml-cpp/yaml.h>

#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>

// 每个需要 Performance Schema 的模块独占一条本地查询连接。
class MySQLSession {
    std::unique_ptr<MYSQL, decltype(&mysql_close)> db{mysql_init(nullptr), mysql_close};    // 模块连接
public:
    // 按实例配置的套接字和账号连接本机 MySQL。
    explicit MySQLSession(const YAML::Node &options) {
        const auto user = options["user"].as<std::string>();                 // 实验用户
        const auto socket = options["socket"].as<std::string>();             // 本地套接字
        const auto env = options["password_env"].as<std::string>();          // 密码环境变量名
        if (!db)
            throw std::runtime_error("MySQL 连接初始化失败");
        if (!mysql_real_connect(db.get(), "localhost", user.c_str(), std::getenv(env.c_str()),
                                nullptr, 0, socket.c_str(), 0))
            throw std::runtime_error(mysql_error(db.get()));
    }

    // 在本次采样内读取全部结果，按行交给对应模块处理。
    template <typename Read>
    void query(const char *sql, Read read) {
        if (mysql_query(db.get(), sql))
            throw std::runtime_error(mysql_error(db.get()));
        std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> rows(
            mysql_store_result(db.get()), mysql_free_result);    // 本次查询的完整结果
        if (!rows)
            throw std::runtime_error(mysql_error(db.get()));
        while (MYSQL_ROW row = mysql_fetch_row(rows.get()))
            read(row);
    }
};
