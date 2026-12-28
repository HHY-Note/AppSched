# MySQL 实验数据初始化

[项目概览](../README.md) · [初始化程序](../mysql_workload_init/init.py) · [表结构](../mysql_workload_init/dataset.sql) · [数据集配置](../config/mysql_workload_init.yaml)

`mysql_workload_init` 负责在空的实验库中建表并导入数据。实例、业务数据库和账号由管理员事先建立。默认使用 `sched_database` 和 `sched_user`，初次导入和后续负载共用[连接配置](../config/mysql_workload.yaml)。

## 1. 数据如何组织

| 表 | 一行代表的内容 | 业务用途 |
|---|---|---|
| `customers` | 一名客户的编号、名称和地区 | 按客户查最近订单 |
| `products` | 一件商品的名称、类别和目录价格 | 查看商品详情、按类别汇总 |
| `orders` | 订单所属客户、下单时间、状态、配送时段、总金额和更新时间 | 查询订单、修改配送时段、汇总销售额 |
| `order_items` | 订单内一种商品的数量和成交单价 | 查看订单明细、统计销量 |

`orders.customer_id` 关联客户，`order_items.order_id` 和 `product_id` 分别关联订单与商品。明细的主键是订单号和行号。查询客户最近一笔订单时，使用客户编号、下单时间和订单编号组成的联合索引。历史报表按下单时间筛选，表中另设时间索引。

默认生成 10,000 名客户、1,000 件商品和 100,000 笔订单。配置中的 `end_date` 是不包含当天的上界。`history_days` 表示整个数据集的跨度，其中最后 `recent_days` 天用于在线业务。时间跨度和订单数量可以独立调整。

- 历史订单占 75%，状态为已完成（3），供统计作业读取。按下单日期均匀分布在前 335 天，每天 223 或 224 笔。每笔订单的下单时刻和明细数量仍由随机种子决定。
- 近期订单占 25%，每五笔中三笔已付款（1）、一笔待付款（0）、一笔已取消（4）。默认有 15,000 笔已付款订单可修改配送时段。
- `delivery_slot` 表示约定的配送时段，1 为上午，2 为下午，3 为晚间。每笔订单都有一个初始时段，`updated_at` 初始值等于下单时间。

## 2. 初始化程序的执行顺序

1. `main()` 读取连接和数据集配置。程序使用 Python 3、PyYAML 和标准库 ctypes，直接调用项目携带的 MySQL 客户端动态库。
2. `connect()` 通过负载配置中的 `mysql` 段连接实验库。初始化需要建表、外键引用、查询和插入权限，运行配送时段修改事务还需要更新权限。
3. `initialize()` 依次执行四条建表语句，随后用 `has_rows()` 检查各表。任意一张表已有数据就停止导入。四张表都为空时开启写入事务。
4. `create_catalog()` 先生成客户，再生成商品，保留一份按商品编号索引的价格表。两类记录都使用 `batches()` 每次取最多 1,000 个编号。
5. `create_orders()` 为每笔订单选取客户和不重复的商品，按明细数量和成交单价累加总金额。金额使用整数分计算，`money()` 在写入时转换为两位小数。配送时段使用独立的随机序列，种子为 `dataset.seed + 1`。
6. 每批数据先写入订单，再写入明细。全部批次写入成功后，`initialize()` 统一提交，`main()` 打印导入的订单数并关闭连接。导入中途出错时，关闭连接会回滚未提交的数据，已创建的空表保留。

固定配置、随机种子和 Python 版本后可重复生成同一批数据。`min_items_per_order` 和 `max_items_per_order` 应介于 1 和商品总数之间。

## 3. 初次导入与重复实验

在 AppSched 根目录执行初次导入。

```bash
python3 mysql_workload_init/init.py
```

需要切换实验库或数据规模时，可传入 `--config 路径` 和 `--dataset 路径`。前者指向包含连接信息的负载配置，后者指向数据集配置。

**同一批数据可以反复运行负载。** 修改配送时段的事务会更新 `delivery_slot` 和 `updated_at`，订单仍处于已付款状态。下一轮可直接启动负载程序。若实验要求这两个字段的起始值也完全一致，可在首次导入后保存数据库快照，在各轮开始前还原。

## 4. 按需核对数据

更改数据生成规则后，可用以下查询检查明细是否完整、金额是否一致。结果应为 0。常规初始化省去这次全表汇总。

```sql
SELECT COUNT(*) AS mismatches
FROM orders o
LEFT JOIN (
    SELECT order_id, SUM(quantity * unit_price) AS amount
    FROM order_items
    GROUP BY order_id
) i ON i.order_id = o.order_id
WHERE i.amount IS NULL OR i.amount <> o.total_amount;
```
