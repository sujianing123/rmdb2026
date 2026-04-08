create table student (id int, score float);
insert into student values (1, 80.0);
insert into student values (2, 90.0);
update student set score = score + 5.5 where id < 3;
select * from student;
