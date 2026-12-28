#include "olap.h"
#include "mysql_client.h"

#include <algorithm>

// 将统计区间划分为连续的左闭右开日期段，最后一次只处理剩余天数。
static void run_report(MYSQL *db, Work &work, const std::string &select, const std::string &group) {
    const auto end = work.target + work.range_days;     // 报表结束日，不含当天
    for (auto day = work.target; day < end; day += work.batch_days) {
        const auto next = std::min(day + work.batch_days, end);    // 下一批的起始日
        execute_request(db, work, select +
            " WHERE o.status = 3 AND o.order_time >= FROM_DAYS(" + std::to_string(day) +
            ") AND o.order_time < FROM_DAYS(" + std::to_string(next) +
            ") GROUP BY DATE(o.order_time)" + group);
    }
}

// 直接汇总订单金额，避免与明细关联后重复计算同一笔订单。
void sales_summary(MYSQL *db, Work &work) {
    run_report(db, work,
        "SELECT DATE(o.order_time), SUM(o.total_amount) FROM orders o", "");
}

// 商品销量从订单明细中的购买数量累计得到。
void product_sales(MYSQL *db, Work &work) {
    run_report(db, work,
        "SELECT DATE(o.order_time), i.product_id, SUM(i.quantity) "
        "FROM orders o JOIN order_items i ON o.order_id = i.order_id", ", i.product_id");
}

// 通过商品编号查找类别，用成交单价乘以数量计算对应销售额。
void category_sales(MYSQL *db, Work &work) {
    run_report(db, work,
        "SELECT DATE(o.order_time), p.category_id, SUM(i.quantity), SUM(i.quantity * i.unit_price) "
        "FROM orders o JOIN order_items i ON o.order_id = i.order_id "
        "JOIN products p ON p.product_id = i.product_id", ", p.category_id");
}
