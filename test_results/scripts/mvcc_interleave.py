import socket
import sys
import time

HOST = "127.0.0.1"
PORT = 8765


def connect():
    for _ in range(50):
        try:
            s = socket.socket()
            s.connect((HOST, PORT))
            return s
        except OSError:
            time.sleep(0.2)
    raise RuntimeError("connect failed")


def send_cmd(sock, cmd):
    sock.sendall(cmd.encode("utf-8") + b"\x00")
    return sock.recv(16384)


def main():
    t1 = connect()
    t2 = connect()

    setup = [
        "create table student (id int, score int);",
        "insert into student values (1, 80);",
        "insert into student values (2, 90);",
    ]
    for cmd in setup:
        send_cmd(t1, cmd)

    send_cmd(t1, "begin;")
    send_cmd(t1, "select * from student;")
    send_cmd(t1, "update student set score = 82 where id = 1;")

    send_cmd(t2, "begin;")
    send_cmd(t2, "select * from student;")
    send_cmd(t2, "update student set score = 95 where id = 2;")
    send_cmd(t2, "select * from student where id = 2;")
    send_cmd(t2, "commit;")

    send_cmd(t1, "select * from student;")
    send_cmd(t1, "commit;")
    send_cmd(t1, "select * from student;")

    t1.close()
    t2.close()


if __name__ == "__main__":
    main()
