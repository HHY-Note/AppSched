#pragma once

#include "workload.h"

// 按下单日期汇总已完成订单的销售额。
void sales_summary(MYSQL *db, Work &work);

// 按日期和商品统计销量。
void product_sales(MYSQL *db, Work &work);

// 按日期和商品类别统计销量与销售额。
void category_sales(MYSQL *db, Work &work);
