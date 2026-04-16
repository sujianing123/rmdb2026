create table customers (customer_id int, name char(20));
create table orders (order_id int, customer_id int);
insert into customers values (1, 'Alice');
insert into customers values (2, 'Bob');
insert into orders values (10, 1);
insert into orders values (11, 2);
create index idx_orders_customer_id on orders(customer_id);
select * from customers c join orders o on c.customer_id = o.customer_id;
