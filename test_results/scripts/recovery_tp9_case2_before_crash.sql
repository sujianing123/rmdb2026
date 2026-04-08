create table t1 (id int, num int);
begin;
insert into t1 values (1, 1);
commit;
create static_checkpoint;
begin;
insert into t1 values (2, 2);
crash
