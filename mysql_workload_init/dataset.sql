-- 客户基本信息。一名客户可以有多笔订单。
CREATE TABLE IF NOT EXISTS customers (
    customer_id   BIGINT UNSIGNED PRIMARY KEY,
    customer_name VARCHAR(64) NOT NULL,
    region        VARCHAR(32) NOT NULL
) ENGINE=InnoDB;

-- 商品目录。订单明细单独保留成交时的价格。
CREATE TABLE IF NOT EXISTS products (
    product_id   BIGINT UNSIGNED PRIMARY KEY,
    product_name VARCHAR(128) NOT NULL,
    category_id  INT UNSIGNED NOT NULL,
    price        DECIMAL(12,2) NOT NULL
) ENGINE=InnoDB;

-- 客户和时间联合索引用于查最近订单，时间索引用于历史销售统计。
CREATE TABLE IF NOT EXISTS orders (
    order_id      BIGINT UNSIGNED PRIMARY KEY,
    customer_id   BIGINT UNSIGNED NOT NULL,
    order_time    DATETIME NOT NULL,
    status        TINYINT UNSIGNED NOT NULL COMMENT '0 待付款，1 已付款，2 已发货，3 已完成，4 已取消',
    delivery_slot TINYINT UNSIGNED NOT NULL COMMENT '配送时段：1 上午，2 下午，3 晚间',
    total_amount  DECIMAL(12,2) NOT NULL,
    updated_at    DATETIME NOT NULL,
    INDEX customer_orders (customer_id, order_time, order_id),
    INDEX order_date (order_time),
    FOREIGN KEY (customer_id) REFERENCES customers(customer_id)
) ENGINE=InnoDB;

-- 同笔订单中的商品按行号排列。
CREATE TABLE IF NOT EXISTS order_items (
    order_id   BIGINT UNSIGNED NOT NULL,
    line_no    INT UNSIGNED NOT NULL,
    product_id BIGINT UNSIGNED NOT NULL,
    quantity   INT UNSIGNED NOT NULL,
    unit_price DECIMAL(12,2) NOT NULL,
    PRIMARY KEY (order_id, line_no),
    FOREIGN KEY (order_id) REFERENCES orders(order_id),
    FOREIGN KEY (product_id) REFERENCES products(product_id)
) ENGINE=InnoDB;
