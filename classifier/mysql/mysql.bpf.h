#pragma once

#include "mysql_classifier.h"

// 对应 MySQL 8.4 的 PS_PARAM。字段顺序与 Linux x86-64 的用户态布局一致。
struct mysql_param {
    __u8 is_null;                 // 属性是否为 NULL
    __u32 type;                   // MySQL 参数类型
    __u8 is_unsigned;             // 是否为无符号整数
    const void *value;            // 属性值地址
    unsigned long length;         // 属性值的字节数
    const char *name;             // 属性名地址
    unsigned long name_length;    // 属性名的字节数
};

// 对应 COM_DATA 中普通查询使用的 COM_QUERY_DATA。
struct mysql_query {
    const char *sql;                         // SQL 文本地址
    __u32 length;                            // SQL 文本长度
    const struct mysql_param *parameters;    // 查询属性数组
    unsigned long parameter_count;           // 查询属性数量
};

// MySQL 经典协议中的命令编号和整数类型编号。
enum {
    COM_QUERY           = 3,    // 普通查询命令
    MYSQL_TYPE_LONG     = 3,    // 4 字节整数
    MYSQL_TYPE_LONGLONG = 8,    // 8 字节整数
};

// 按名称和整数宽度读取请求属性。业务类型和两个编号都从 1 开始，0 表示无效。
static __always_inline __u64 read_integer(const struct mysql_param *param, const char *expected, __u32 size)
{
    char name[sizeof("business_type")];                                      // 最长的属性名
    const __u32 length = __builtin_strlen(expected);                         // 属性名不含结尾的零字节
    const __u32 type = size == 8 ? MYSQL_TYPE_LONGLONG : MYSQL_TYPE_LONG;    // 协议类型
    __u64 value = 0;                                                         // x86-64 小端整数

    if (param->is_null || param->type != type || param->length != size ||
        bpf_probe_read_user(name, length, param->name) || bpf_strncmp(name, length, expected) ||
        bpf_probe_read_user(&value, size, param->value))
        return 0;
    return value;
}

// 属性顺序不限。只分类时找到业务类型即可，开启采集时再读取两个编号。
static __always_inline void read_tags(const void *com_data, struct request_context *request, __u32 collect)
{
    struct mysql_query query;    // 命令携带的查询信息
    if (bpf_probe_read_user(&query, sizeof(query), com_data) || query.parameter_count > 3)
        return;

#pragma unroll
    for (unsigned int i = 0; i < 3; ++i) {
        if (i >= query.parameter_count)
            break;

        struct mysql_param param;    // 当前查询属性
        if (bpf_probe_read_user(&param, sizeof(param), &query.parameters[i]))
            return;

        // 三个属性名的长度各不相同，先按长度分组，再核对名称。
        if (param.name_length == sizeof("business_type") - 1) {
            request->business_type = read_integer(&param, "business_type", sizeof(__u32));
            if (!collect)
                break;
        } else if (collect && param.name_length == sizeof("work_id") - 1) {
            request->work_id = read_integer(&param, "work_id", sizeof(__u64));
        } else if (collect && param.name_length == sizeof("request_id") - 1) {
            request->request_id = read_integer(&param, "request_id", sizeof(__u32));
        }
    }
}

// 改名事件只识别 InnoDB 后台线程，连接线程由连接和请求探针分类。
static __always_inline enum mysql_type background_type(const char *name)
{
    if (!bpf_strncmp(name, 7, "ib_log_")) {
        if (!bpf_strncmp(name, 16, "ib_log_writer") || !bpf_strncmp(name, 16, "ib_log_flush") ||
            !bpf_strncmp(name, 16, "ib_log_wr_notif") || !bpf_strncmp(name, 16, "ib_log_fl_notif"))
            return MYSQL_REDO;
        return MYSQL_LOG;
    }
    if (!bpf_strncmp(name, 11, "ib_pg_flush"))
        return MYSQL_FLUSH;
    if (!bpf_strncmp(name, 12, "ib_srv_purge") || !bpf_strncmp(name, 10, "ib_srv_wkr"))
        return MYSQL_PURGE;
    if (!bpf_strncmp(name, 6, "ib_io_"))
        return MYSQL_IO;
    return MYSQL_UNKNOWN;
}
