#include "collector/mysql/request/request.bpf.h"
#include "common/thread_map.bpf.h"
#include "mysql.bpf.h"

const volatile struct mysql_config config;    // 用户态加载前写入的实例和分类规则
bool accepting SEC(".data");                  // 主监听线程是否正在执行 add_connection

// 从当前执行线程取得 TID，其他 MySQL 实例的事件返回 0。
static __always_inline __u32 current_mysql_tid(void)
{
    __u64 id = bpf_get_current_pid_tgid();    // 高 32 位为进程号，低 32 位为线程号
    return (id >> 32) == config.pid ? (__u32)id : 0;
}

// 只在首次登记或调度类别变化时写入线程表。
static __always_inline __u32 set_class(__u32 tid, __u32 type)
{
    struct appsched_thread_info info = { APP_MYSQL, config.classes[type] };                 // 目标类别
    const struct appsched_thread_info *current = bpf_map_lookup_elem(&thread_map, &tid);    // 已登记的类别
    if (current && current->task_class == info.task_class)
        return info.task_class;
    if (bpf_map_update_elem(&thread_map, &tid, &info, BPF_ANY) && config.track_requests)
        __sync_fetch_and_add(&insert_failures, 1);
    return info.task_class;
}

// Linux 经典协议的主监听线程负责分配新连接。
SEC("uprobe")
int accept_begin(struct pt_regs *ctx)
{
    if (current_mysql_tid() == config.pid)
        accepting = true;
    return 0;
}

// 复用缓存线程或创建新线程后，本次连接分配结束。
SEC("uretprobe")
int accept_end(struct pt_regs *ctx)
{
    if (current_mysql_tid() == config.pid)
        accepting = false;
    return 0;
}

// 仅将主监听线程在分配连接时创建的子线程提前登记为连接工作线程。
SEC("tp_btf/sched_process_fork")
int BPF_PROG(new_thread, struct task_struct *parent, struct task_struct *child)
{
    if ((__u32)BPF_CORE_READ(child, tgid) != config.pid)
        return 0;

    bool worker = accepting && (__u32)BPF_CORE_READ(parent, pid) == config.pid;    // 新连接专用线程
    set_class(BPF_CORE_READ(child, pid), worker ? MYSQL_CONNECTION : MYSQL_UNKNOWN);
    return 0;
}

// 只更新已识别的后台线程，其他名称不改变线程的调度类别。
SEC("tp_btf/task_rename")
int BPF_PROG(rename_thread, struct task_struct *task, const char *comm)
{
    if ((__u32)BPF_CORE_READ(task, tgid) != config.pid)
        return 0;

    char name[16] = {};    // Linux 线程名
    bpf_probe_read_kernel_str(name, sizeof(name), comm);
    enum mysql_type type = background_type(name);    // InnoDB 后台角色
    if (type != MYSQL_UNKNOWN)
        set_class(BPF_CORE_READ(task, pid), type);
    return 0;
}

// 工作线程接手连接时即应用默认类别，覆盖分类器启动前已在缓存中的线程。
SEC("uprobe")
int connection_begin(struct pt_regs *ctx)
{
    __u32 tid = current_mysql_tid();    // 接手连接的线程
    if (tid)
        set_class(tid, MYSQL_CONNECTION);
    return 0;
}

// 每条命令只解析一次查询属性。有效业务标签决定类别，两个编号供采集使用。
static __always_inline void classify_request(struct pt_regs *ctx)
{
    __u32 tid = current_mysql_tid();                            // 执行命令的线程
    __u32 command = PT_REGS_PARM3(ctx);                         // MySQL 命令编号
    const void *com_data = (const void *)PT_REGS_PARM2(ctx);    // COM_DATA 的用户态地址
    if (!tid)
        return;

    __u32 collect = config.track_requests;                // 加载时确定的采集开关
    __u64 begin_ns = collect ? bpf_ktime_get_ns() : 0;    // 命令入口时间
    struct request_context request = {};                  // 本条 SQL 的业务标签
    if (command == COM_QUERY)
        read_tags(com_data, &request, collect);

    __u32 task_class;    // 固定规则下标，便于内核校验数组访问范围
    if (request.business_type == MYSQL_OLTP)
        task_class = set_class(tid, MYSQL_OLTP);
    else if (request.business_type == MYSQL_OLAP)
        task_class = set_class(tid, MYSQL_OLAP);
    else {
        // 未标注业务的命令不沿用上一条 SQL 的类别。
        if (config.dedicated_connections)
            set_class(tid, MYSQL_CONNECTION);
        return;
    }

    if (collect && request.work_id && request.request_id)
        collect_request_begin(tid, &request, task_class, begin_ns);
}

// 保护请求标签和 TID，避免同核另一条连接重入探针时覆盖临时数据。
SEC("uprobe")
int request_begin(struct pt_regs *ctx)
{
    bpf_preempt_disable();
    classify_request(ctx);
    bpf_preempt_enable();
    return 0;
}

// 请求逐条结束。专用连接保留业务类别，下一次唤醒即可按该类别调度。
SEC("uretprobe")
int request_end(struct pt_regs *ctx)
{
    __u32 tid = current_mysql_tid();    // 完成命令的连接线程
    if (tid) {
        if (config.track_requests)
            collect_request_end(tid);
        if (!config.dedicated_connections)
            set_class(tid, MYSQL_CONNECTION);
    }
    return 0;
}

// 线程退出时结束尚未返回的请求并删除线程记录。
SEC("tp_btf/sched_process_exit")
int BPF_PROG(thread_exit, struct task_struct *task)
{
    __u32 tid = current_mysql_tid();    // 正在退出的线程
    if (tid) {
        if (config.track_requests)
            collect_request_end(tid);
        bpf_map_delete_elem(&thread_map, &tid);
    }
    return 0;
}
