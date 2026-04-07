from pathlib import Path
import sys


def main() -> None:
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("/tmp/explain_tp3_small.sql")
    with out.open("w", encoding="utf-8") as f:
        f.write("create table customers (customer_id int, name char(50), email char(100), address char(200));\n")
        f.write("create table orders (order_id int, customer_id int, order_date char(40), total_amount float);\n")
        f.write("create table order_items (order_id int, product_id int, quantity int);\n")
        f.write("create table products (product_id int, name char(50), price float);\n")
        for i in range(1, 6):
            f.write(f"insert into customers values ({i}, 'cust{i}', 'cust{i}@mail', 'addr{i}');\n")
        for i in range(1, 21):
            amount = 100.0 + i * 10
            customer_id = ((i - 1) % 5) + 1
            day = (i - 1) % 28 + 1
            f.write(
                f"insert into orders values ({i}, {customer_id}, '2026-01-{day:02d}', {amount:.1f});\n"
            )
        for i in range(1, 101):
            order_id = ((i - 1) % 20) + 1
            product_id = ((i - 1) % 400) + 1
            quantity = (i % 5) + 1
            f.write(f"insert into order_items values ({order_id}, {product_id}, {quantity});\n")
        for i in range(1, 401):
            price = (i % 100) + 0.5
            f.write(f"insert into products values ({i}, 'prod{i}', {price:.1f});\n")
        f.write(
            "explain select * from customers c "
            "join orders o on c.customer_id = o.customer_id "
            "join order_items oi on o.order_id = oi.order_id "
            "join products p on oi.product_id = p.product_id "
            "where o.total_amount > 200;\n"
        )
    print(out)


if __name__ == "__main__":
    main()
