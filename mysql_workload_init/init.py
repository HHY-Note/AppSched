"""在空的 MySQL 实验库中建表并生成订单数据。"""

import argparse
import ctypes as ct
import random
from datetime import datetime, timedelta
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[1]     # AppSched 根目录
BATCH = 1000                                   # 一次写入的订单数

# 复用项目内的 MySQL 客户端库，只声明初始化需要的 C 接口。
mysql = ct.CDLL(str(ROOT / 'third_party/mysqlclient/lib/libmysqlclient.so.24'))
mysql.mysql_init.restype = ct.c_void_p
mysql.mysql_real_connect.restype = ct.c_void_p
mysql.mysql_error.restype = ct.c_char_p
mysql.mysql_store_result.restype = ct.c_void_p
mysql.mysql_fetch_row.restype = ct.POINTER(ct.c_char_p)
mysql.mysql_free_result.restype = None
mysql.mysql_close.restype = None


# 使用与 C++ 负载程序相同的账号和 TCP 地址。
def connect(config):
    db = ct.c_void_p(mysql.mysql_init(None))      # 保留 64 位连接指针
    if not db:
        raise RuntimeError('MySQL 客户端初始化失败')
    args = [config[key].encode() for key in ('host', 'user', 'password', 'database')]  # C 接口的字符串参数
    if not mysql.mysql_real_connect(db, *args, config['port'], None, 0):
        error = mysql.mysql_error(db).decode()    # 关闭连接前取出错误信息
        mysql.mysql_close(db)
        raise RuntimeError(error)
    return db


# 执行一条建表、写入或查询语句，出错时报告 MySQL 的原始原因。
def execute(db, sql):
    if mysql.mysql_query(db, sql.encode()):
        raise RuntimeError(mysql.mysql_error(db).decode())


# 导入前检查业务表中是否已有数据。
def has_rows(db, table):
    execute(db, f'SELECT 1 FROM {table} LIMIT 1')
    result = ct.c_void_p(mysql.mysql_store_result(db))    # 至多返回一行
    if not result:
        raise RuntimeError(mysql.mysql_error(db).decode())
    try:
        return bool(mysql.mysql_fetch_row(result))
    finally:
        mysql.mysql_free_result(result)


# 每次生成一批连续编号，避免将全部订单和明细留在内存中。
def batches(count):
    for start in range(1, count + 1, BATCH):
        yield range(start, min(start + BATCH, count + 1))


# 金额按整数分计算，写入 DECIMAL 列时转换为元。
def money(cents):
    return f'{cents // 100}.{cents % 100:02d}'


# 建立客户与商品目录，返回按商品编号索引的价格表。
def create_catalog(db, data, rng):
    for ids in batches(data['customers']):
        rows = [f"({i},'customer_{i}','region_{rng.randint(1, 20)}')" for i in ids]  # 本批客户
        execute(db, 'INSERT INTO customers VALUES ' + ','.join(rows))

    prices = [0]                                           # 商品编号从 1 开始
    for ids in batches(data['products']):
        rows = []                                          # 本批商品
        for i in ids:
            price = rng.randint(100, 100000)               # 当前商品价格，单位为分
            category = rng.randint(1, data['categories'])  # 商品类别
            prices.append(price)
            rows.append(f"({i},'product_{i}',{category},{money(price)})")
        execute(db, 'INSERT INTO products VALUES ' + ','.join(rows))
    return prices


# 先生成已完成的历史订单，再生成近期订单。每批先写订单，随后写明细。
def create_orders(db, data, prices, rng):
    end = datetime.fromisoformat(data['end_date'])                # 日期上界
    recent = data['orders'] * data['recent_percent'] // 100       # 近期订单数
    history = data['orders'] - recent                             # 已完成订单数
    days = data['history_days'] - data['recent_days']             # 可供分析的历史天数
    slots = random.Random(data['seed'] + 1)                       # 单独生成配送时段，保持原有订单和明细不变
    if min(history, recent, days, data['recent_days']) <= 0:
        raise ValueError('历史与近期订单均需有数据和有效的日期范围')

    for ids in batches(data['orders']):
        orders, items = [], []                                    # 当前批次的订单和明细
        for i in ids:
            if i <= history:
                offset = data['history_days'] - (i - 1) * days // history  # 按天均匀分配历史订单
                status = 3                                        # 历史订单均已完成
            else:
                offset = rng.randint(1, data['recent_days'])      # 距离日期上界的天数
                status = (1, 1, 1, 0, 4)[(i - history - 1) % 5]   # 每五笔近期订单中三笔已付款
            time = end - timedelta(days=offset) + timedelta(seconds=rng.randrange(86400))  # 下单时间
            customer = rng.randint(1, data['customers'])          # 客户编号
            slot = slots.randint(1, 3)                            # 上午、下午或晚间
            count = rng.randint(data['min_items_per_order'], data['max_items_per_order'])  # 订单行数
            total = 0                                             # 订单金额，单位为分
            for line, product in enumerate(rng.sample(range(1, len(prices)), count), 1):
                quantity = rng.randint(1, 5)                      # 本行商品数量
                total += quantity * prices[product]
                items.append(f'({i},{line},{product},{quantity},{money(prices[product])})')
            orders.append(f"({i},{customer},'{time}',{status},{slot},{money(total)},'{time}')")
        execute(db, 'INSERT INTO orders VALUES ' + ','.join(orders))
        execute(db, 'INSERT INTO order_items VALUES ' + ','.join(items))


# 建表后一次性导入四张空表。出错时关闭连接，回滚本次写入。
def initialize(db, data):
    schema = Path(__file__).with_name('dataset.sql').read_text(encoding='utf-8')  # 建表语句
    for sql in schema.split(';'):
        if sql.strip():
            execute(db, sql)
    for table in ('customers', 'products', 'orders', 'order_items'):
        if has_rows(db, table):
            raise ValueError(f'{table} 已有数据，停止导入')

    rng = random.Random(data['seed'])             # 固定同一配置下的生成顺序
    execute(db, 'START TRANSACTION')
    prices = create_catalog(db, data, rng)        # 按商品编号查询成交单价
    create_orders(db, data, prices, rng)
    execute(db, 'COMMIT')


# 读取连接与数据集配置，完成初始化后关闭连接。
def main():
    parser = argparse.ArgumentParser(description=__doc__)           # 命令行参数
    parser.add_argument('--config', type=Path, default=ROOT / 'config/mysql_workload.yaml')
    parser.add_argument('--dataset', type=Path, default=ROOT / 'config/mysql_workload_init.yaml')
    args = parser.parse_args()                                      # 两份配置文件的路径
    data = yaml.safe_load(args.dataset.read_text())['dataset']      # 数据规模与生成参数
    db = connect(yaml.safe_load(args.config.read_text())['mysql'])  # 目标实验库
    try:
        initialize(db, data)
        print(f"初始化完成，已导入 {data['orders']} 笔订单")
    finally:
        mysql.mysql_close(db)


if __name__ == '__main__':
    try:
        main()
    except (ValueError, RuntimeError) as error:
        raise SystemExit(str(error))
