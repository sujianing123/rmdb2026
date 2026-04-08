import socket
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
    return sock.recv(16384).decode("utf-8", errors="ignore")


def main():
    t1 = connect()
    t2 = connect()

    for cmd in [
        "create table student (id int, score int);",
        "insert into student values (1, 80);",
    ]:
        send_cmd(t1, cmd)

    send_cmd(t1, "begin;")
    send_cmd(t2, "begin;")
    send_cmd(t2, "update student set score = 85 where id = 1;")
    send_cmd(t2, "commit;")
    result = send_cmd(t1, "update student set score = 82 where id = 1;")
    send_cmd(t1, "select * from student;")

    with open("/tmp/mvcc_conflict_client.log", "w", encoding="utf-8") as f:
        f.write(result)

    t1.close()
    t2.close()


if __name__ == "__main__":
    main()
