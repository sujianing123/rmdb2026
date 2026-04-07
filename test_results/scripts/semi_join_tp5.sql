create table employees (emp_id int, emp_name char(20), dept_id int, salary int);
create table empty_departments (dept_id int, dept_name char(20));
insert into employees values(101, 'Alice', 1, 70000);
insert into employees values(102, 'Bob', 2, 80000);
insert into employees values(103, 'Charlie', 2, 90000);
insert into employees values(104, 'David', 1, 75000);
select dept_name from empty_departments SEMI JOIN employees ON empty_departments.dept_id = employees.dept_id;
