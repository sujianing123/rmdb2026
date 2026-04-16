import csv
import shutil
import socket
import subprocess
import time
from pathlib import Path


ROOT = Path("/home/sjn/db2025/rmdb")
BUILD = ROOT / "build"
GENERATED = ROOT / "test_results" / "generated"
HOST = "127.0.0.1"
PORT = 8765


def write_csv_data():
    GENERATED.mkdir(parents=True, exist_ok=True)
    customers_csv = GENERATED / "inlj_perf_customers.csv"
    orders_csv = GENERATED / "inlj_perf_orders.csv"

    customer_count = 5000

    with customers_csv.open("w", encoding="utf-8", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["customer_id", "name", "email", "address"])
        for customer_id in range(1, customer_count + 1):
            writer.writerow(
                [
                    customer_id,
                    f"C{customer_id:04d}",
                    f"c{customer_id:04d}@example.com",
                    f"addr_{customer_id:04d}",
                ]
            )

    with orders_csv.open("w", encoding="utf-8", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["order_id", "customer_id", "order_date", "total_amount"])
        for customer_id in range(1, customer_count + 1):
            writer.writerow(
                [
                    customer_id,
                    customer_id,
                    f"2026-04-{((customer_id - 1) % 28) + 1:02d}",
                    float(customer_id * 10),
                ]
            )

    return customers_csv, orders_csv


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
    return proc, log_file, sock


def stop_server(proc, log_file, sock):
    try:
        sock.close()
    except OSError:
        pass
    proc.kill()
    proc.wait()
    log_file.close()


def run_sql(sock, sql: str):
    start = time.perf_counter()
    sock.sendall(sql.encode("utf-8") + b"\x00")
    data = sock.recv(262144).decode("utf-8", errors="ignore").strip("\x00")
    elapsed = time.perf_counter() - start
    return data, elapsed


def main():
    customers_csv, orders_csv = write_csv_data()
    rel_customers = f"../../test_results/generated/{customers_csv.name}"
    rel_orders = f"../../test_results/generated/{orders_csv.name}"

    proc, log_file, sock = start_server("inlj_perf_check_db", "inlj_perf_check_server.log")
    report_lines = []
    try:
        setup_sql = [
            "set output_file off",
            "create table customers (customer_id int, name char(20), email char(32), address char(20));",
            "create table orders (order_id int, customer_id int, order_date char(20), total_amount float);",
            f"load {rel_customers} into customers;",
            f"load {rel_orders} into orders;",
        ]
        for sql in setup_sql:
            out, elapsed = run_sql(sock, sql)
            report_lines.append(f"SQL: {sql}")
            report_lines.append(f"elapsed={elapsed:.6f}s")
            if out:
                report_lines.append(out)

        mnlj_explain, mnlj_explain_time = run_sql(
            sock, "EXPLAIN SELECT * FROM customers c JOIN orders o ON c.customer_id = o.customer_id;"
        )
        report_lines.append("SQL: EXPLAIN SELECT * FROM customers c JOIN orders o ON c.customer_id = o.customer_id;")
        report_lines.append(f"elapsed={mnlj_explain_time:.6f}s")
        report_lines.append(mnlj_explain)

        mnlj_sql = (
            "select * from customers c join orders o on c.customer_id = o.customer_id "
            "where c.customer_id = 2500;"
        )
        mnlj_out, mnlj_time = run_sql(sock, mnlj_sql)
        report_lines.append(f"SQL: {mnlj_sql}")
        report_lines.append(f"elapsed={mnlj_time:.6f}s")
        report_lines.append(mnlj_out)

        create_index_sql = "create index idx_orders_customer_id_perf on orders(customer_id);"
        create_index_out, create_index_time = run_sql(sock, create_index_sql)
        report_lines.append(f"SQL: {create_index_sql}")
        report_lines.append(f"elapsed={create_index_time:.6f}s")
        if create_index_out:
            report_lines.append(create_index_out)

        inlj_explain, inlj_explain_time = run_sql(
            sock, "EXPLAIN SELECT * FROM customers c JOIN orders o ON c.customer_id = o.customer_id;"
        )
        report_lines.append("SQL: EXPLAIN SELECT * FROM customers c JOIN orders o ON c.customer_id = o.customer_id;")
        report_lines.append(f"elapsed={inlj_explain_time:.6f}s")
        report_lines.append(inlj_explain)

        inlj_out, inlj_time = run_sql(sock, mnlj_sql)
        report_lines.append(f"SQL: {mnlj_sql}")
        report_lines.append(f"elapsed={inlj_time:.6f}s")
        report_lines.append(inlj_out)

        probe_sql = (
            "select * from customers c join orders o on c.customer_id = o.customer_id "
            "where c.customer_id >= 4990;"
        )
        probe_out, probe_time = run_sql(sock, probe_sql)
        report_lines.append(f"SQL: {probe_sql}")
        report_lines.append(f"elapsed={probe_time:.6f}s")
        report_lines.append(probe_out)

        report_lines.append("")
        report_lines.append(f"MNLJ_time={mnlj_time:.6f}s")
        report_lines.append(f"INLJ_time={inlj_time:.6f}s")
        if inlj_time > 0:
            report_lines.append(f"speedup={mnlj_time / inlj_time:.4f}x")
    finally:
        stop_server(proc, log_file, sock)

    report_path = ROOT / "test_results" / "optimization_inlj_perf_check.txt"
    report_path.write_text("\n".join(report_lines) + "\n", encoding="utf-8")
    print(report_path)


if __name__ == "__main__":
    main()
