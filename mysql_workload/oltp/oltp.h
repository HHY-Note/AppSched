#pragma once

#include "workload.h"

// 查询客户最近一笔订单的状态。
void query_order_status(MYSQL *db, Work &work);

// 查询一笔订单的全部商品明细。
void query_order_detail(MYSQL *db, Work &work);

// 修改已付款订单的配送时段，保留订单状态。
void update_delivery_slot(MYSQL *db, Work &work);
