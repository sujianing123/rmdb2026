import shutil
import socket
import subprocess
import time
from pathlib import Path


ROOT = Path("/home/sjn/db2025/rmdb")
BUILD = ROOT / "build"
HOST = "127.0.0.1"
PORT = 8765


def start_server(db_name: str, log_name: str):
    db_path = BUILD / db_name
    shutil.rmtree(db_path, ignore_errors=True)
    log_file = open(ROOT / "test_results" / log_name, "w", encoding="utf-8")
    proc = subprocess.Popen(["./bin/rmdb", db_name], cwd=BUILD, stdout=log_file, stderr=log_file)
    sock = None
    for _ in range(50):
        try:
            sock = socket.socket()
            sock.connect((HOST, PORT))
            break
        except OSError:
            time.sleep(0.2)
    if sock is None:
        proc.kill()
        proc.wait()
        log_file.close()
        raise RuntimeError("connect failed")
    return proc, log_file, sock, db_path


def stop_server(proc, log_file, sock):
    try:
        sock.close()
    except OSError:
        pass
    proc.kill()
    proc.wait()
    log_file.close()


def run_sql(sock, sql: str) -> str:
    sock.sendall(sql.encode("utf-8") + b"\x00")
    return sock.recv(65536).decode("utf-8", errors="ignore").strip("\x00")


def append_section(lines, title: str):
    lines.append(f"## {title}")


def main():
    report = []

    append_section(report, "Case 1: Materialized Nested Loop Join")
    proc, log_file, sock, db_path = start_server("inlj_suite_mnlj_db", "inlj_suite_mnlj_server.log")
    try:
        setup = [
            "create table customers (customer_id int, name char(20));",
            "create table orders (order_id int, customer_id int);",
            "insert into customers values (1, 'Alice');",
            "insert into customers values (2, 'Bob');",
            "insert into orders values (10, 1);",
            "insert into orders values (11, 2);",
            "select * from customers c join orders o on c.customer_id = o.customer_id;",
        ]
        for sql in setup:
            report.append(f"SQL: {sql}")
            out = run_sql(sock, sql)
            if out:
                report.append(out)
        output_path = db_path / "output.txt"
        if output_path.exists():
            report.append("output.txt:")
            report.extend(output_path.read_text(encoding="utf-8").strip().splitlines())
    finally:
        stop_server(proc, log_file, sock)

    report.append("")
    append_section(report, "Case 2: Index Nested Loop Join")
    proc, log_file, sock, db_path = start_server("inlj_suite_inlj_db", "inlj_suite_inlj_server.log")
    try:
        setup = [
            "create table customers (customer_id int, name char(20), email char(20), address char(20));",
            "create table orders (order_id int, customer_id int, order_date char(20), total_amount float);",
            "insert into customers values (1, 'Alice', 'a@x', 'addr1');",
            "insert into customers values (2, 'Bob', 'b@x', 'addr2');",
            "insert into orders values (10, 1, '2026-01-01', 100.0);",
            "insert into orders values (11, 2, '2026-01-02', 200.0);",
            "create index idx_orders_customer_id on orders(customer_id);",
            "select * from customers c join orders o on c.customer_id = o.customer_id;",
            "EXPLAIN SELECT * FROM customers c JOIN orders o ON c.customer_id = o.customer_id;",
        ]
        for sql in setup:
            report.append(f"SQL: {sql}")
            out = run_sql(sock, sql)
            if out:
                report.append(out)
        output_path = db_path / "output.txt"
        if output_path.exists():
            report.append("output.txt:")
            report.extend(output_path.read_text(encoding="utf-8").strip().splitlines())
    finally:
        stop_server(proc, log_file, sock)

    report_path = ROOT / "test_results" / "optimization_inlj_tests.txt"
    report_path.write_text("\n".join(report) + "\n", encoding="utf-8")
    print(report_path)


if __name__ == "__main__":
    main()
