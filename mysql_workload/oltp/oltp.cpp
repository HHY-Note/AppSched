#include "oltp.h"
#include "mysql_client.h"

#include <stdexcept>

// 按下单时间倒序读取最近一笔订单，同一秒内按订单编号排序。
void query_order_status(MYSQL *db, Work &work) {
    execute_request(db, work,
        "SELECT order_id, status, order_time, total_amount FROM orders WHERE customer_id = "
        + std::to_string(work.target) + " ORDER BY order_time DESC, order_id DESC LIMIT 1");
}

// 按订单号查询配送时段、商品明细与成交单价。
void query_order_detail(MYSQL *db, Work &work) {
    execute_request(db, work,
        "SELECT o.order_id, o.status, o.delivery_slot, o.total_amount, p.product_name, i.quantity, i.unit_price "
        "FROM orders o JOIN order_items i ON o.order_id = i.order_id "
        "JOIN products p ON p.product_id = i.product_id WHERE o.order_id = "
        + std::to_string(work.target) + " ORDER BY i.line_no");
}

// 锁定已付款订单，按上午、下午、晚间的顺序轮换配送时段。
void update_delivery_slot(MYSQL *db, Work &work) {
    const auto id = std::to_string(work.target);    // 本次修改的订单编号
    execute_request(db, work, "START TRANSACTION");
    try {
        auto rows = execute_request(db, work,            // 已付款订单的配送时段
            "SELECT delivery_slot FROM orders WHERE order_id = " + id + " AND status = 1 FOR UPDATE");
        const auto row = mysql_fetch_row(rows.get());    // 锁定后读到的当前时段
        if (!row)
            throw std::runtime_error("未找到已付款订单 " + id);
        const auto slot = std::stoul(row[0]) % 3 + 1;    // 1 → 2 → 3 → 1
        execute_request(db, work,
            "UPDATE orders SET delivery_slot = " + std::to_string(slot) +
            ", updated_at = NOW() WHERE order_id = " + id);
        if (mysql_affected_rows(db) != 1)
            throw std::runtime_error("订单 " + id + " 的配送时段未更新");
        execute_request(db, work, "COMMIT");
    } catch (...) {
        execute_request(db, work, "ROLLBACK");
        throw;
    }
}
