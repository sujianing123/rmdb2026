create table t2 (id int, name char(8));
create index t2 (id);
begin;
insert into t2 values (10, 'aaa');
insert into t2 values (20, 'bbb');
commit;
begin;
update t2 set id = 30 where id = 20;
commit;
begin;
update t2 set id = 40 where id = 30;
crash
