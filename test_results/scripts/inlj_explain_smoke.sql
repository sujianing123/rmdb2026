create table customers (customer_id int, name char(20), email char(20), address char(20));
create table orders (order_id int, customer_id int, order_date char(20), total_amount float);
create index idx_orders_customer_id on orders(customer_id);
