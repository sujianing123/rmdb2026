create table grade (course char(20),id int,score float);
insert into grade values('A',1,90);
insert into grade values('B',1,95);
insert into grade values('C',2,80);
select course,id,score from grade order by id asc, score desc limit 2;
drop table grade;
