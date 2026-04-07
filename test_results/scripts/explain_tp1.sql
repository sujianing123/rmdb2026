create table orders (order_id int, customer_id int, order_date char(40), total_amount float);
create table customers (customer_id int, name char(50), email char(100), address char(200));
explain select * from customers c join orders o on c.customer_id = o.customer_id where o.total_amount > 1000;
